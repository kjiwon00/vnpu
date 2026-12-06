// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * SUBMIT / BO_WAIT 시험 (4단계)과 syncobj 시험 (5단계). 게스트에서 실행한다.
 *
 *   호스트: gcc -static -Wall -I include/uapi -o tests/submit tests/submit.c
 *   게스트: insmod /vnpu/driver/vnpu.ko && /vnpu/tests/submit
 *
 * timeout 시험: QEMU를 scripts/run.sh -global npu.inject-cqe-drop=1 로 띄우고
 *   /vnpu/tests/submit --timeout
 * 첫 job의 CQE를 장치가 버린다. 드라이버가 약 5초(VNPU_JOB_TIMEOUT_MS) 뒤 그 job을 실패로
 * 끝내야 하고(BO_WAIT -> EIO), 그 뒤의 job은 정상이어야 한다.
 *
 * 모두 맞으면 0, 하나라도 틀리면 1로 끝난다.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <linux/sync_file.h>
#include <time.h>
#include <unistd.h>

#include <drm/vnpu_accel.h>

static int failures;

static void check(int ok, const char *what)
{
	printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
	if (!ok)
		failures++;
}

struct bo {
	uint32_t handle;
	uint64_t size;
	void *map;
};

static int bo_new(int fd, uint64_t size, struct bo *bo)
{
	struct drm_npu_bo_create c = { .size = size, .type = DRM_NPU_BO_HOST };
	struct drm_npu_bo_info i = {};

	if (ioctl(fd, DRM_IOCTL_NPU_BO_CREATE, &c))
		return errno;
	i.handle = c.handle;
	if (ioctl(fd, DRM_IOCTL_NPU_BO_INFO, &i))
		return errno;
	bo->handle = c.handle;
	bo->size = i.size;
	bo->map = mmap(NULL, i.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, i.mmap_offset);
	return bo->map == MAP_FAILED ? errno : 0;
}

static int64_t abs_timeout(int ms)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000000LL + ts.tv_nsec + ms * 1000000LL;
}

static int bo_wait(int fd, uint32_t handle, int ms)
{
	struct drm_npu_bo_wait w = { .handle = handle, .timeout_ns = abs_timeout(ms) };

	return ioctl(fd, DRM_IOCTL_NPU_BO_WAIT, &w) ? errno : 0;
}

/* 명령 배열을 만드는 도우미. 칸은 32바이트 */
union cmd {
	struct drm_npu_cmd c;
	struct drm_npu_cmd_dma d;
};

static union cmd dma(uint16_t op, uint32_t handle, uint64_t off, uint32_t len, uint32_t dev_off)
{
	union cmd u;

	memset(&u, 0, sizeof(u));
	u.d.opcode = op;
	u.d.handle = handle;
	u.d.bo_offset = off;
	u.d.len = len;
	u.d.dev_off = dev_off;
	return u;
}

static union cmd op7(uint16_t op, uint16_t flags, uint32_t a0, uint32_t a1, uint32_t a2,
		     uint32_t a3, uint32_t a4, uint32_t a5, uint32_t a6)
{
	union cmd u;

	memset(&u, 0, sizeof(u));
	u.c.opcode = op;
	u.c.flags = flags;
	u.c.arg[0] = a0; u.c.arg[1] = a1; u.c.arg[2] = a2; u.c.arg[3] = a3;
	u.c.arg[4] = a4; u.c.arg[5] = a5; u.c.arg[6] = a6;
	return u;
}

static int submit(int fd, union cmd *cmds, uint32_t n)
{
	struct drm_npu_submit s = { .cmds = (uintptr_t)cmds, .num_cmds = n };

	return ioctl(fd, DRM_IOCTL_NPU_SUBMIT, &s) ? errno : 0;
}

/* ---- syncobj (5단계) ---- */

static uint32_t syncobj_new(int fd, uint32_t flags)
{
	struct drm_syncobj_create c = { .flags = flags };

	return ioctl(fd, DRM_IOCTL_SYNCOBJ_CREATE, &c) ? 0 : c.handle;
}

/* syncobj 하나를 ms 동안 기다린다. 0, ETIME(시간 초과), EINVAL(fence 없음) 등 */
static int syncobj_wait(int fd, uint32_t handle, int ms)
{
	struct drm_syncobj_wait w = {
		.handles = (uintptr_t)&handle,
		.count_handles = 1,
		.timeout_nsec = abs_timeout(ms),
	};

	return ioctl(fd, DRM_IOCTL_SYNCOBJ_WAIT, &w) ? errno : 0;
}

/* syncobj의 fence 상태: 1 signal됨, 0 아직, 음수 job 실패(-errno). sync_file로 꺼내 본다 */
static int syncobj_status(int fd, uint32_t handle)
{
	struct drm_syncobj_handle h = {
		.handle = handle,
		.flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE,
		.fd = -1,
	};
	struct sync_file_info info = {};
	int ret;

	if (ioctl(fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &h))
		return -1000;
	ret = ioctl(h.fd, SYNC_IOC_FILE_INFO, &info) ? -1000 : info.status;
	close(h.fd);
	return ret;
}

static int submit_sync(int fd, union cmd *cmds, uint32_t n, uint32_t *in, uint32_t nin,
		       uint32_t out)
{
	struct drm_npu_submit s = {
		.cmds = (uintptr_t)cmds, .num_cmds = n,
		.in_syncs = (uintptr_t)in, .in_sync_count = nin, .out_sync = out,
	};

	return ioctl(fd, DRM_IOCTL_NPU_SUBMIT, &s) ? errno : 0;
}

/* 4단계의 16바이트 인자. 예전에 빌드한 프로그램이 부르는 모양 */
struct drm_npu_submit_v1 {
	__u64 cmds;
	__u32 num_cmds;
	__u32 pad;
};
#define DRM_IOCTL_NPU_SUBMIT_V1 \
	DRM_IOW(DRM_COMMAND_BASE + DRM_NPU_SUBMIT, struct drm_npu_submit_v1)

/* 장치에서 약 0.1 s 걸리는 GEMM (512x512x512, MAC 1.3억 개). 장치 메모리 16MiB부터 */
static union cmd slow_gemm(void)
{
	return op7(DRM_NPU_CMD_GEMM, 0, 0x1000000, 0x1040000, 0, 0x1080000, 512, 512, 512);
}

static void syncobj_tests(int fd, const char *path)
{
	uint32_t s1, s2, s3, sig, none, in[DRM_NPU_MAX_IN_SYNCS + 1];
	struct drm_syncobj_handle h = {};
	struct bo src, dst, b;
	union cmd cmds[3];
	unsigned int i, bad;
	int fd2, r;

	printf("-- syncobj\n");
	s1 = syncobj_new(fd, 0);
	s2 = syncobj_new(fd, 0);
	s3 = syncobj_new(fd, 0);
	sig = syncobj_new(fd, DRM_SYNCOBJ_CREATE_SIGNALED);
	none = syncobj_new(fd, 0);		/* fence를 한 번도 받지 않는 syncobj */
	check(s1 && s2 && s3 && sig && none, "SYNCOBJ_CREATE (accel 노드에서 syncobj 사용 가능)");
	check(!bo_new(fd, 4096, &b), "create BO");

	/* 8-1. out_sync: 이 job 하나만 기다린다 */
	cmds[0] = slow_gemm();
	check(!submit_sync(fd, cmds, 1, NULL, 0, s1), "SUBMIT slow GEMM, out_sync s1");
	check(syncobj_wait(fd, s1, 0) == ETIME, "s1 not signaled yet right after SUBMIT");
	check(!syncobj_wait(fd, s1, 5000), "SYNCOBJ_WAIT s1");
	check(syncobj_status(fd, s1) == 1, "s1 fence signaled without error");

	/* 8-2. in_syncs: B는 A가 끝난 뒤에. 서로 다른 BO라 암시적 의존성은 없고 syncobj로만 잇는다.
	 *      B는 다른 fd(다른 entity)에서, syncobj를 fd로 넘겨받아 제출한다 */
	check(!bo_new(fd, 8192, &src) && !bo_new(fd, 8192, &dst), "create src/dst BOs");
	for (i = 0; i < 8192; i++)
		((uint8_t *)src.map)[i] = i * 7 + 3;
	cmds[0] = slow_gemm();
	cmds[1] = dma(DRM_NPU_CMD_DMA_H2D, src.handle, 0, 8192, 0x300000);
	check(!submit_sync(fd, cmds, 2, NULL, 0, s1), "job A: slow GEMM + H2D, out_sync s1");
	fd2 = open(path, O_RDWR);
	h.handle = s1;
	check(fd2 >= 0 && !ioctl(fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &h), "export s1 as fd");
	h.handle = 0;
	check(!ioctl(fd2, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &h), "import s1 into second fd");
	close(h.fd);
	{
		struct bo dst2;
		uint32_t s_b = syncobj_new(fd2, 0);

		check(!bo_new(fd2, 8192, &dst2), "create BO on second fd");
		cmds[0] = dma(DRM_NPU_CMD_DMA_D2H, dst2.handle, 0, 8192, 0x300000);
		check(!submit_sync(fd2, cmds, 1, &h.handle, 1, s_b), "job B on second fd, in_sync s1");
		check(!syncobj_wait(fd2, s_b, 5000), "SYNCOBJ_WAIT job B");
		check(syncobj_status(fd, s1) == 1, "job A was done before job B finished");
		check(!memcmp(dst2.map, src.map, 8192), "job B read what job A wrote");
		munmap(dst2.map, dst2.size);
	}
	close(fd2);

	/* 8-3. 같은 fd에서 사슬: A(out s1) → B(in s1, out s2) → C(in s1+s2, out s3) */
	memset(dst.map, 0, 8192);
	cmds[0] = dma(DRM_NPU_CMD_DMA_H2D, src.handle, 0, 8192, 0x310000);
	check(!submit_sync(fd, cmds, 1, NULL, 0, s1), "chain A");
	cmds[0] = op7(DRM_NPU_CMD_NOP, 0, 0, 0, 0, 0, 0, 0, 0);
	in[0] = s1;
	check(!submit_sync(fd, cmds, 1, in, 1, s2), "chain B (in s1)");
	cmds[0] = dma(DRM_NPU_CMD_DMA_D2H, dst.handle, 0, 8192, 0x310000);
	in[1] = s2;
	check(!submit_sync(fd, cmds, 1, in, 2, s3), "chain C (in s1, s2)");
	check(!syncobj_wait(fd, s3, 5000) && !memcmp(dst.map, src.map, 8192), "chain result");

	/* 8-4. 이미 signal된 syncobj는 기다리지 않는다 */
	cmds[0] = op7(DRM_NPU_CMD_NOP, 0, 0, 0, 0, 0, 0, 0, 0);
	in[0] = sig;
	check(!submit_sync(fd, cmds, 1, in, 1, s1) && !syncobj_wait(fd, s1, 2000),
	      "in_sync already signaled");

	/* 8-5. 실패한 job: syncobj도 signal된다. fence에 에러가 남는다 */
	cmds[0] = op7(DRM_NPU_CMD_RELU, 0, 0xfffffff0, 0xfffffff0, 64, 0, 0, 0, 0);
	cmds[1] = dma(DRM_NPU_CMD_DMA_D2H, b.handle, 0, 64, 0);
	check(!submit_sync(fd, cmds, 2, NULL, 0, s2), "SUBMIT bad job, out_sync s2");
	check(!syncobj_wait(fd, s2, 2000), "SYNCOBJ_WAIT returns for failed job");
	r = syncobj_status(fd, s2);
	printf("      sync_file status %d\n", r);
	check(r < 0, "failed job's fence carries an error");
	check(bo_wait(fd, b.handle, 2000) == EIO, "BO_WAIT -> EIO as before");

	/* 8-6. 4단계의 16바이트 인자도 그대로 된다 */
	{
		struct drm_npu_submit_v1 v1 = { .cmds = (uintptr_t)cmds, .num_cmds = 1 };

		cmds[0] = dma(DRM_NPU_CMD_DMA_D2H, b.handle, 0, 64, 0);
		check(!ioctl(fd, DRM_IOCTL_NPU_SUBMIT_V1, &v1) && !bo_wait(fd, b.handle, 2000),
		      "old 16-byte SUBMIT still works");
	}

	/* 8-7. 입력 검증 */
	cmds[0] = op7(DRM_NPU_CMD_NOP, 0, 0, 0, 0, 0, 0, 0, 0);
	in[0] = 0xdead;
	check(submit_sync(fd, cmds, 1, in, 1, 0) == ENOENT, "unknown in_sync -> ENOENT");
	check(submit_sync(fd, cmds, 1, NULL, 0, 0xdead) == ENOENT, "unknown out_sync -> ENOENT");
	in[0] = none;
	check(submit_sync(fd, cmds, 1, in, 1, 0) == EINVAL, "in_sync without fence -> EINVAL");
	for (i = 0; i <= DRM_NPU_MAX_IN_SYNCS; i++)
		in[i] = sig;
	check(!submit_sync(fd, cmds, 1, in, DRM_NPU_MAX_IN_SYNCS, 0), "64 in_syncs OK");
	check(submit_sync(fd, cmds, 1, in, DRM_NPU_MAX_IN_SYNCS + 1, 0) == EINVAL,
	      "65 in_syncs -> EINVAL");
	check(submit_sync(fd, cmds, 1, (uint32_t *)8, 1, 0) == EFAULT, "bad in_syncs pointer -> EFAULT");

	/* 8-8. job 100개를 syncobj 하나로: 마지막 것만 기다리면 앞의 것도 다 끝나 있다 */
	for (bad = 0, i = 0; i < 100; i++)
		bad += submit_sync(fd, cmds, 1, NULL, 0, s1) != 0;
	check(!bad && !syncobj_wait(fd, s1, 5000), "100 jobs, wait only the last");
}

static int timeout_test(int fd)
{
	union cmd cmd;
	struct bo b;
	struct timespec t0, t1;
	double sec;

	check(!bo_new(fd, 4096, &b), "create BO");
	cmd = dma(DRM_NPU_CMD_DMA_D2H, b.handle, 0, 64, 0);
	clock_gettime(CLOCK_MONOTONIC, &t0);
	check(!submit(fd, &cmd, 1), "SUBMIT (its CQE will be dropped)");
	check(bo_wait(fd, b.handle, 20000) == EIO, "BO_WAIT -> EIO after driver timeout");
	clock_gettime(CLOCK_MONOTONIC, &t1);
	sec = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9;
	printf("      waited %.1f s\n", sec);
	check(sec > 4 && sec < 10, "timeout took about 5 s");
	check(!submit(fd, &cmd, 1) && !bo_wait(fd, b.handle, 2000), "next job works");
	printf("%s\n", failures ? "FAILED" : "PASSED");
	return failures ? 1 : 0;
}

int main(int argc, char **argv)
{
	int timeout_mode = argc > 1 && !strcmp(argv[1], "--timeout");
	const char *path = argc > 1 + timeout_mode ? argv[1 + timeout_mode] : "/dev/accel/accel0";
	struct bo src, dst, a, many[100];
	union cmd cmds[8];
	unsigned int i, bad;
	int fd, fd2;

	fd = open(path, O_RDWR);
	if (fd < 0) {
		fprintf(stderr, "%s: %s\n", path, strerror(errno));
		return 1;
	}
	if (timeout_mode)
		return timeout_test(fd);

	/* 1. 왕복: BO 여러 페이지에 걸친 구간 → 장치 메모리 → 다른 BO의 다른 오프셋 */
	check(!bo_new(fd, 5 * 4096, &src) && !bo_new(fd, 5 * 4096, &dst), "create BOs");
	for (i = 0; i < src.size; i++)
		((uint8_t *)src.map)[i] = i * 7 + 3;
	memset(dst.map, 0, dst.size);
	cmds[0] = dma(DRM_NPU_CMD_DMA_H2D, src.handle, 100, 3 * 4096 + 5, 0x1000);
	cmds[1] = op7(DRM_NPU_CMD_NOP, 0, 0, 0, 0, 0, 0, 0, 0);
	cmds[2] = dma(DRM_NPU_CMD_DMA_D2H, dst.handle, 300, 3 * 4096 + 5, 0x1000);
	check(!submit(fd, cmds, 3), "SUBMIT H2D + NOP + D2H");
	check(!bo_wait(fd, dst.handle, 2000), "BO_WAIT dst");
	check(!memcmp((uint8_t *)dst.map + 300, (uint8_t *)src.map + 100, 3 * 4096 + 5),
	      "data round trip (crosses pages)");
	check(((uint8_t *)dst.map)[299] == 0 && ((uint8_t *)dst.map)[300 + 3 * 4096 + 5] == 0,
	      "nothing written outside the range");

	/* 2. RELU (int8, 제자리) */
	check(!bo_new(fd, 4096, &a), "create BO for compute");
	for (i = 0; i < 64; i++)
		((int8_t *)a.map)[i] = (int8_t)(i * 5 - 160);
	cmds[0] = dma(DRM_NPU_CMD_DMA_H2D, a.handle, 0, 64, 0x10000);
	cmds[1] = op7(DRM_NPU_CMD_RELU, 0, 0x10000, 0x10000, 64, 0, 0, 0, 0);
	cmds[2] = dma(DRM_NPU_CMD_DMA_D2H, a.handle, 0, 64, 0x10000);
	check(!submit(fd, cmds, 3) && !bo_wait(fd, a.handle, 2000), "RELU job");
	for (bad = 0, i = 0; i < 64; i++) {
		int v = (int8_t)(i * 5 - 160);

		bad += ((int8_t *)a.map)[i] != (v > 0 ? v : 0);
	}
	check(!bad, "RELU result");

	/* 3. GEMM 4x8 * 8x4 + bias → int32 */
	{
		enum { M = 4, K = 8, N = 4 };
		int8_t *A = a.map, *B = A + 64;
		int32_t *bias = (int32_t *)((uint8_t *)a.map + 128);
		int32_t *C = (int32_t *)((uint8_t *)a.map + 256);
		int r, c, k;

		for (i = 0; i < M * K; i++)
			A[i] = (int8_t)(i * 3 - 40);
		for (i = 0; i < K * N; i++)
			B[i] = (int8_t)(17 - i * 2);
		for (i = 0; i < N; i++)
			bias[i] = 1000 * (int)i - 1500;
		memset(C, 0, M * N * 4);

		cmds[0] = dma(DRM_NPU_CMD_DMA_H2D, a.handle, 0, 256, 0x20000);
		/* a_off, b_off, bias_off, c_off, m, k, n */
		cmds[1] = op7(DRM_NPU_CMD_GEMM, DRM_NPU_GEMM_F_BIAS,
			      0x20000, 0x20040, 0x20080, 0x20100, M, K, N);
		cmds[2] = dma(DRM_NPU_CMD_DMA_D2H, a.handle, 256, M * N * 4, 0x20100);
		check(!submit(fd, cmds, 3) && !bo_wait(fd, a.handle, 2000), "GEMM job");
		for (bad = 0, r = 0; r < M; r++)
			for (c = 0; c < N; c++) {
				int32_t want = bias[c];

				for (k = 0; k < K; k++)
					want += A[r * K + k] * B[k * N + c];
				bad += C[r * N + c] != want;
			}
		check(!bad, "GEMM result");
	}

	/* 4. 장치가 거부하는 job: 장치 메모리 밖. SUBMIT은 성공하고 BO_WAIT이 EIO */
	cmds[0] = op7(DRM_NPU_CMD_RELU, 0, 0xfffffff0, 0xfffffff0, 64, 0, 0, 0, 0);
	cmds[1] = dma(DRM_NPU_CMD_DMA_D2H, a.handle, 0, 64, 0);
	check(!submit(fd, cmds, 2), "SUBMIT bad job is accepted");
	check(bo_wait(fd, a.handle, 2000) == EIO, "BO_WAIT -> EIO for failed job");
	/* 다음 job이 성공하면 에러가 지워지고, 큐는 계속 쓸 수 있다 */
	cmds[0] = dma(DRM_NPU_CMD_DMA_D2H, a.handle, 0, 64, 0);
	check(!submit(fd, cmds, 1) && !bo_wait(fd, a.handle, 2000), "queue still works after a failure");

	/* 5. 드라이버가 거부하는 입력 */
	cmds[0] = op7(DRM_NPU_CMD_NOP, 0, 0, 0, 0, 0, 0, 0, 0);
	check(submit(fd, cmds, 0) == EINVAL, "num_cmds 0 -> EINVAL");
	check(submit(fd, cmds, 100000) == EINVAL, "too many cmds -> EINVAL");
	cmds[0] = op7(0x77, 0, 0, 0, 0, 0, 0, 0, 0);
	check(submit(fd, cmds, 1) == EINVAL, "unknown opcode -> EINVAL");
	cmds[0] = dma(DRM_NPU_CMD_DMA_H2D, 9999, 0, 64, 0);
	check(submit(fd, cmds, 1) == ENOENT, "unknown handle -> ENOENT");
	cmds[0] = dma(DRM_NPU_CMD_DMA_H2D, a.handle, a.size - 10, 64, 0);
	check(submit(fd, cmds, 1) == EINVAL, "range past BO end -> EINVAL");
	cmds[0] = dma(DRM_NPU_CMD_DMA_H2D, a.handle, 0, 0, 0);
	check(submit(fd, cmds, 1) == EINVAL, "len 0 -> EINVAL");
	cmds[0] = dma(DRM_NPU_CMD_DMA_H2D, a.handle, 0, 64, 0);
	cmds[0].d.flags = 1;
	check(submit(fd, cmds, 1) == EINVAL, "DMA flags != 0 -> EINVAL");
	{
		struct drm_npu_submit s = { .cmds = 0x10, .num_cmds = 1 };

		check(ioctl(fd, DRM_IOCTL_NPU_SUBMIT, &s) && errno == EFAULT, "bad pointer -> EFAULT");
	}

	/* 6. credit_limit(63)보다 많은 job을 한꺼번에: 순서대로 다 끝나야 한다 */
	for (i = 0; i < 100; i++) {
		if (bo_new(fd, 4096, &many[i]))
			break;
		memset(many[i].map, i, 4096);
		cmds[0] = dma(DRM_NPU_CMD_DMA_H2D, many[i].handle, 0, 4096, 0x100000);
		cmds[1] = op7(DRM_NPU_CMD_NOP, 0, 0, 0, 0, 0, 0, 0, 0);
		cmds[2] = dma(DRM_NPU_CMD_DMA_D2H, many[i].handle, 0, 4096, 0x100000);
		if (submit(fd, cmds, 3))
			break;
	}
	check(i == 100, "100 jobs submitted");
	for (bad = 0, i = 0; i < 100; i++)
		bad += bo_wait(fd, many[i].handle, 5000) != 0 ||
		       ((uint8_t *)many[i].map)[4095] != i;
	check(!bad, "100 jobs done with right data");

	/* 7. job이 남은 채로 fd를 닫아도 문제없어야 한다 (dmesg에 BUG/WARN이 없어야 함) */
	fd2 = open(path, O_RDWR);
	if (fd2 >= 0 && !bo_new(fd2, 4096, &src)) {
		cmds[0] = dma(DRM_NPU_CMD_DMA_H2D, src.handle, 0, 4096, 0x200000);
		for (i = 0; i < 50; i++)
			submit(fd2, cmds, 1);
		munmap(src.map, src.size);
		close(fd2);
		check(1, "close fd with jobs in flight");
	}

	syncobj_tests(fd, path);

	close(fd);
	printf("%s\n", failures ? "FAILED" : "PASSED");
	return failures ? 1 : 0;
}

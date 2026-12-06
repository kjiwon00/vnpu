// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * MNIST MLP(784-128-10, INT8) 추론 데모. 게스트에서 실행한다.
 *
 *   호스트: ~/workspace/venv/bin/python tools/mnist_train.py     (data/ 에 모델과 시험 데이터)
 *           gcc -static -O2 -Wall -I include/uapi -o tests/mnist tests/mnist.c
 *   게스트: insmod /vnpu/driver/vnpu.ko && /vnpu/tests/mnist
 *
 * 순서
 *   1. 모델 파일을 HOST BO에 읽고, job 하나로 장치 메모리에 올린다(DMA_H2D 4번). 한 번만.
 *   2. 시험 이미지를 batch 장씩 job으로 보낸다:
 *        DMA_H2D(이미지) → GEMM(W1, b1) → REQUANT → RELU → GEMM(W2, b2) → DMA_D2H(점수)
 *   3. 같은 계산을 CPU로 해서 점수(int32)가 비트 단위로 같은지 보고, 정확도를 낸다.
 *
 * 실행 방식 (-m)
 *   all    시험 이미지 BO 전체를 장치에 두고 job을 모두 넣은 뒤 마지막에 한 번 기다린다 (기본)
 *   sync   batch마다: CPU 전처리 → SUBMIT → 그 job을 기다림(syncobj) → CPU 후처리.
 *          CPU와 NPU가 번갈아 일한다
 *   async  batch마다 입력/출력 BO와 syncobj를 따로 두고(-d개, 기본 2) 파이프라인으로 돌린다.
 *          NPU가 batch j를 계산하는 동안 CPU는 batch j+1을 전처리하고 j-1을 후처리한다
 *   전처리는 이미지를 입력 BO에 복사하고 -w µs/장 만큼 CPU 일을 흉내 낸다(디코딩, 크기 조정 등).
 *   후처리는 점수를 꺼내 argmax를 구한다.
 *
 * 옵션: -n 장 수 (기본 전부), -b batch (기본 100), -s 그림으로 보여 줄 장 수 (기본 3),
 *       -m all|sync|async, -w 전처리 µs/장 (기본 0), -d async 깊이 (기본 2),
 *       -B 벤치마크: sync와 async를 batch, -w를 바꿔 가며 재서 표로 낸다
 * 모두 맞고 CPU 결과와 같으면 0으로 끝난다.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <drm/vnpu_accel.h>

#define IN	784
#define HID	128
#define OUT	10

#define MODEL_MAGIC	0x4D504E56	/* "VNPM" */
#define TEST_MAGIC	0x54504E56	/* "VNPT" */

struct model_hdr {			/* tools/mnist_train.py와 같은 배치, 32바이트 */
	uint32_t magic, version, in, hid, out;
	int32_t mult;
	uint32_t shift;
	int32_t zp;
};

struct test_hdr {			/* 16바이트 */
	uint32_t magic, count, dim, acc_x10000;
};

/* 모델 파일 안의 위치 (헤더 뒤) */
#define F_W1	sizeof(struct model_hdr)
#define F_B1	(F_W1 + IN * HID)
#define F_W2	(F_B1 + HID * 4)
#define F_B2	(F_W2 + HID * OUT)
#define F_END	(F_B2 + OUT * 4)

/* 장치 메모리 배치. 가중치는 한 번 올려 두고, 나머지는 batch마다 덮어쓴다 */
#define D_W1	0x000000u
#define D_B1	0x019000u
#define D_W2	0x01a000u
#define D_B2	0x01b000u
#define D_X	0x020000u			/* int8  [batch][784] */
#define MAX_BATCH 1000
#define MAX_DEPTH 8
#define D_H32	(D_X + 0x100000u)		/* int32 [batch][128] */
#define D_H8	(D_H32 + 0x100000u)		/* int8  [batch][128] */
#define D_Y	(D_H8 + 0x100000u)		/* int32 [batch][10] */

struct bo {
	uint32_t handle;
	uint64_t size;
	void *map;
};

union cmd {
	struct drm_npu_cmd c;
	struct drm_npu_cmd_dma d;
};

static int fd;

static void die(const char *what)
{
	fprintf(stderr, "mnist: %s: %s\n", what, strerror(errno));
	exit(2);
}

static void bo_new(uint64_t size, struct bo *bo)
{
	struct drm_npu_bo_create c = { .size = size, .type = DRM_NPU_BO_HOST };
	struct drm_npu_bo_info i = {};

	if (ioctl(fd, DRM_IOCTL_NPU_BO_CREATE, &c))
		die("BO_CREATE");
	i.handle = c.handle;
	if (ioctl(fd, DRM_IOCTL_NPU_BO_INFO, &i))
		die("BO_INFO");
	bo->handle = c.handle;
	bo->size = i.size;
	bo->map = mmap(NULL, i.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, i.mmap_offset);
	if (bo->map == MAP_FAILED)
		die("mmap");
}

/*
 * 파일 전체를 새 BO에 읽어 넣는다. 보통 메모리로 읽은 뒤 복사한다: BO의 mmap은 PFN 매핑이라
 * 9p(/vnpu)처럼 사용자 버퍼를 get_user_pages로 붙잡는 파일 시스템의 read()는 EFAULT가 난다.
 */
static void bo_from_file(const char *path, struct bo *bo, size_t *len)
{
	struct stat st;
	size_t got = 0;
	ssize_t r;
	char *buf;
	int f = open(path, O_RDONLY);

	if (f < 0 || fstat(f, &st))
		die(path);
	buf = malloc(st.st_size);
	if (!buf)
		die("malloc");
	while (got < (size_t)st.st_size) {
		r = read(f, buf + got, st.st_size - got);
		if (r <= 0)
			die(path);
		got += r;
	}
	close(f);
	bo_new(got, bo);
	memcpy(bo->map, buf, got);
	free(buf);
	*len = got;
}

static double now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void bo_wait(struct bo *bo)
{
	struct timespec ts;
	struct drm_npu_bo_wait w = { .handle = bo->handle };

	clock_gettime(CLOCK_MONOTONIC, &ts);
	w.timeout_ns = (ts.tv_sec + 120) * 1000000000LL + ts.tv_nsec;
	if (ioctl(fd, DRM_IOCTL_NPU_BO_WAIT, &w))
		die("BO_WAIT");
}

static void submit_out(union cmd *cmds, uint32_t n, uint32_t out_sync)
{
	struct drm_npu_submit s = { .cmds = (uintptr_t)cmds, .num_cmds = n, .out_sync = out_sync };

	if (ioctl(fd, DRM_IOCTL_NPU_SUBMIT, &s))
		die("SUBMIT");
}

static void submit(union cmd *cmds, uint32_t n)
{
	submit_out(cmds, n, 0);
}

static uint32_t syncobj_new(void)
{
	struct drm_syncobj_create c = {};

	if (ioctl(fd, DRM_IOCTL_SYNCOBJ_CREATE, &c))
		die("SYNCOBJ_CREATE");
	return c.handle;
}

static void syncobj_wait(uint32_t handle)
{
	struct timespec ts;
	struct drm_syncobj_wait w = { .handles = (uintptr_t)&handle, .count_handles = 1 };

	clock_gettime(CLOCK_MONOTONIC, &ts);
	w.timeout_nsec = (ts.tv_sec + 120) * 1000000000LL + ts.tv_nsec;
	if (ioctl(fd, DRM_IOCTL_SYNCOBJ_WAIT, &w))
		die("SYNCOBJ_WAIT");
}

static union cmd dma(uint16_t op, struct bo *bo, uint64_t off, uint32_t len, uint32_t dev_off)
{
	union cmd u;

	memset(&u, 0, sizeof(u));
	u.d.opcode = op;
	u.d.handle = bo->handle;
	u.d.bo_offset = off;
	u.d.len = len;
	u.d.dev_off = dev_off;
	return u;
}

static union cmd gemm(uint32_t a, uint32_t b, uint32_t bias, uint32_t c,
		      uint32_t m, uint32_t k, uint32_t n)
{
	union cmd u;

	memset(&u, 0, sizeof(u));
	u.c.opcode = DRM_NPU_CMD_GEMM;
	u.c.flags = DRM_NPU_GEMM_F_BIAS;
	u.c.arg[0] = a; u.c.arg[1] = b; u.c.arg[2] = bias; u.c.arg[3] = c;
	u.c.arg[4] = m; u.c.arg[5] = k; u.c.arg[6] = n;
	return u;
}

/* ---- CPU 참조 구현 (DESIGN.md 8.2절과 같은 정수 연산) ---- */

static void cpu_gemm(const int8_t *a, const int8_t *b, const int32_t *bias, int32_t *c,
		     int m, int k, int n)
{
	for (int i = 0; i < m; i++)
		for (int j = 0; j < n; j++) {
			uint32_t acc = (uint32_t)bias[j];	/* 32비트 wraparound */

			for (int p = 0; p < k; p++)
				acc += (uint32_t)(a[i * k + p] * b[p * n + j]);
			c[i * n + j] = (int32_t)acc;
		}
}

static int8_t cpu_requant(int32_t v, int32_t mult, uint32_t shift, int32_t zp)
{
	int64_t t = (int64_t)v * mult;

	if (shift)
		t = (t + (1LL << (shift - 1))) >> shift;
	t += zp;
	return t < -128 ? -128 : t > 127 ? 127 : t;
}

static void cpu_infer(const struct model_hdr *h, const uint8_t *model, const int8_t *x,
		      int32_t *y)
{
	int32_t h32[HID];
	int8_t h8[HID];

	cpu_gemm(x, (const int8_t *)(model + F_W1), (const int32_t *)(model + F_B1), h32, 1, IN, HID);
	for (int i = 0; i < HID; i++) {
		h8[i] = cpu_requant(h32[i], h->mult, h->shift, h->zp);
		if (h8[i] < 0)
			h8[i] = 0;
	}
	cpu_gemm(h8, (const int8_t *)(model + F_W2), (const int32_t *)(model + F_B2), y, 1, HID, OUT);
}

static int argmax(const int32_t *v)
{
	int best = 0;

	for (int i = 1; i < OUT; i++)
		if (v[i] > v[best])
			best = i;
	return best;
}

/* 28x28 이미지를 글자로. 입력은 0 ~ 127 */
static void show(const int8_t *x, int label, int pred, const int32_t *y)
{
	static const char shade[] = " .:-=+*#%@";

	for (int r = 0; r < 28; r++) {
		printf("      ");
		for (int c = 0; c < 28; c++) {
			int v = x[r * 28 + c] * 9 / 127;

			putchar(shade[v]);
			putchar(shade[v]);
		}
		putchar('\n');
	}
	printf("      정답 %d, NPU 예측 %d %s   점수:", label, pred, label == pred ? "(맞음)" : "(틀림)");
	for (int i = 0; i < OUT; i++)
		printf(" %d", y[i]);
	printf("\n\n");
}

/* ---- 실행 ---- */

static const struct model_hdr *mh;
static const int8_t *images;		/* 시험 이미지 [N][784] */
static struct bo test_bo;		/* images가 들어 있는 BO (all 방식의 입력) */
static uint64_t img_base;		/* test_bo 안에서 images의 시작 */
static int32_t *out_y;			/* 결과 점수 [N][10] */

/* batch 하나의 job: x(입력 BO의 in_off)에서 m장 → 점수를 출력 BO의 out_off로 */
static void batch_cmds(union cmd *cmds, struct bo *in, uint64_t in_off, struct bo *out,
		       uint64_t out_off, uint32_t m)
{
	cmds[0] = dma(DRM_NPU_CMD_DMA_H2D, in, in_off, m * IN, D_X);
	cmds[1] = gemm(D_X, D_W1, D_B1, D_H32, m, IN, HID);
	memset(&cmds[2], 0, sizeof(cmds[2]));
	cmds[2].c.opcode = DRM_NPU_CMD_REQUANT;		/* src, dst, count, mult, shift, zp */
	cmds[2].c.arg[0] = D_H32;
	cmds[2].c.arg[1] = D_H8;
	cmds[2].c.arg[2] = m * HID;
	cmds[2].c.arg[3] = (uint32_t)mh->mult;
	cmds[2].c.arg[4] = mh->shift;
	cmds[2].c.arg[5] = (uint32_t)mh->zp;
	memset(&cmds[3], 0, sizeof(cmds[3]));
	cmds[3].c.opcode = DRM_NPU_CMD_RELU;		/* int8, 제자리 */
	cmds[3].c.arg[0] = D_H8;
	cmds[3].c.arg[1] = D_H8;
	cmds[3].c.arg[2] = m * HID;
	cmds[4] = gemm(D_H8, D_W2, D_B2, D_Y, m, HID, OUT);
	cmds[5] = dma(DRM_NPU_CMD_DMA_D2H, out, out_off, m * OUT * 4, D_Y);
}

/* all: 입력은 이미 BO에 있고, job을 모두 넣은 뒤 마지막에 한 번 기다린다 */
static unsigned int run_all(unsigned int count, unsigned int batch)
{
	static struct bo logits;
	union cmd cmds[6];
	unsigned int b, jobs = 0;

	if (!logits.map)
		bo_new((uint64_t)count * OUT * 4, &logits);
	memset(logits.map, 0x55, logits.size);
	for (b = 0; b < count; b += batch) {
		uint32_t m = count - b < batch ? count - b : batch;

		batch_cmds(cmds, &test_bo, img_base + (uint64_t)b * IN, &logits,
			   (uint64_t)b * OUT * 4, m);
		submit(cmds, 6);
		jobs++;
	}
	bo_wait(&logits);
	memcpy(out_y, logits.map, (size_t)count * OUT * 4);
	return jobs;
}

/* 파이프라인 한 칸: batch 하나의 입력 BO, 출력 BO, 완료 syncobj */
struct slot {
	struct bo in, out;
	uint32_t sync;
	unsigned int first, m;		/* 담고 있는 batch */
};

static struct slot slots[MAX_DEPTH];

/* CPU 전처리: 이미지를 입력 BO로 복사하고, 장마다 work_us만큼 CPU 일을 흉내 낸다 */
static void pre(struct slot *sl, unsigned int first, unsigned int m, unsigned int work_us)
{
	double until = now() + m * work_us * 1e-6;

	sl->first = first;
	sl->m = m;
	memcpy(sl->in.map, images + (size_t)first * IN, (size_t)m * IN);
	if (work_us)
		while (now() < until)
			;
}

/* CPU 후처리: job을 기다리고 점수를 꺼낸다 (argmax는 정확도 계산 때 한다) */
static void post(struct slot *sl)
{
	syncobj_wait(sl->sync);
	memcpy(&out_y[(size_t)sl->first * OUT], sl->out.map, (size_t)sl->m * OUT * 4);
}

static void go(struct slot *sl)
{
	union cmd cmds[6];

	batch_cmds(cmds, &sl->in, 0, &sl->out, 0, sl->m);
	submit_out(cmds, 6, sl->sync);
}

/* sync(depth 0)와 async(depth >= 1). 반환값은 job 수 */
static unsigned int run_stream(unsigned int count, unsigned int batch, unsigned int depth,
			       unsigned int work_us)
{
	unsigned int i, j, b, n = 0, ns = depth ? depth : 1;

	for (i = 0; i < ns; i++)
		if (!slots[i].in.map) {
			bo_new(MAX_BATCH * IN, &slots[i].in);
			bo_new(MAX_BATCH * OUT * 4, &slots[i].out);
			slots[i].sync = syncobj_new();
		}

	for (b = 0, j = 0; b < count; b += batch, j++) {
		uint32_t m = count - b < batch ? count - b : batch;
		struct slot *sl = &slots[j % ns];

		if (!depth) {				/* sync: 번갈아 */
			pre(sl, b, m, work_us);
			go(sl);
			post(sl);
			continue;
		}
		if (j >= depth)				/* 이 칸의 앞 batch가 끝났는지 */
			post(sl);
		pre(sl, b, m, work_us);			/* NPU가 앞 batch들을 도는 동안 */
		go(sl);
	}
	n = j;
	for (j = n > depth ? n - depth : 0; depth && j < n; j++)	/* 남은 것 */
		post(&slots[j % ns]);
	return n;
}

static double run(const char *mode, unsigned int count, unsigned int batch, unsigned int depth,
		  unsigned int work_us, unsigned int *jobs)
{
	double t0 = now();

	memset(out_y, 0x55, (size_t)count * OUT * 4);
	if (!strcmp(mode, "all"))
		*jobs = run_all(count, batch);
	else if (!strcmp(mode, "sync"))
		*jobs = run_stream(count, batch, 0, work_us);
	else
		*jobs = run_stream(count, batch, depth, work_us);
	return now() - t0;
}

/* -B: sync와 async를 나란히 */
static int bench(unsigned int count, unsigned int depth, const int32_t *ref)
{
	static const unsigned int batches[] = { 1, 10, 100 };
	static const unsigned int works[] = { 0, 100 };
	unsigned int bi, wi, jobs, bad = 0;

	printf("\n벤치마크: %u장, async 깊이 %u (시간은 장치 지연 모델 기준)\n", count, depth);
	printf("| batch | 전처리 µs/장 | sync | async | 향상 |\n|---|---|---|---|---|\n");
	for (wi = 0; wi < sizeof(works) / sizeof(works[0]); wi++)
		for (bi = 0; bi < sizeof(batches) / sizeof(batches[0]); bi++) {
			double ts, ta;

			ts = run("sync", count, batches[bi], depth, works[wi], &jobs);
			bad += memcmp(out_y, ref, (size_t)count * OUT * 4) != 0;
			ta = run("async", count, batches[bi], depth, works[wi], &jobs);
			bad += memcmp(out_y, ref, (size_t)count * OUT * 4) != 0;
			printf("| %u | %u | %.3f s (%.0f 장/s) | %.3f s (%.0f 장/s) | %.2fx |\n",
			       batches[bi], works[wi], ts, count / ts, ta, count / ta, ts / ta);
			fflush(stdout);
		}
	printf("CPU 참조와 다른 결과를 낸 실행: %u\n%s\n", bad, bad ? "FAILED" : "PASSED");
	return bad ? 1 : 0;
}

int main(int argc, char **argv)
{
	const char *dev = "/dev/accel/accel0";
	const char *model_path = "/vnpu/data/mnist_model.bin";
	const char *test_path = "/vnpu/data/mnist_test.bin";
	const char *mode = "all";
	unsigned int count = 0, batch = 100, nshow = 3, depth = 2, work_us = 0, do_bench = 0;
	struct bo model;
	const struct test_hdr *th;
	const uint8_t *labels;
	size_t mlen, tlen;
	union cmd cmds[4];
	unsigned int i, correct = 0, mismatch = 0, jobs;
	double t0, t_npu, t_cpu;
	int32_t *ref_y;
	int opt;

	while ((opt = getopt(argc, argv, "n:b:s:m:w:d:B")) != -1) {
		switch (opt) {
		case 'n': count = atoi(optarg); break;
		case 'b': batch = atoi(optarg); break;
		case 's': nshow = atoi(optarg); break;
		case 'm': mode = optarg; break;
		case 'w': work_us = atoi(optarg); break;
		case 'd': depth = atoi(optarg); break;
		case 'B': do_bench = 1; break;
		default:
			fprintf(stderr, "usage: %s [-n 장 수] [-b batch] [-s 보여 줄 장 수] "
				"[-m all|sync|async] [-w 전처리 µs/장] [-d async 깊이] [-B]\n", argv[0]);
			return 2;
		}
	}
	if (!batch || batch > MAX_BATCH) {
		fprintf(stderr, "batch는 1 ~ %d\n", MAX_BATCH);
		return 2;
	}
	if (!depth || depth > MAX_DEPTH) {
		fprintf(stderr, "async 깊이는 1 ~ %d\n", MAX_DEPTH);
		return 2;
	}
	if (strcmp(mode, "all") && strcmp(mode, "sync") && strcmp(mode, "async")) {
		fprintf(stderr, "-m은 all, sync, async 중 하나\n");
		return 2;
	}

	fd = open(dev, O_RDWR);
	if (fd < 0)
		die(dev);

	/* 1. 모델 → BO → 장치 메모리 */
	bo_from_file(model_path, &model, &mlen);
	mh = model.map;
	if (mlen != F_END || mh->magic != MODEL_MAGIC || mh->in != IN || mh->hid != HID ||
	    mh->out != OUT) {
		fprintf(stderr, "mnist: %s: 모델 형식이 다르다\n", model_path);
		return 2;
	}
	bo_from_file(test_path, &test_bo, &tlen);
	th = test_bo.map;
	if (th->magic != TEST_MAGIC || th->dim != IN ||
	    tlen != sizeof(*th) + (size_t)th->count * (IN + 1)) {
		fprintf(stderr, "mnist: %s: 시험 데이터 형식이 다르다\n", test_path);
		return 2;
	}
	if (!count || count > th->count)
		count = th->count;
	img_base = sizeof(*th);
	images = (const int8_t *)(th + 1);
	labels = (const uint8_t *)(images + (size_t)th->count * IN);
	out_y = malloc((size_t)count * OUT * 4);
	ref_y = malloc((size_t)count * OUT * 4);
	if (!out_y || !ref_y)
		die("malloc");

	printf("모델 784-%d-10 INT8 (REQUANT mult %d, shift %u), 시험 %u장, batch %u, 방식 %s\n",
	       HID, mh->mult, mh->shift, count, batch, do_bench ? "벤치마크" : mode);

	t0 = now();
	cmds[0] = dma(DRM_NPU_CMD_DMA_H2D, &model, F_W1, IN * HID, D_W1);
	cmds[1] = dma(DRM_NPU_CMD_DMA_H2D, &model, F_B1, HID * 4, D_B1);
	cmds[2] = dma(DRM_NPU_CMD_DMA_H2D, &model, F_W2, HID * OUT, D_W2);
	cmds[3] = dma(DRM_NPU_CMD_DMA_H2D, &model, F_B2, OUT * 4, D_B2);
	submit(cmds, 4);
	bo_wait(&model);
	printf("가중치를 장치 메모리에 올림: %.1f ms\n", (now() - t0) * 1e3);

	/* 2. CPU 참조 구현 */
	t0 = now();
	for (i = 0; i < count; i++)
		cpu_infer(mh, model.map, images + (size_t)i * IN, &ref_y[i * OUT]);
	t_cpu = now() - t0;

	if (do_bench)
		return bench(count, depth, ref_y);

	/* 3. NPU */
	t_npu = run(mode, count, batch, depth, work_us, &jobs);

	/* 4. 비교 */
	for (i = 0; i < count; i++) {
		int pred = argmax(&out_y[i * OUT]);

		mismatch += memcmp(&ref_y[i * OUT], &out_y[i * OUT], OUT * 4) != 0;
		correct += pred == labels[i];
		if (i < nshow)
			show(images + (size_t)i * IN, labels[i], pred, &out_y[i * OUT]);
	}

	printf("NPU: job %u개, %.3f s (%.0f 장/s, 게스트 CPU 참조 구현은 %.3f s)\n",
	       jobs, t_npu, count / t_npu, t_cpu);
	printf("CPU 참조 구현과 점수가 다른 이미지: %u / %u\n", mismatch, count);
	printf("정확도: %u / %u = %.2f%%", correct, count, 100.0 * correct / count);
	if (count == th->count)
		printf("  (호스트 학습 스크립트의 INT8 흉내: %.2f%%)", th->acc_x10000 / 100.0);
	printf("\n%s\n", mismatch ? "FAILED" : "PASSED");

	close(fd);
	return mismatch ? 1 : 0;
}

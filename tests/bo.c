// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * BO_CREATE / BO_INFO / mmap / BO_WAIT / GEM_CLOSE 시험. 게스트에서 실행한다.
 *
 *   호스트: gcc -static -Wall -I include/uapi -o tests/bo tests/bo.c
 *   게스트: insmod /vnpu/driver/vnpu.ko && /vnpu/tests/bo
 *
 * 모두 맞으면 0, 하나라도 틀리면 1로 끝난다.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <drm/vnpu_accel.h>

static int failures;

static void check(int ok, const char *what)
{
	printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
	if (!ok)
		failures++;
}

/* 성공하면 0, 실패하면 errno */
static int bo_create(int fd, uint64_t size, uint32_t type, uint32_t *handle)
{
	struct drm_npu_bo_create args = { .size = size, .type = type };

	if (ioctl(fd, DRM_IOCTL_NPU_BO_CREATE, &args))
		return errno;
	*handle = args.handle;
	return 0;
}

static int bo_info(int fd, uint32_t handle, struct drm_npu_bo_info *info)
{
	memset(info, 0, sizeof(*info));
	info->handle = handle;
	return ioctl(fd, DRM_IOCTL_NPU_BO_INFO, info) ? errno : 0;
}

static int bo_wait(int fd, uint32_t handle, uint32_t pad, int64_t timeout_ns)
{
	struct drm_npu_bo_wait args = { .handle = handle, .pad = pad, .timeout_ns = timeout_ns };

	return ioctl(fd, DRM_IOCTL_NPU_BO_WAIT, &args) ? errno : 0;
}

static int gem_close(int fd, uint32_t handle)
{
	struct drm_gem_close args = { .handle = handle };

	return ioctl(fd, DRM_IOCTL_GEM_CLOSE, &args) ? errno : 0;
}

int main(int argc, char **argv)
{
	const char *path = argc > 1 ? argv[1] : "/dev/accel/accel0";
	struct drm_npu_bo_info info;
	uint32_t h, h2, dummy;
	unsigned int i, bad = 0;
	uint32_t *p;
	int fd, fd2;

	fd = open(path, O_RDWR);
	if (fd < 0) {
		fprintf(stderr, "%s: %s\n", path, strerror(errno));
		return 1;
	}

	/* 만들기와 정보: 크기는 페이지 단위로 올라간다 */
	check(!bo_create(fd, 5000, DRM_NPU_BO_HOST, &h) && h, "BO_CREATE 5000 bytes");
	check(!bo_info(fd, h, &info), "BO_INFO");
	printf("      handle %u, type %u, size %llu, mmap_offset 0x%llx\n", h, info.type,
	       (unsigned long long)info.size, (unsigned long long)info.mmap_offset);
	check(info.type == DRM_NPU_BO_HOST, "type is HOST");
	check(info.size == 8192, "size rounded up to 8192");
	check(info.mmap_offset && !(info.mmap_offset & 0xfff), "mmap_offset is page aligned");

	/* mmap: 쓰고, 다시 매핑해서 같은 내용이 보이는지 (같은 페이지인지) */
	p = mmap(NULL, info.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, info.mmap_offset);
	check(p != MAP_FAILED, "mmap");
	if (p != MAP_FAILED) {
		for (i = 0; i < info.size / 4; i++)
			p[i] = i ^ 0xa5a5a5a5;
		munmap(p, info.size);
		p = mmap(NULL, info.size, PROT_READ, MAP_SHARED, fd, info.mmap_offset);
		check(p != MAP_FAILED, "mmap again");
		if (p != MAP_FAILED) {
			for (i = 0; i < info.size / 4; i++)
				bad += p[i] != (i ^ 0xa5a5a5a5);
			check(!bad, "data survives remap");
			munmap(p, info.size);
		}
	}

	/* 두 번째 BO는 다른 handle, 다른 offset */
	check(!bo_create(fd, 4096, DRM_NPU_BO_HOST, &h2) && h2 != h, "second BO has its own handle");

	/* handle은 fd마다 따로: 다른 fd에서는 보이지 않는다 */
	fd2 = open(path, O_RDWR);
	check(fd2 >= 0 && bo_info(fd2, h, &info) == ENOENT, "handle is per-fd (ENOENT on other fd)");
	if (fd2 >= 0)
		close(fd2);

	/* 거부해야 하는 입력 */
	check(bo_create(fd, 0, DRM_NPU_BO_HOST, &dummy) == EINVAL, "size 0 -> EINVAL");
	check(bo_create(fd, 1ULL << 40, DRM_NPU_BO_HOST, &dummy) == EINVAL, "size too big -> EINVAL");
	check(bo_create(fd, 4096, DRM_NPU_BO_DEVICE, &dummy) == EOPNOTSUPP, "DEVICE -> EOPNOTSUPP");
	check(bo_create(fd, 4096, 77, &dummy) == EINVAL, "unknown type -> EINVAL");
	check(bo_info(fd, 9999, &info) == ENOENT, "unknown handle -> ENOENT");

	/* BO_WAIT: job이 없으면 바로 끝난다 (timeout 0 = 기다리지 않고 상태만 본다) */
	check(!bo_wait(fd, h, 0, 0), "BO_WAIT idle BO");
	check(bo_wait(fd, h, 1, 0) == EINVAL, "BO_WAIT pad != 0 -> EINVAL");
	check(bo_wait(fd, 9999, 0, 0) == ENOENT, "BO_WAIT unknown handle -> ENOENT");

	/* 닫기: 닫은 handle은 더 이상 찾을 수 없다 */
	check(!gem_close(fd, h), "GEM_CLOSE");
	check(bo_info(fd, h, &info) == ENOENT, "closed handle -> ENOENT");
	/* h2는 일부러 닫지 않는다: close(fd)가 정리해야 한다 */

	close(fd);
	printf("%s\n", failures ? "FAILED" : "PASSED");
	return failures ? 1 : 0;
}

// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * DRM_IOCTL_NPU_GET_PARAM 시험. 게스트에서 실행한다.
 *
 *   호스트: gcc -static -Wall -I include/uapi -o tests/get_param tests/get_param.c
 *   게스트: insmod /vnpu/driver/vnpu.ko && /vnpu/tests/get_param
 *
 * 네 param 값을 출력하고, 거부해야 하는 입력(모르는 param, pad != 0)을 확인한다.
 * 모두 맞으면 0, 하나라도 틀리면 1로 끝난다.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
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
static int get_param(int fd, uint32_t param, uint32_t pad, uint64_t *value)
{
	struct drm_npu_param args = { .param = param, .pad = pad };

	if (ioctl(fd, DRM_IOCTL_NPU_GET_PARAM, &args))
		return errno;
	*value = args.value;
	return 0;
}

int main(int argc, char **argv)
{
	const char *path = argc > 1 ? argv[1] : "/dev/accel/accel0";
	static const struct {
		uint32_t param;
		const char *name;
	} params[] = {
		{ DRM_NPU_PARAM_DEVICE_VERSION, "DEVICE_VERSION" },
		{ DRM_NPU_PARAM_FW_VERSION,     "FW_VERSION" },
		{ DRM_NPU_PARAM_NUM_QUEUES,     "NUM_QUEUES" },
		{ DRM_NPU_PARAM_DEVMEM_SIZE,    "DEVMEM_SIZE" },
	};
	uint64_t v;
	unsigned int i;
	int fd, err;

	fd = open(path, O_RDWR);
	if (fd < 0) {
		fprintf(stderr, "%s: %s\n", path, strerror(errno));
		return 1;
	}

	for (i = 0; i < sizeof(params) / sizeof(params[0]); i++) {
		err = get_param(fd, params[i].param, 0, &v);
		if (err) {
			printf("FAIL  %s: %s\n", params[i].name, strerror(err));
			failures++;
			continue;
		}
		printf("      %-15s 0x%llx (%llu)\n", params[i].name,
		       (unsigned long long)v, (unsigned long long)v);
	}

	/* 값이 계약과 맞는지: 장치 major 1, 펌웨어가 올라가 있음, job 큐 1개 이상, 메모리 4KiB 배수 */
	check(!get_param(fd, DRM_NPU_PARAM_DEVICE_VERSION, 0, &v) && (v >> 16) == 1,
	      "DEVICE_VERSION major is 1");
	check(!get_param(fd, DRM_NPU_PARAM_FW_VERSION, 0, &v) && v != 0,
	      "FW_VERSION is set (firmware loaded)");
	check(!get_param(fd, DRM_NPU_PARAM_NUM_QUEUES, 0, &v) && v >= 1,
	      "NUM_QUEUES >= 1");
	check(!get_param(fd, DRM_NPU_PARAM_DEVMEM_SIZE, 0, &v) && v && !(v & 0xfff),
	      "DEVMEM_SIZE is a non-zero multiple of 4KiB");

	/* 거부해야 하는 입력 */
	check(get_param(fd, 0xffff, 0, &v) == EINVAL, "unknown param -> EINVAL");
	check(get_param(fd, DRM_NPU_PARAM_FW_VERSION, 1, &v) == EINVAL,
	      "pad != 0 -> EINVAL");

	close(fd);
	printf("%s\n", failures ? "FAILED" : "PASSED");
	return failures ? 1 : 0;
}

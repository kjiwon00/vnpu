/* SPDX-License-Identifier: GPL-2.0-only WITH Linux-syscall-note */
/*
 * vnpu 사용자 공간 인터페이스 (DESIGN.md 11절).
 *
 * 커널 드라이버와 사용자 공간(libnpu, 테스트)이 함께 include한다.
 * 장치와의 계약(npu_hw.h)과는 별개다: 여기 값은 장치에 그대로 전달되지 않는다.
 *
 * 규칙 (Documentation/process/botching-up-ioctls.rst)
 *  - 필드는 고정 크기 타입(__u32, __u64)만 쓰고, 64비트 필드는 8바이트 경계에 둔다.
 *    32비트와 64비트 사용자 공간에서 구조체 배치가 같아야 하기 때문이다.
 *  - pad와 예약 필드는 0이어야 한다. 드라이버는 0이 아니면 -EINVAL로 거부한다.
 *    그래야 나중에 그 칸에 의미를 붙여도 옛 프로그램과 구별할 수 있다.
 */
#ifndef __VNPU_ACCEL_H__
#define __VNPU_ACCEL_H__

#include <drm/drm.h>

#if defined(__cplusplus)
extern "C" {
#endif

#define DRM_NPU_GET_PARAM		0x00

#define DRM_IOCTL_NPU_GET_PARAM \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_NPU_GET_PARAM, struct drm_npu_param)

/*
 * GET_PARAM의 param 값. admin GET_PARAM(NPU_PARAM_*)과 번호가 다르다.
 * 드라이버는 probe에서 알아 둔 값을 돌려주고 장치에 명령을 보내지 않는다.
 */
#define DRM_NPU_PARAM_DEVICE_VERSION	0	/* NPU_REG_VERSION: major << 16 | minor */
#define DRM_NPU_PARAM_FW_VERSION	1	/* 올라간 펌웨어: major << 16 | minor */
#define DRM_NPU_PARAM_NUM_QUEUES	2	/* 쓸 수 있는 job 큐 수 (admin 큐 제외) */
#define DRM_NPU_PARAM_DEVMEM_SIZE	3	/* 장치 메모리(BAR2) 크기, 바이트 */

/**
 * struct drm_npu_param - DRM_IOCTL_NPU_GET_PARAM의 인자
 * @param: [in] DRM_NPU_PARAM_*. 모르는 값이면 -EINVAL
 * @pad: [in] 0이어야 한다
 * @value: [out] 값
 */
struct drm_npu_param {
	__u32 param;
	__u32 pad;
	__u64 value;
};

#if defined(__cplusplus)
}
#endif

#endif /* __VNPU_ACCEL_H__ */

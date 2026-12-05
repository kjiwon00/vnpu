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
#define DRM_NPU_BO_CREATE		0x01
#define DRM_NPU_BO_INFO			0x02

#define DRM_IOCTL_NPU_GET_PARAM \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_NPU_GET_PARAM, struct drm_npu_param)
#define DRM_IOCTL_NPU_BO_CREATE \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_NPU_BO_CREATE, struct drm_npu_bo_create)
#define DRM_IOCTL_NPU_BO_INFO \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_NPU_BO_INFO, struct drm_npu_bo_info)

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

/*
 * BO 종류. HOST는 게스트 RAM(shmem)에 있어 mmap으로 읽고 쓰고, 장치는 job의 DMA 명령으로
 * 옮긴다. DEVICE는 장치 메모리(BAR2)의 한 구역으로, 아직 지원하지 않는다(-EOPNOTSUPP).
 */
#define DRM_NPU_BO_HOST			0
#define DRM_NPU_BO_DEVICE		1

/**
 * struct drm_npu_bo_create - DRM_IOCTL_NPU_BO_CREATE의 인자
 * @size: [in] 바이트. 0이면 -EINVAL. 페이지 단위로 올려 할당한다(실제 크기는 BO_INFO로)
 * @type: [in] DRM_NPU_BO_*
 * @handle: [out] 이 fd에서 쓰는 BO 번호. 닫을 때는 DRM_IOCTL_GEM_CLOSE
 *
 * DMA 주소나 장치 메모리 오프셋은 돌려주지 않는다. 장치에 넘길 때는 handle과
 * BO 안의 오프셋으로 가리키고, 드라이버가 검증해서 번역한다 (DESIGN.md 원칙 1).
 */
struct drm_npu_bo_create {
	__u64 size;
	__u32 type;
	__u32 handle;
};

/**
 * struct drm_npu_bo_info - DRM_IOCTL_NPU_BO_INFO의 인자
 * @handle: [in] BO_CREATE가 준 handle. 없으면 -ENOENT
 * @type: [out] DRM_NPU_BO_*
 * @size: [out] 할당된 크기, 바이트 (페이지 단위)
 * @mmap_offset: [out] 이 fd로 mmap()할 때 offset 인자로 넘기는 값. HOST BO만 의미가 있다
 */
struct drm_npu_bo_info {
	__u32 handle;
	__u32 type;
	__u64 size;
	__u64 mmap_offset;
};

#if defined(__cplusplus)
}
#endif

#endif /* __VNPU_ACCEL_H__ */

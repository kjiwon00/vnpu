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
#define DRM_NPU_SUBMIT			0x03
#define DRM_NPU_BO_WAIT			0x04

#define DRM_IOCTL_NPU_GET_PARAM \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_NPU_GET_PARAM, struct drm_npu_param)
#define DRM_IOCTL_NPU_BO_CREATE \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_NPU_BO_CREATE, struct drm_npu_bo_create)
#define DRM_IOCTL_NPU_BO_INFO \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_NPU_BO_INFO, struct drm_npu_bo_info)
#define DRM_IOCTL_NPU_SUBMIT \
	DRM_IOW(DRM_COMMAND_BASE + DRM_NPU_SUBMIT, struct drm_npu_submit)
#define DRM_IOCTL_NPU_BO_WAIT \
	DRM_IOW(DRM_COMMAND_BASE + DRM_NPU_BO_WAIT, struct drm_npu_bo_wait)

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

/*
 * job 명령 (DESIGN.md 8.2절). opcode 값과 GEMM/RELU/REQUANT 인자 배치는 장치 명령과 같다.
 * 다른 점은 DMA 명령 하나뿐이다: 장치는 SG 구간을 받지만, 사용자는 (BO handle, BO 안의
 * 오프셋, 길이)를 주고 드라이버가 SG 목록으로 번역한다.
 *
 * 장치 메모리 오프셋(dev_off, a_off 등)은 지금은 장치 메모리 안의 바이트 오프셋을 그대로 쓴다.
 * DEVICE BO가 생기면 (handle, 오프셋)으로 바꿀 수 있다.
 */
#define DRM_NPU_CMD_NOP			0x01
#define DRM_NPU_CMD_DMA_H2D		0x02	/* HOST BO -> 장치 메모리 */
#define DRM_NPU_CMD_DMA_D2H		0x03	/* 장치 메모리 -> HOST BO */
#define DRM_NPU_CMD_GEMM		0x10
#define DRM_NPU_CMD_RELU		0x11
#define DRM_NPU_CMD_REQUANT		0x12

#define DRM_NPU_GEMM_F_BIAS		(1u << 0)
#define DRM_NPU_RELU_F_I32		(1u << 0)

/**
 * struct drm_npu_cmd - job 명령 한 칸 (32바이트). NOP, GEMM, RELU, REQUANT
 * @opcode: DRM_NPU_CMD_*
 * @flags: 명령별 DRM_NPU_*_F_*
 * @arg: 장치 명령의 인자 그대로 (npu_cmd_gemm 등의 opcode, flags 뒤). NOP은 모두 0
 */
struct drm_npu_cmd {
	__u16 opcode;
	__u16 flags;
	__u32 arg[7];
};

/**
 * struct drm_npu_cmd_dma - DMA_H2D / DMA_D2H 명령 한 칸 (32바이트)
 * @opcode: DRM_NPU_CMD_DMA_H2D 또는 DRM_NPU_CMD_DMA_D2H
 * @flags: 0
 * @handle: HOST BO handle
 * @bo_offset: BO 안의 시작 바이트
 * @len: 바이트 수, 1 이상. bo_offset + len <= BO 크기
 * @dev_off: 장치 메모리 안의 시작 바이트
 * @rsvd: 0
 */
struct drm_npu_cmd_dma {
	__u16 opcode;
	__u16 flags;
	__u32 handle;
	__u64 bo_offset;
	__u32 len;
	__u32 dev_off;
	__u32 rsvd[2];
};

/**
 * struct drm_npu_submit - DRM_IOCTL_NPU_SUBMIT의 인자
 * @cmds: [in] 32바이트 칸의 배열 포인터. 칸마다 opcode를 보고 drm_npu_cmd 또는
 *        drm_npu_cmd_dma로 읽는다
 * @num_cmds: [in] 칸 수, 1 이상
 * @pad: [in] 0
 * @in_syncs: [in] 기다릴 syncobj handle(__u32)의 배열 포인터. in_sync_count가 0이면 무시
 * @in_sync_count: [in] in_syncs의 개수, 0 ~ DRM_NPU_MAX_IN_SYNCS
 * @out_sync: [in] job이 끝나면 signal될 syncobj handle. 0이면 쓰지 않는다
 *
 * job을 큐에 넣고 바로 돌아온다. 끝났는지는 두 가지로 안다.
 *   - out_sync: SUBMIT이 그 syncobj의 fence를 이 job의 완료 fence로 바꿔 넣는다.
 *     DRM_IOCTL_SYNCOBJ_WAIT으로 이 job 하나만 기다릴 수 있다.
 *   - BO_WAIT: job이 쓰는 BO를 기다린다. job이 실패했으면 -EIO를 돌려준다.
 *
 * in_syncs의 syncobj마다 지금 들어 있는 fence가 모두 signal된 뒤에 job이 실행된다
 * (명시적 의존성). fence가 없는 syncobj는 -EINVAL, 없는 handle은 -ENOENT다.
 * 앞 job이 실패해도 뒤 job은 실행된다. 실패는 BO_WAIT의 -EIO로 확인한다.
 *
 * 4단계의 16바이트 인자(in_syncs 이전)로 부른 프로그램도 그대로 동작한다.
 * DRM 코어가 모자란 뒤쪽을 0으로 채운다.
 */
#define DRM_NPU_MAX_IN_SYNCS		64

struct drm_npu_submit {
	__u64 cmds;
	__u32 num_cmds;
	__u32 pad;
	__u64 in_syncs;
	__u32 in_sync_count;
	__u32 out_sync;
};

/**
 * struct drm_npu_bo_wait - DRM_IOCTL_NPU_BO_WAIT의 인자
 * @handle: [in] BO handle. 없으면 -ENOENT
 * @pad: [in] 0
 * @timeout_ns: [in] 절대 시각(CLOCK_MONOTONIC, ns). 지나면 -ETIMEDOUT.
 *              0이면 기다리지 않고 지금 상태만 본다
 *
 * 그 BO를 읽거나 쓰는 job이 모두 끝날 때까지 기다린다. 절대 시각이라 시그널로 끊겨
 * 다시 불려도 기다리는 시간이 늘어나지 않는다 (rocket, ethosu와 같다).
 */
struct drm_npu_bo_wait {
	__u32 handle;
	__u32 pad;
	__s64 timeout_ns;
};

#if defined(__cplusplus)
}
#endif

#endif /* __VNPU_ACCEL_H__ */

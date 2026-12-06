/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * vnpu 드라이버 내부 헤더. 장치 전체를 나타내는 struct vnpu_dev와 레지스터 접근, 하드웨어 제어.
 * 장치와의 계약(레지스터, 큐, 명령 형식)은 npu_hw.h에 있다.
 *
 * 부분별 구조체와 함수는 각자의 헤더에 있다.
 *   vnpu_ring.h   struct vnpu_queue, SQ/CQ ring
 *   vnpu_admin.h  struct vnpu_admin, admin 명령, IRQ 벡터
 *   vnpu_fw.h     struct vnpu_fw, 펌웨어 로딩
 *   vnpu_job.h    struct vnpu_job_queue, vnpu_file_priv, vnpu_job (drm_sched)
 * vnpu_dev가 값으로 품는 구조체(vnpu_fw, vnpu_admin)의 헤더만 여기서 include한다.
 * vnpu_queue, vnpu_job_queue는 포인터로만 들고 있으므로, 필드를 쓰는 .c가
 * 각자의 헤더(vnpu_ring.h, vnpu_job.h)를 직접 include한다.
 */
#ifndef VNPU_DRV_H
#define VNPU_DRV_H

#include <linux/io.h>
#include <linux/types.h>
#include <drm/drm_device.h>

#include "npu_hw.h"
#include "vnpu_admin.h"
#include "vnpu_fw.h"

#define DRIVER_NAME		"vnpu"
#define DRIVER_DESC		"Virtual NPU (QEMU) accel driver"

/* CSTS 전환을 기다리는 최대 시간 (DESIGN.md 4.1: 양쪽 전환 모두 timeout을 둔다) */
#define VNPU_CSTS_TIMEOUT_MS	1000

struct vnpu_job_queue;
struct vnpu_queue;

struct vnpu_dev {
	struct drm_device drm;		/* 첫 멤버: devm_drm_dev_alloc()이 이 구조체째로 할당한다 */

	void __iomem *regs;		/* BAR0: 레지스터 + doorbell */
	resource_size_t devmem_start;	/* BAR2: 장치 메모리 (단계 3에서 사용) */
	resource_size_t devmem_size;

	u32 version;			/* NPU_REG_VERSION */
	u32 cap;			/* NPU_REG_CAP */

	struct vnpu_fw fw;		/* 펌웨어 이미지와 상태 (vnpu_fw.h) */
	struct vnpu_admin vadmin;	/* admin 명령 대기 상태 (vnpu_admin.h) */
	/* queues[0] = admin, queues[1..max_qid] = job 큐. 개수는 CAP.NQ로 정한다 (vnpu_ring.h) */
	struct vnpu_queue *queues;
	unsigned int max_qid;
	unsigned int queue_count;
	/* job_queues[i]는 queues[i + 1]의 스케줄러 (vnpu_job.h). vnpu_job_init이 만든다 */
	struct vnpu_job_queue *job_queues;
	unsigned int job_queue_count;	/* min(VNPU_JOB_QUEUES, max_qid) */
};

static inline struct vnpu_dev *to_vnpu(struct drm_device *drm)
{
	return container_of(drm, struct vnpu_dev, drm);
}

/* BAR0 접근. 장치는 4바이트 접근만 받는다 */
static inline u32 vnpu_rd32(struct vnpu_dev *vdev, u32 reg)
{
	return readl(vdev->regs + reg);
}

static inline void vnpu_wr32(struct vnpu_dev *vdev, u32 reg, u32 val)
{
	writel(val, vdev->regs + reg);
}

/* ---- 하드웨어 제어 (vnpu_drv.c, 커지면 vnpu_hw.c로 옮긴다) ---- */
int vnpu_hw_check_id(struct vnpu_dev *vdev);
int vnpu_hw_wait_csts(struct vnpu_dev *vdev, u32 mask, u32 val,
		      unsigned int timeout_ms);
int vnpu_hw_disable(struct vnpu_dev *vdev);
int vnpu_hw_enable(struct vnpu_dev *vdev);

#endif /* VNPU_DRV_H */

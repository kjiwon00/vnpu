/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * vnpu 드라이버 내부 헤더. 드라이버 파일끼리 공유하는 구조체와 함수 선언.
 * 장치와의 계약(레지스터, 큐, 명령 형식)은 npu_hw.h에 있다.
 */
#ifndef VNPU_DRV_H
#define VNPU_DRV_H

#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/types.h>
#include <drm/drm_device.h>

#include "npu_hw.h"

#define DRIVER_NAME		"vnpu"
#define DRIVER_DESC		"Virtual NPU (QEMU) accel driver"

/* CSTS 전환을 기다리는 최대 시간 (DESIGN.md 4.1: 양쪽 전환 모두 timeout을 둔다) */
#define VNPU_CSTS_TIMEOUT_MS	1000

struct vnpu_admin {
        struct mutex lock;              /* admin 명령은 한 번에 하나 */
        struct completion done;
        u16 cid;                        /* 지금 기다리는 명령의 cid. 명령마다 1씩 올린다 */
        struct npu_cqe cqe;             /* complete 콜백이 복사해 둔 CQE */
};

/* 펌웨어 이미지와 상태 (vnpu_fw.c) */
struct vnpu_fw {
	const char *name;	/* 읽은 파일 이름 (로그, debugfs용) */
	void *buf;		/* 이미지 사본. 장치가 FW_LOAD 때 DMA로 읽는다 */
	dma_addr_t dma_addr;
	size_t size;
	u32 version;		/* FW_LOAD의 CQE result. major << 16 | minor */
};

struct vnpu_dev;

/*
 * SQ/CQ 한 쌍 (DESIGN.md 5절). qid 0은 admin, 1 ~ CAP.NQ는 job 큐.
 * SQ n의 완료는 CQ n, CQ n의 인터럽트는 MSI-X 벡터 n으로 고정이라 벡터 번호는 따로 두지 않는다.
 *
 * ring 메모리는 probe에서 한 번 할당하고, 리셋/복구 때는 인덱스와 phase만 되돌린다
 * (NVMe의 nvme_alloc_queue / nvme_init_queue 구분).
 */
struct vnpu_queue {
	struct vnpu_dev *vdev;
	u16 qid;
	u16 q_depth;			/* 엔트리 수, 2 ~ NPU_MAX_QUEUE_ENTRIES */

	struct npu_sqe *sqes;		/* SQ ring: 64B x q_depth */
	struct npu_cqe *cqes;		/* CQ ring: 16B x q_depth */
	dma_addr_t sq_dma_addr;
	dma_addr_t cq_dma_addr;
	void __iomem *db;		/* 이 큐의 doorbell 페이지: regs + NPU_DB_OFFSET(qid) */

	/* 제출 쪽 */
	spinlock_t sq_lock;
	u16 sq_tail __guarded_by(&sq_lock);

	/*
	 * 완료 쪽. 이 큐의 IRQ 핸들러만 쓴다(한 벡터의 핸들러는 동시에 두 번 돌지 않는다).
	 * sq_head는 CQE의 sq_head로 갱신하고, 제출 쪽이 SQ full 판정에 읽는다
	 * (DESIGN.md 5.3). 쓰는 쪽이 하나뿐이라 WRITE_ONCE/READ_ONCE로 충분하다.
	 * 오래된 값을 읽으면 실제보다 가득 찬 것으로 볼 뿐이라 안전하다.
	 */
	u16 cq_head;
	u16 sq_head;
	u8 cq_phase;			/* 기대하는 phase. 첫 바퀴는 1 */

	/* CQE 하나마다 부른다. admin은 대기자를 깨우고, job 큐는 fence를 signal한다 */
	void (*complete)(struct vnpu_queue *q, const struct npu_cqe *cqe);
};

struct vnpu_dev {
	struct drm_device drm;		/* 첫 멤버: devm_drm_dev_alloc()이 이 구조체째로 할당한다 */

	void __iomem *regs;		/* BAR0: 레지스터 + doorbell */
	resource_size_t devmem_start;	/* BAR2: 장치 메모리 (단계 3에서 사용) */
	resource_size_t devmem_size;

	u32 version;			/* NPU_REG_VERSION */
	u32 cap;			/* NPU_REG_CAP */

	struct vnpu_fw fw;		/* 펌웨어 이미지와 상태 (vnpu_fw.c) */
	struct vnpu_admin vadmin;	/* admin 명령 대기 상태 (vnpu_admin.c) */
	/* queues[0] = admin, queues[1..max_qid] = job 큐. 개수는 CAP.NQ로 정한다 */
	struct vnpu_queue *queues;
	unsigned int max_qid;
	unsigned int queue_count;
	/* 단계 2 이후: 펌웨어 상태 ... */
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

/* ---- SQ/CQ ring (vnpu_ring.c) ---- */
int vnpu_ring_alloc(struct vnpu_dev *vdev, struct vnpu_queue *q, u16 qid,
		    u16 depth);
void vnpu_ring_init(struct vnpu_queue *q);
int vnpu_ring_submit(struct vnpu_queue *q, const struct npu_sqe *sqe);
bool vnpu_ring_process_cq(struct vnpu_queue *q);
irqreturn_t vnpu_ring_irq(int irq, void *data);

/* ---- admin 큐와 명령 (vnpu_admin.c). 모두 프로세스 문맥에서만 ---- */
int vnpu_irq_init(struct vnpu_dev *vdev);		/* MSI-X 벡터 할당, max_qid 결정 */
int vnpu_admin_alloc(struct vnpu_dev *vdev);		/* probe에서 한 번 */
void vnpu_admin_setup(struct vnpu_dev *vdev);		/* EN=0 상태에서, EN=1 직전마다 */
int vnpu_admin_cmd(struct vnpu_dev *vdev, struct npu_sqe *sqe,
		   struct npu_cqe *cqe_out);
int vnpu_admin_get_param(struct vnpu_dev *vdev, u32 param, u64 *val);
int vnpu_admin_fw_load(struct vnpu_dev *vdev, dma_addr_t addr, u32 size,
		       u32 *version);

/* ---- 펌웨어 (vnpu_fw.c). 프로세스 문맥에서만 ---- */
int vnpu_fw_init(struct vnpu_dev *vdev);		/* probe에서 한 번, EN=1 전 */
int vnpu_fw_boot(struct vnpu_dev *vdev);		/* RDY=1 뒤, probe와 복구마다 */

#endif /* VNPU_DRV_H */

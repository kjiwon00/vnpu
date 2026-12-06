/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * vnpu SQ/CQ ring (vnpu_ring.c, DESIGN.md 5절). admin 큐와 job 큐가 함께 쓴다.
 */
#ifndef VNPU_RING_H
#define VNPU_RING_H

#include <linux/interrupt.h>
#include <linux/spinlock.h>
#include <linux/types.h>

#include "npu_hw.h"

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

int vnpu_ring_alloc(struct vnpu_dev *vdev, struct vnpu_queue *q, u16 qid,
		    u16 depth);
void vnpu_ring_init(struct vnpu_queue *q);
int vnpu_ring_submit(struct vnpu_queue *q, const struct npu_sqe *sqe);
bool vnpu_ring_process_cq(struct vnpu_queue *q);
irqreturn_t vnpu_ring_irq(int irq, void *data);
int vnpu_ring_request_irq(struct vnpu_queue *q);	/* vnpu_ring_alloc() 뒤, probe에서 */

#endif /* VNPU_RING_H */

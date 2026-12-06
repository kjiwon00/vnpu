// SPDX-License-Identifier: GPL-2.0-only
/*
 * vnpu: SQ/CQ ring (DESIGN.md 5절).
 *
 * admin 큐와 job 큐가 함께 쓰는 아래층이다. 명령의 의미(cid 배정, 완료 대기, fence)는
 * 모르고, 칸에 쓰고 doorbell을 누르고 CQE를 꺼내 q->complete()에 넘기는 일만 한다.
 * 참고: drivers/nvme/host/pci.c (nvme_alloc_queue, nvme_init_queue, nvme_sq_copy_cmd,
 *       nvme_poll_cq, nvme_irq)
 *
 * 수명:
 *   vnpu_ring_alloc()  probe에서 한 번. ring 메모리 할당 (해제는 devres가 한다)
 *   vnpu_ring_init()   장치에 큐를 알리기 직전마다(probe, 복구). 인덱스/phase/메모리 초기화
 *   vnpu_ring_submit() SQE 하나 제출
 *   vnpu_ring_irq()    MSI-X 핸들러. CQE를 모두 처리한다
 */

#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/pci.h>

#include "vnpu_drv.h"
#include "vnpu_ring.h"

#define SQ_SIZE(q)	((size_t)(q)->q_depth * sizeof(struct npu_sqe))
#define CQ_SIZE(q)	((size_t)(q)->q_depth * sizeof(struct npu_cqe))

/*
 * ring 메모리 할당. 큐 하나에 SQ, CQ 하나씩.
 *
 * - 정렬: 장치는 4KiB 정렬을 요구한다. dma_alloc_coherent()는 PAGE_SIZE 이상으로 정렬된
 *   주소를 돌려주므로 따로 맞출 필요가 없다.
 * - 해제: dmam_*(devres)라서 driver detach 때 자동으로 풀린다. remove()가 먼저 RDY=0을
 *   확인하고 devres는 그 뒤에 풀리므로 "RDY=0 뒤에만 해제" 원칙(DESIGN.md 4.4)이 지켜진다.
 *   그래서 vnpu_ring_free()가 따로 없고, probe 실패 경로에서도 되돌릴 것이 없다.
 */
int vnpu_ring_alloc(struct vnpu_dev *vdev, struct vnpu_queue *q, u16 qid,
		    u16 depth)
{
	struct device *dev = vdev->drm.dev;

	if (depth < 2 || depth > NPU_MAX_QUEUE_ENTRIES)
		return -EINVAL;

	q->vdev = vdev;
	q->qid = qid;
	q->q_depth = depth;
	q->db = vdev->regs + NPU_DB_OFFSET(qid);
	q->cq_phase = 1;
	spin_lock_init(&q->sq_lock);

	q->sqes = dmam_alloc_coherent(dev, SQ_SIZE(q), &q->sq_dma_addr,
				      GFP_KERNEL);
	if (!q->sqes)
		return -ENOMEM;

	q->cqes = dmam_alloc_coherent(dev, CQ_SIZE(q), &q->cq_dma_addr,
				      GFP_KERNEL);
	if (!q->cqes)
		return -ENOMEM;

	return 0;
}

/*
 * 장치에 큐를 알리기 직전(admin: AQA/ASQ/ACQ 쓰기 전, job: CREATE_CQ 전)에 부른다.
 * 리셋 뒤에는 장치 쪽 큐가 모두 사라지므로 드라이버 쪽 상태도 처음으로 되돌린다.
 *
 * 부르는 쪽이 보장할 것: 장치가 이 큐를 쓰고 있지 않다(RDY=0이거나 아직 만들기 전),
 * 그리고 이 큐의 IRQ 핸들러가 돌고 있지 않다(복구 경로라면 synchronize_irq() 뒤).
 */
void vnpu_ring_init(struct vnpu_queue *q)
{
	/* DESIGN.md 5.3: CQ는 0으로 채워 넘긴다. phase 0인 빈 칸을 새 CQE로 보지 않기 위해서다 */
	memset(q->cqes, 0, CQ_SIZE(q));
	memset(q->sqes, 0, SQ_SIZE(q));

	q->cq_head = 0;
	q->cq_phase = 1;
	WRITE_ONCE(q->sq_head, 0);

	spin_lock(&q->sq_lock);
	q->sq_tail = 0;
	spin_unlock(&q->sq_lock);

	/*
	 * 위 메모리 쓰기는 장치가 이 큐를 알게 되는 writel(ASQ/EN) 또는
	 * 그 뒤의 CREATE_CQ doorbell보다 먼저 보인다. writel()에 쓰기 barrier가 들어 있다.
	 */
}

/*
 * SQE 하나를 tail 칸에 복사하고 SQ tail doorbell을 쓴다.
 * sqe->cid는 부르는 쪽이 채운다(admin과 job이 cid를 따로 관리한다).
 *
 * 반환: 0, 또는 SQ가 가득 찼으면 -EBUSY.
 * job 큐는 drm_sched의 credit_limit이 먼저 막아 주므로 -EBUSY는 안전장치다.
 *
 * spinlock만 잡으므로 원자 문맥에서도 부를 수 있다. IRQ 핸들러에서는 부르지 않는다
 * (그래서 spin_lock_irqsave가 필요 없다).
 */
int vnpu_ring_submit(struct vnpu_queue *q, const struct npu_sqe *sqe)
{
	u16 next;

	spin_lock(&q->sq_lock);

	next = q->sq_tail + 1;
	if (next == q->q_depth)
		next = 0;
	if (next == READ_ONCE(q->sq_head)) {
		spin_unlock(&q->sq_lock);
		return -EBUSY;
	}

	memcpy(&q->sqes[q->sq_tail], sqe, sizeof(*sqe));
	q->sq_tail = next;
	writel(q->sq_tail, q->db + NPU_DB_SQ_TAIL);	/* SQE 쓰기가 doorbell보다 먼저 보인다 */

	spin_unlock(&q->sq_lock);
	return 0;
}

static inline bool vnpu_cqe_pending(struct vnpu_queue *q)
{
	u16 status = le16_to_cpu(READ_ONCE(q->cqes[q->cq_head].status));

	return (status & NPU_CQE_PHASE) == q->cq_phase;
}

static inline void vnpu_cq_advance(struct vnpu_queue *q)
{
	if (++q->cq_head == q->q_depth) {
		q->cq_head = 0;
		q->cq_phase ^= 1;
	}
}

/*
 * phase가 맞는 CQE를 모두 처리하고, 하나라도 있었으면 CQ head doorbell을 한 번 쓴다.
 * 인터럽트 한 번에 CQE가 여러 개일 수 있다(DESIGN.md 5.3).
 *
 * q->complete()에 넘기는 포인터는 ring 칸이다. doorbell을 쓰면 장치가 그 칸을 다시
 * 쓸 수 있으므로, 콜백은 필요한 값을 돌아가기 전에 복사해 둬야 한다.
 */
bool vnpu_ring_process_cq(struct vnpu_queue *q)
{
	bool found = false;

	while (vnpu_cqe_pending(q)) {
		const struct npu_cqe *cqe = &q->cqes[q->cq_head];

		found = true;
		/* phase를 읽은 뒤에 CQE의 나머지를 읽는다 (nvme_poll_cq의 주석 참고) */
		dma_rmb();

		WRITE_ONCE(q->sq_head, le16_to_cpu(cqe->sq_head));
		q->complete(q, cqe);
		vnpu_cq_advance(q);
	}

	if (found)
		writel(q->cq_head, q->db + NPU_DB_CQ_HEAD);

	return found;
}

/*
 * 큐 n의 MSI-X 벡터 n 핸들러. data는 struct vnpu_queue *.
 * vnpu_ring_request_irq()가 등록한다.
 */
irqreturn_t vnpu_ring_irq(int irq, void *data)
{
	struct vnpu_queue *q = data;

	return vnpu_ring_process_cq(q) ? IRQ_HANDLED : IRQ_NONE;
}

/*
 * 큐의 MSI-X 벡터(번호 = qid)에 vnpu_ring_irq를 등록한다. admin 큐와 job 큐가 함께 쓴다.
 *
 * vnpu_ring_alloc() 뒤에 부른다(q->vdev, q->qid가 채워져 있어야 한다). qid는
 * vnpu_irq_init()이 받은 벡터 수 안(qid <= max_qid)이어야 한다.
 *
 * devm이라 해제는 driver detach 때 자동이다. devres는 역순으로 풀리므로, 이 IRQ는
 * 나중에 등록되는 EN=0 action보다 늦게 해제된다: RDY=0이 되어 장치가 더는 CQE를 쓰지
 * 않은 뒤에 핸들러가 사라진다.
 */
int vnpu_ring_request_irq(struct vnpu_queue *q)
{
	struct device *dev = q->vdev->drm.dev;
	const char *name;

	name = devm_kasprintf(dev, GFP_KERNEL, "%s-q%u", DRIVER_NAME, q->qid);
	if (!name)
		return -ENOMEM;

	return devm_request_irq(dev, pci_irq_vector(to_pci_dev(dev), q->qid),
				vnpu_ring_irq, 0, name, q);
}

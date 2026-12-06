// SPDX-License-Identifier: GPL-2.0-only
#include <linux/mutex.h>
#include <linux/completion.h>
#include <linux/pci.h>
#include <linux/io-64-nonatomic-lo-hi.h>
#include <drm/drm_managed.h>
#include <drm/drm_print.h>

#include "vnpu_drv.h"
#include "vnpu_ring.h"

#define VNPU_ADMIN_DEPTH	16	/* admin은 한 번에 하나라 작아도 된다 */
#define VNPU_ADMIN_TIMEOUT_MS	2000	/* FW_LOAD(최대 1MiB CRC)까지 넉넉하게 */

int vnpu_irq_init(struct vnpu_dev *vdev)
{
    struct pci_dev *pdev = to_pci_dev(vdev->drm.dev);
    unsigned int nq = (vdev->cap >> NPU_CAP_NQ_SHIFT) & NPU_CAP_NQ_MASK;
    int ret;

    ret = pci_alloc_irq_vectors(pdev, 2, 1 + nq, PCI_IRQ_MSIX);
    if (ret < 0) {
        drm_err(&vdev->drm, "Failed to allocate a MSI IRQ: %d\n", ret);
        return ret;
    }

    vdev->max_qid = ret - 1;
    return 0;
}

static void vnpu_admin_complete(struct vnpu_queue *q, const struct npu_cqe *cqe)
{
    struct vnpu_admin *admin = &q->vdev->vadmin;
    u16 cid = le16_to_cpu(cqe->cid);

    if (cid != READ_ONCE(admin->cid)) {
        drm_warn(&q->vdev->drm, "admin: stale cid %u (waiting %u)\n",
                 cid, READ_ONCE(admin->cid));
        return;
    }

    admin->cqe = *cqe;
    complete(&admin->done);
}

int vnpu_admin_alloc(struct vnpu_dev *vdev)
{
    struct vnpu_admin *admin = &vdev->vadmin;
    struct vnpu_queue *q = &vdev->queues[0];
    int ret;
    
    ret = drmm_mutex_init(&vdev->drm, &admin->lock);
    if (ret)
        return ret;
    init_completion(&admin->done);

    ret = vnpu_ring_alloc(vdev, q, 0, VNPU_ADMIN_DEPTH);
    if (ret)
        return ret;
    q->complete = vnpu_admin_complete;

    return vnpu_ring_request_irq(q);
}

/* job 큐 깊이. credit_limit(4단계 drm_sched)은 이보다 1 작다. CAP.MQES보다 크면 줄인다 */
#define VNPU_JOB_QUEUE_DEPTH	64

/*
 * 3단계의 임시 완료 콜백. 아직 job을 보내지 않으므로 job 큐에 CQE가 오면 안 된다.
 * 4단계에서 vnpu_job_complete(fence signal)로 바꾼다. IRQ 문맥이다.
 */
static void vnpu_job_queue_complete(struct vnpu_queue *q,
				    const struct npu_cqe *cqe)
{
	drm_err_ratelimited(&q->vdev->drm, "q%u: unexpected CQE cid %u\n",
			    q->qid, le16_to_cpu(cqe->cid));
}

/*
 * job 큐(qid 1 ~ max_qid)의 ring 메모리와 IRQ를 준비한다. 장치에는 아직 알리지 않는다.
 *
 * probe에서 한 번, EN=0 devres action을 등록하기 **전에** 부른다. ring(dmam)과
 * IRQ(devm)가 그 action보다 먼저 등록되어야, 해제할 때 EN=0(RDY=0) 뒤에 풀린다
 * (DESIGN.md 4.4 원칙 2). admin 큐, 펌웨어 버퍼와 같은 규칙이다.
 */
int vnpu_queues_alloc(struct vnpu_dev *vdev)
{
	u32 mqes = (vdev->cap >> NPU_CAP_MQES_SHIFT) & NPU_CAP_MQES_MASK;
	u16 depth = min_t(u32, VNPU_JOB_QUEUE_DEPTH, mqes);
	unsigned int qid;
	int ret;

	for (qid = 1; qid <= vdev->max_qid; qid++) {
		struct vnpu_queue *q = &vdev->queues[qid];

		ret = vnpu_ring_alloc(vdev, q, qid, depth);	/* depth < 2면 -EINVAL */
		if (ret)
			return ret;
		q->complete = vnpu_job_queue_complete;

		ret = vnpu_ring_request_irq(q);
		if (ret)
			return ret;
	}

	return 0;
}

/*
 * job 큐를 장치에 만든다: 큐마다 CREATE_CQ(IEN=1) → CREATE_SQ (DESIGN.md 6절).
 *
 * 펌웨어가 READY여야 한다(vnpu_fw_boot 뒤). 리셋 뒤에는 장치 쪽 큐가 모두 사라지므로
 * 복구 경로도 vnpu_fw_boot() 다음에 이 함수만 다시 부른다. 그래서 장치에 알리기 직전마다
 * vnpu_ring_init()으로 인덱스와 phase를 되돌린다.
 *
 * 장치에 삭제 명령이 없으므로 중간에 실패해도 되돌리지 않는다. probe가 실패하면
 * EN=0 action이 장치를 리셋해 이미 만든 큐까지 모두 지운다.
 */
int vnpu_queues_create(struct vnpu_dev *vdev)
{
	unsigned int qid;
	int ret;

	for (qid = 1; qid <= vdev->max_qid; qid++) {
		struct vnpu_queue *q = &vdev->queues[qid];

		vnpu_ring_init(q);

		ret = vnpu_admin_create_cq(vdev, q);	/* 같은 qid의 CQ가 먼저 있어야 한다 */
		if (ret) {
			drm_err(&vdev->drm, "CREATE_CQ %u failed: %d\n", qid, ret);
			return ret;
		}

		ret = vnpu_admin_create_sq(vdev, q);
		if (ret) {
			drm_err(&vdev->drm, "CREATE_SQ %u failed: %d\n", qid, ret);
			return ret;
		}
	}

	return 0;
}

void vnpu_admin_setup(struct vnpu_dev *vdev)
{
    struct vnpu_queue *q = &vdev->queues[0];

    vnpu_ring_init(q);
    vnpu_wr32(vdev, NPU_REG_AQA,
                (q->q_depth << NPU_AQA_ASQS_SHIFT) |
                (q->q_depth << NPU_AQA_ACQS_SHIFT));
    lo_hi_writeq(q->sq_dma_addr, vdev->regs + NPU_REG_ASQ_LO);
    lo_hi_writeq(q->cq_dma_addr, vdev->regs + NPU_REG_ACQ_LO);
}

/* CQE status에서 상태 코드(NPU_SC_*)만 꺼낸다. bit 0은 phase다 (DESIGN.md 5.2) */
static inline u16 vnpu_cqe_sc(const struct npu_cqe *cqe)
{
	return le16_to_cpu(cqe->status) >> NPU_CQE_SC_SHIFT;
}


static int vnpu_status_to_errno(u16 sc)
{
	switch (sc) {
	case NPU_SC_SUCCESS:
		return 0;
	case NPU_SC_INVALID_OPCODE:	/* 장치가 모르는 명령 */
		return -EOPNOTSUPP;
	case NPU_SC_INVALID_FIELD:	/* 범위 밖 값, 정렬 오류, 0이 아닌 예약 필드 */
	case NPU_SC_INVALID_QID:
	case NPU_SC_JOB_INVALID_HDR:
	case NPU_SC_JOB_INVALID_CMD:
	case NPU_SC_JOB_OUT_OF_RANGE:
		return -EINVAL;
	case NPU_SC_INVALID_STATE:	/* FW가 READY 아님, 큐가 이미 있음 등: 순서가 틀렸다 */
		return -EBUSY;
	case NPU_SC_FW_INVALID:		/* 펌웨어 헤더/CRC 오류: 이미지 형식이 틀렸다 */
		return -ENOEXEC;
	case NPU_SC_DMA_ERROR:		/* 장치가 게스트 메모리에 접근하지 못했다 */
	default:			/* 계약에 없는 값 */
		return -EIO;
	}
}


int vnpu_admin_cmd(struct vnpu_dev *vdev, struct npu_sqe *sqe,
		   struct npu_cqe *cqe_out)
{
	struct vnpu_admin *admin = &vdev->vadmin;
	struct vnpu_queue *q = &vdev->queues[0];
	unsigned long left;
	u16 cid;
	int ret;

	might_sleep();
	mutex_lock(&admin->lock);

	cid = admin->cid + 1;
	WRITE_ONCE(admin->cid, cid);		/* IRQ 핸들러가 READ_ONCE로 읽는다 */
	reinit_completion(&admin->done);
	sqe->cid = cpu_to_le16(cid);

	ret = vnpu_ring_submit(q, sqe);
	if (ret) {
		/* 하나씩 보내므로 가득 찰 수 없다. timeout 뒤 리셋 없이 계속 보낸 경우뿐이다 */
		drm_err(&vdev->drm, "admin: SQ full (opcode 0x%02x)\n", sqe->opcode);
		goto out;
	}

	left = wait_for_completion_timeout(&admin->done,
					   msecs_to_jiffies(VNPU_ADMIN_TIMEOUT_MS));
	if (!left) {
		drm_err(&vdev->drm, "admin: opcode 0x%02x cid %u timed out\n",
			sqe->opcode, cid);
		ret = -ETIMEDOUT;
		goto out;
	}

	if (WARN_ON_ONCE(le16_to_cpu(admin->cqe.cid) != cid)) {
		ret = -EIO;
		goto out;
	}

	if (cqe_out)
		*cqe_out = admin->cqe;

	ret = vnpu_status_to_errno(vnpu_cqe_sc(&admin->cqe));
	if (ret)
		drm_err(&vdev->drm, "admin: opcode 0x%02x failed, status 0x%x (%d)\n",
			sqe->opcode, vnpu_cqe_sc(&admin->cqe), ret);
out:
	mutex_unlock(&admin->lock);
	return ret;
}

int vnpu_admin_get_param(struct vnpu_dev *vdev, u32 param, u64 *val)
{
	struct npu_sqe sqe = {		/* 나머지 필드는 0: 장치는 0이 아닌 예약 칸을 거부한다 */
		.opcode = NPU_ADMIN_OP_GET_PARAM,
		.cdw[0] = cpu_to_le32(param),
	};
	struct npu_cqe cqe;
	int ret;

	ret = vnpu_admin_cmd(vdev, &sqe, &cqe);
	if (ret)
		return ret;

	*val = (u64)le32_to_cpu(cqe.dw1) << 32 | le32_to_cpu(cqe.result);
	return 0;
}

int vnpu_admin_fw_load(struct vnpu_dev *vdev, dma_addr_t addr, u32 size,
		       u32 *version)
{
	struct npu_sqe sqe = {
		.opcode = NPU_ADMIN_OP_FW_LOAD,
		.cdw[0] = cpu_to_le32(lower_32_bits(addr)),
		.cdw[1] = cpu_to_le32(upper_32_bits(addr)),
		.cdw[2] = cpu_to_le32(size),
	};
	struct npu_cqe cqe;
	int ret;

	ret = vnpu_admin_cmd(vdev, &sqe, &cqe);
	if (ret)
		return ret;

	*version = le32_to_cpu(cqe.result);
	return 0;
}

/* CREATE_CQ: cdw0 = qid, cdw1 = 엔트리 수, cdw2/3 = CQ 주소, cdw4 = NPU_CQ_F_* */
int vnpu_admin_create_cq(struct vnpu_dev *vdev, struct vnpu_queue *q)
{
	struct npu_sqe sqe = {
		.opcode = NPU_ADMIN_OP_CREATE_CQ,
		.cdw[0] = cpu_to_le32(q->qid),
		.cdw[1] = cpu_to_le32(q->q_depth),
		.cdw[2] = cpu_to_le32(lower_32_bits(q->cq_dma_addr)),
		.cdw[3] = cpu_to_le32(upper_32_bits(q->cq_dma_addr)),
		.cdw[4] = cpu_to_le32(NPU_CQ_F_IEN),	/* CQE마다 MSI-X 벡터 qid */
	};
	struct npu_cqe cqe;

	return vnpu_admin_cmd(vdev, &sqe, &cqe);
}

/* CREATE_SQ: cdw0 = qid, cdw1 = 엔트리 수, cdw2/3 = SQ 주소. 완료는 같은 번호의 CQ로 간다 */
int vnpu_admin_create_sq(struct vnpu_dev *vdev, struct vnpu_queue *q)
{
	struct npu_sqe sqe = {
		.opcode = NPU_ADMIN_OP_CREATE_SQ,
		.cdw[0] = cpu_to_le32(q->qid),
		.cdw[1] = cpu_to_le32(q->q_depth),
		.cdw[2] = cpu_to_le32(lower_32_bits(q->sq_dma_addr)),
		.cdw[3] = cpu_to_le32(upper_32_bits(q->sq_dma_addr)),
	};
	struct npu_cqe cqe;

	return vnpu_admin_cmd(vdev, &sqe, &cqe);
}

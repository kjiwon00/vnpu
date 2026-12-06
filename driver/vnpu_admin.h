/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * vnpu admin 큐와 admin 명령 (vnpu_admin.c, DESIGN.md 6절).
 */
#ifndef VNPU_ADMIN_H
#define VNPU_ADMIN_H

#include <linux/completion.h>
#include <linux/mutex.h>
#include <linux/types.h>

#include "npu_hw.h"

struct vnpu_dev;

/* admin 명령 대기 상태. vnpu_dev에 값으로 들어간다 */
struct vnpu_admin {
	struct mutex lock;		/* admin 명령은 한 번에 하나 */
	struct completion done;
	u16 cid;			/* 지금 기다리는 명령의 cid. 명령마다 1씩 올린다 */
	struct npu_cqe cqe;		/* complete 콜백이 복사해 둔 CQE */
};

/* 모두 프로세스 문맥에서만 */
int vnpu_irq_init(struct vnpu_dev *vdev);		/* MSI-X 벡터 할당, max_qid 결정 */
int vnpu_admin_alloc(struct vnpu_dev *vdev);		/* probe에서 한 번 */
void vnpu_admin_setup(struct vnpu_dev *vdev);		/* EN=0 상태에서, EN=1 직전마다 */
int vnpu_admin_cmd(struct vnpu_dev *vdev, struct npu_sqe *sqe,
		   struct npu_cqe *cqe_out);
int vnpu_admin_get_param(struct vnpu_dev *vdev, u32 param, u64 *val);
int vnpu_admin_fw_load(struct vnpu_dev *vdev, dma_addr_t addr, u32 size,
		       u32 *version);

struct vnpu_queue;
int vnpu_admin_create_cq(struct vnpu_dev *vdev, struct vnpu_queue *q);
int vnpu_admin_create_sq(struct vnpu_dev *vdev, struct vnpu_queue *q);

/* job 큐 (qid 1 ~ max_qid) */
int vnpu_queues_alloc(struct vnpu_dev *vdev);	/* probe에서 한 번, EN=0 action 등록 전 */
int vnpu_queues_create(struct vnpu_dev *vdev);	/* vnpu_fw_boot 뒤, probe와 복구마다 */

#endif /* VNPU_ADMIN_H */

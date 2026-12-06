// SPDX-License-Identifier: GPL-2.0-only
/*
 * vnpu: job 제출 (DESIGN.md 8절, 11절). 4단계, syncobj는 5단계.
 *
 * 흐름:
 *   SUBMIT ioctl       사용자 명령 검증·번역 → job 버퍼 → drm_sched_job_init
 *                      → in syncobj의 fence를 의존성으로 → arm
 *                      → BO resv에 finished fence → drm_sched_entity_push_job
 *                      → out syncobj에 finished fence
 *   run_job            (스케줄러 워크큐) hw fence 초기화, cid, inflight[cid], SUBMIT_JOB SQE
 *   vnpu_job_complete  (IRQ) cid → job, 실패면 fence error, signal
 *   free_job           drm_sched_job_cleanup, job 참조 해제
 *
 * hw fence(done_fence)를 signal하는 곳은 셋이다: 완료 IRQ, timeout, 종료 때의 취소.
 * 셋 다 fence_lock 안에서 inflight[cid]에서 job을 꺼낸 쪽만 signal하므로 두 번 signal되지 않는다.
 *
 * job 참조(kref): SUBMIT이 하나, 스케줄러가 하나(push 직전에 얻고 free_job에서 놓는다).
 * push 뒤에는 job이 언제든 끝나 free될 수 있어서, SUBMIT이 fence를 마저 달 동안 붙잡아 둔다.
 */

#include <linux/dma-fence.h>
#include <linux/dma-mapping.h>
#include <linux/dma-resv.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_managed.h>
#include <drm/drm_print.h>
#include <drm/drm_syncobj.h>
#include <drm/gpu_scheduler.h>

#include <drm/vnpu_accel.h>

#include "vnpu_drv.h"
#include "vnpu_gem.h"
#include "vnpu_job.h"
#include "vnpu_ring.h"

/* 사용자 명령 한 칸. opcode를 보고 둘 중 하나로 읽는다 */
union vnpu_user_cmd {
	struct drm_npu_cmd cmd;
	struct drm_npu_cmd_dma dma;
};
static_assert(sizeof(union vnpu_user_cmd) == 32);
static_assert(sizeof(struct drm_npu_cmd) == sizeof(struct npu_job_cmd));

/* job 버퍼가 NPU_JOB_MAX_SIZE를 넘지 않는 최대 명령 수 (sg가 하나도 없을 때) */
#define VNPU_JOB_MAX_CMDS \
	((NPU_JOB_MAX_SIZE - sizeof(struct npu_job_hdr)) / sizeof(struct npu_job_cmd))

static struct vnpu_job_queue *vnpu_job_queue_of(struct vnpu_queue *q)
{
	struct vnpu_dev *vdev = q->vdev;

	if (!vdev->job_queues || q->qid < 1 || q->qid > vdev->job_queue_count)
		return NULL;
	return &vdev->job_queues[q->qid - 1];
}

/* ---- hw fence ---- */

static const char *vnpu_fence_get_driver_name(struct dma_fence *fence)
{
	return DRIVER_NAME;
}

static const char *vnpu_fence_get_timeline_name(struct dma_fence *fence)
{
	return "vnpu-job";
}

static const struct dma_fence_ops vnpu_fence_ops = {
	.get_driver_name	= vnpu_fence_get_driver_name,
	.get_timeline_name	= vnpu_fence_get_timeline_name,
};

/*
 * inflight[cid]에 이 job이 아직 있으면 꺼내고 error를 달아 signal한다. 이미 완료 IRQ가
 * 처리했으면 아무것도 하지 않고 false. timeout과 취소가 쓴다 (프로세스 문맥).
 */
static bool vnpu_job_abandon(struct vnpu_job_queue *jq, struct vnpu_job *job,
			     int error)
{
	unsigned long flags;
	bool found = false;

	spin_lock_irqsave(&jq->fence_lock, flags);
	if (jq->inflight[job->cid] == job) {
		jq->inflight[job->cid] = NULL;
		dma_fence_set_error(job->done_fence, error);
		dma_fence_signal_locked(job->done_fence);
		found = true;
	}
	spin_unlock_irqrestore(&jq->fence_lock, flags);

	return found;
}

/* ---- job 수명 ---- */

/*
 * job은 drm_device 참조를 하나 갖는다(SUBMIT에서 얻는다). 장치가 떼어진 뒤 마지막 fd가 닫히면
 * drm_sched_entity_destroy()가 남은 job을 work로 늦게 free하는데, 그때까지 스케줄러(job_queues,
 * drmm 메모리)가 살아 있어야 하기 때문이다. 그래서 drm_dev_put은 맨 마지막에 한다.
 */
static void vnpu_job_release(struct kref *ref)
{
	struct vnpu_job *job = container_of(ref, struct vnpu_job, refcount);
	struct drm_device *drm = &job->vdev->drm;
	u32 i;

	for (i = 0; i < job->bo_count; i++)
		drm_gem_object_put(job->bos[i]);
	kvfree(job->bos);
	kvfree(job->bo_write);

	if (job->buf)
		dma_free_coherent(job->vdev->drm.dev, job->buf_size, job->buf,
				  job->buf_dma);

	/* run_job까지 가지 못한 job은 done_fence가 초기화되지 않은 빈 메모리다 */
	if (dma_fence_was_initialized(job->done_fence))
		dma_fence_put(job->done_fence);
	else
		kfree(job->done_fence);
	dma_fence_put(job->finished_fence);

	kfree(job);
	drm_dev_put(drm);
}

static void vnpu_job_put(struct vnpu_job *job)
{
	kref_put(&job->refcount, vnpu_job_release);
}

/* ---- drm_sched backend ops ---- */

/* inflight[]에서 next_cid부터 빈 칸을 찾아 job을 넣는다. fence_lock 안에서 부른다 */
static int vnpu_job_get_cid(struct vnpu_job_queue *jq, struct vnpu_job *job)
{
	u16 depth = jq->q->q_depth;
	u16 i, cid;

	lockdep_assert_held(&jq->fence_lock);

	for (i = 0; i < depth; i++) {
		cid = (jq->next_cid + i) % depth;
		if (!jq->inflight[cid]) {
			jq->inflight[cid] = job;
			job->cid = cid;
			jq->next_cid = (cid + 1) % depth;
			return 0;
		}
	}
	return -EBUSY;
}

/*
 * 스케줄러 워크큐에서 부른다. 이 job의 의존 fence가 모두 끝났다.
 * fence signal 경로라 메모리를 할당하면 안 된다(done_fence는 SUBMIT에서 미리 할당).
 */
static struct dma_fence *vnpu_job_run(struct drm_sched_job *sched_job)
{
	struct vnpu_job *job = to_vnpu_job(sched_job);
	struct vnpu_job_queue *jq = to_vnpu_job_queue(sched_job->sched);
	struct npu_sqe sqe = {};
	unsigned long flags;
	int ret;

	/* 앞선 job이 실패했거나 entity가 죽었다 */
	if (unlikely(sched_job->s_fence->finished.error))
		return NULL;

	dma_fence_init(job->done_fence, &vnpu_fence_ops, &jq->fence_lock,
		       jq->fence_context, ++jq->fence_seqno);

	/* doorbell보다 먼저: 장치가 아주 빨리 끝내도 IRQ가 job을 찾을 수 있어야 한다 */
	spin_lock_irqsave(&jq->fence_lock, flags);
	ret = vnpu_job_get_cid(jq, job);
	spin_unlock_irqrestore(&jq->fence_lock, flags);
	if (WARN_ON(ret)) {
		/* credit_limit < q_depth라 일어나면 안 된다 */
		dma_fence_set_error(job->done_fence, ret);
		dma_fence_signal(job->done_fence);
		return dma_fence_get(job->done_fence);
	}

	sqe.opcode = NPU_JOB_OP_SUBMIT;
	sqe.cid = cpu_to_le16(job->cid);
	sqe.cdw[0] = cpu_to_le32(lower_32_bits(job->buf_dma));
	sqe.cdw[1] = cpu_to_le32(upper_32_bits(job->buf_dma));
	sqe.cdw[2] = cpu_to_le32(job->buf_size);

	ret = vnpu_ring_submit(jq->q, &sqe);
	if (ret) {
		/* credit_limit 때문에 일어나면 안 된다. 일어나면 job만 실패시킨다 */
		drm_err_ratelimited(&job->vdev->drm, "%s: SQ full\n", jq->name);
		vnpu_job_abandon(jq, job, ret);
	}

	return dma_fence_get(job->done_fence);
}

/*
 * job이 VNPU_JOB_TIMEOUT_MS 안에 끝나지 않았다. 장치는 job 하나만 멈출 수 없고, 지금의 장치에서
 * 이런 일은 CQE를 잃었을 때(inject-cqe-drop)뿐이다. 그 경우 장치는 이미 다음 SQE로 넘어갔으므로
 * 이 job만 -ETIMEDOUT으로 끝내고 큐는 계속 쓴다. 장치 리셋 복구는 이후 단계에서 한다.
 *
 * 스케줄러는 이 함수를 부르기 전에 job을 pending 목록에서 뺀다. drm_sched_stop()이 job을 다시
 * 넣고(이미 끝났으므로 free_guilty로 표시해 이 함수 뒤에 free된다), drm_sched_start()가
 * 나머지 job의 완료 콜백을 다시 건다.
 */
static enum drm_gpu_sched_stat vnpu_job_timedout(struct drm_sched_job *sched_job)
{
	struct vnpu_job *job = to_vnpu_job(sched_job);
	struct vnpu_job_queue *jq = to_vnpu_job_queue(sched_job->sched);

	/* 방금 완료 IRQ가 처리했다: 멈춘 것이 아니다 */
	if (!vnpu_job_abandon(jq, job, -ETIMEDOUT))
		return DRM_GPU_SCHED_STAT_NO_HANG;

	drm_err(&job->vdev->drm, "%s: job seqno %llu (cid %u) timed out\n",
		jq->name, job->done_fence->seqno, job->cid);

	drm_sched_stop(&jq->sched, sched_job);
	drm_sched_start(&jq->sched, 0);

	return DRM_GPU_SCHED_STAT_RESET;
}

/* finished fence가 signal된 뒤 스케줄러가 부른다 */
static void vnpu_job_free(struct drm_sched_job *sched_job)
{
	struct vnpu_job *job = to_vnpu_job(sched_job);

	drm_sched_job_cleanup(sched_job);
	vnpu_job_put(job);
}

/*
 * drm_sched_fini()가 아직 끝나지 않은 job마다 부른다 (free_job 직전). remove에서는 EN=0 뒤라
 * 장치가 이 job을 버렸으므로 CQE가 오지 않는다. 여기서 끝내지 않으면 fence가 영원히 남는다.
 */
static void vnpu_job_cancel(struct drm_sched_job *sched_job)
{
	vnpu_job_abandon(to_vnpu_job_queue(sched_job->sched),
			 to_vnpu_job(sched_job), -ECANCELED);
}

static const struct drm_sched_backend_ops vnpu_sched_ops = {
	.run_job	= vnpu_job_run,
	.timedout_job	= vnpu_job_timedout,
	.free_job	= vnpu_job_free,
	.cancel_job	= vnpu_job_cancel,
};

/* ---- 장치 단위 (probe / remove) ---- */

/*
 * probe에서 vnpu_queues_create() 뒤에 부른다. 정리는 vnpu_job_fini를 devres action으로.
 *
 * job_queues와 inflight는 drmm(drm_device 수명)이다. remove 뒤에도 열린 fd가 남아 있으면
 * postclose의 drm_sched_entity_destroy()가 스케줄러 구조체를 만지기 때문이다.
 */
int vnpu_job_init(struct vnpu_dev *vdev)
{
	struct drm_device *drm = &vdev->drm;
	unsigned int i;
	int ret;

	vdev->job_queue_count = min_t(unsigned int, VNPU_JOB_QUEUES, vdev->max_qid);
	if (!vdev->job_queue_count)
		return -ENODEV;

	vdev->job_queues = drmm_kcalloc(drm, vdev->job_queue_count,
					sizeof(*vdev->job_queues), GFP_KERNEL);
	if (!vdev->job_queues)
		return -ENOMEM;

	for (i = 0; i < vdev->job_queue_count; i++) {
		struct vnpu_job_queue *jq = &vdev->job_queues[i];
		struct drm_sched_init_args args = {
			.ops		= &vnpu_sched_ops,
			.timeout	= msecs_to_jiffies(VNPU_JOB_TIMEOUT_MS),
			.dev		= drm->dev,
		};

		jq->q = &vdev->queues[i + 1];
		snprintf(jq->name, sizeof(jq->name), "%s-q%u", DRIVER_NAME, jq->q->qid);
		jq->inflight = drmm_kcalloc(drm, jq->q->q_depth,
					    sizeof(*jq->inflight), GFP_KERNEL);
		if (!jq->inflight) {
			ret = -ENOMEM;
			goto err_fini;
		}
		jq->fence_context = dma_fence_context_alloc(1);
		spin_lock_init(&jq->fence_lock);

		args.credit_limit = jq->q->q_depth - 1;
		args.name = jq->name;
		ret = drm_sched_init(&jq->sched, &args);
		if (ret) {
			drm_err(drm, "%s: drm_sched_init failed: %d\n", jq->name, ret);
			goto err_fini;
		}
	}

	return 0;

err_fini:
	while (i--)
		drm_sched_fini(&vdev->job_queues[i].sched);
	vdev->job_queue_count = 0;
	return ret;
}

/*
 * remove에서는 EN=0 뒤에 불린다. drm_sched_fini()가 실행을 멈추고, 남은 job마다
 * vnpu_job_cancel(→ -ECANCELED)과 vnpu_job_free를 부른다.
 */
void vnpu_job_fini(struct vnpu_dev *vdev)
{
	unsigned int i;

	for (i = 0; i < vdev->job_queue_count; i++)
		drm_sched_fini(&vdev->job_queues[i].sched);
}

/* ---- fd 단위 (drm_driver.open / postclose) ---- */

/* 4단계는 큐 하나: 이 fd의 job은 모두 job_queues[0]으로 간다 */
int vnpu_job_open(struct vnpu_file_priv *vpriv)
{
	struct drm_gpu_scheduler *sched = &vpriv->vdev->job_queues[0].sched;

	return drm_sched_entity_init(&vpriv->entity, DRM_SCHED_PRIORITY_NORMAL,
				     &sched, 1, NULL);
}

/* 이 fd가 넣은 job이 다 나갈 때까지(최대 1초) 기다린 뒤, 남은 것은 버린다 */
void vnpu_job_close(struct vnpu_file_priv *vpriv)
{
	drm_sched_entity_destroy(&vpriv->entity);
}

/* ---- 완료 (IRQ 문맥) ---- */

/* job 큐의 vnpu_queue.complete. 할당, sleep 금지 */
void vnpu_job_complete(struct vnpu_queue *q, const struct npu_cqe *cqe)
{
	struct vnpu_job_queue *jq = vnpu_job_queue_of(q);
	u16 cid = le16_to_cpu(cqe->cid);
	u16 sc = le16_to_cpu(cqe->status) >> NPU_CQE_SC_SHIFT;
	struct vnpu_job *job = NULL;

	if (jq && cid < q->q_depth) {
		spin_lock(&jq->fence_lock);
		job = jq->inflight[cid];
		if (job) {
			jq->inflight[cid] = NULL;
			if (sc != NPU_SC_SUCCESS)
				dma_fence_set_error(job->done_fence, -EIO);
			dma_fence_signal_locked(job->done_fence);
		}
		spin_unlock(&jq->fence_lock);
	}

	/* signal한 뒤에는 job이 free될 수 있으므로 job을 다시 보지 않는다 */
	if (!job)
		drm_err_ratelimited(&q->vdev->drm, "q%u: unexpected CQE cid %u\n",
				    q->qid, cid);
	else if (sc != NPU_SC_SUCCESS)
		drm_dbg(&q->vdev->drm, "q%u: job cid %u failed: status 0x%x, cmd %u\n",
			q->qid, cid, sc, le32_to_cpu(cqe->result));
}

/* ---- SUBMIT ---- */

/*
 * BO의 [offset, offset + len) 구간을 DMA 주소 조각으로 바꾼다. out이 NULL이면 개수만 센다.
 * shmem BO의 페이지는 물리적으로 흩어져 있어서 조각 목록(npu_sg)이 필요하다.
 */
static u32 vnpu_sg_range(struct sg_table *sgt, u64 offset, u32 len,
			 struct npu_sg *out)
{
	struct scatterlist *sg;
	unsigned int i;
	u32 n = 0;

	for_each_sgtable_dma_sg(sgt, sg, i) {
		u64 seg = sg_dma_len(sg);
		u32 chunk;

		if (offset >= seg) {
			offset -= seg;
			continue;
		}

		chunk = min_t(u64, seg - offset, len);
		if (out) {
			out[n].addr = cpu_to_le64(sg_dma_address(sg) + offset);
			out[n].len = cpu_to_le32(chunk);
			out[n].rsvd = 0;
		}
		n++;

		len -= chunk;
		offset = 0;
		if (!len)
			break;
	}

	return n;
}

/* handle의 BO를 job->bos에 넣고(이미 있으면 그것을 쓴다) 돌려준다. 참조는 job이 갖는다 */
static struct drm_gem_object *vnpu_job_add_bo(struct vnpu_job *job,
					      struct drm_file *file,
					      u32 handle, bool write)
{
	struct drm_gem_object *obj;
	u32 i;

	obj = drm_gem_object_lookup(file, handle);
	if (!obj)
		return ERR_PTR(-ENOENT);

	for (i = 0; i < job->bo_count; i++) {
		if (job->bos[i] == obj) {
			drm_gem_object_put(obj);
			job->bo_write[i] |= write;
			return obj;
		}
	}

	job->bos[job->bo_count] = obj;
	job->bo_write[job->bo_count] = write;
	job->bo_count++;
	return obj;
}

/*
 * DMA 명령 하나를 검증한다: 예약 필드, BO 종류, 범위. 통과하면 그 구간의 sg 조각 수를
 * *nsg에, BO를 *objp에 돌려준다. sg_table은 여기서 만들고(페이지 고정 + DMA 매핑) BO가
 * 해제될 때 풀린다.
 */
static int vnpu_job_check_dma(struct vnpu_job *job, struct drm_file *file,
			      const struct drm_npu_cmd_dma *dma,
			      struct drm_gem_object **objp, u32 *nsg)
{
	bool write = dma->opcode == DRM_NPU_CMD_DMA_D2H;	/* 장치 → BO */
	struct drm_gem_object *obj;
	struct sg_table *sgt;

	if (dma->flags || dma->rsvd[0] || dma->rsvd[1] || !dma->len)
		return -EINVAL;

	obj = vnpu_job_add_bo(job, file, dma->handle, write);
	if (IS_ERR(obj))
		return PTR_ERR(obj);

	if (to_vnpu_bo(obj)->type != DRM_NPU_BO_HOST)
		return -EINVAL;
	if (dma->bo_offset > obj->size || dma->len > obj->size - dma->bo_offset)
		return -EINVAL;

	sgt = drm_gem_shmem_get_pages_sgt(to_drm_gem_shmem_obj(obj));
	if (IS_ERR(sgt))
		return PTR_ERR(sgt);

	*objp = obj;
	*nsg = vnpu_sg_range(sgt, dma->bo_offset, dma->len, NULL);
	return 0;
}

/*
 * 사용자 명령을 검증하고 장치용 job 버퍼(npu_job_hdr + cmds[] + sg[])를 만든다 (DESIGN.md 8.1).
 *
 * 두 번 훑는다. 처음에는 검증하고 sg 조각 수를 세어 버퍼 크기를 정하고, 다음에는 버퍼를 채운다.
 * 드라이버는 DMA 명령만 번역하고 검사한다. GEMM 등의 인자(장치 메모리 오프셋, 크기)는 장치가
 * 실행 전에 전부 검증하므로 그대로 넘긴다. 틀리면 job이 실패하고 BO_WAIT이 -EIO를 돌려준다.
 */
static int vnpu_job_build(struct vnpu_job *job, struct drm_file *file,
			  const union vnpu_user_cmd *ucmds, u32 num_cmds)
{
	struct drm_gem_object **cmd_bo;
	struct npu_job_hdr *hdr;
	struct npu_job_cmd *cmds;
	struct npu_sg *sg;
	u32 i, num_sg = 0, sg_idx = 0;
	size_t size;
	int ret;

	job->bos = kvcalloc(num_cmds, sizeof(*job->bos), GFP_KERNEL);
	job->bo_write = kvcalloc(num_cmds, sizeof(*job->bo_write), GFP_KERNEL);
	cmd_bo = kvcalloc(num_cmds, sizeof(*cmd_bo), GFP_KERNEL);	/* 빌린 포인터 */
	if (!job->bos || !job->bo_write || !cmd_bo) {
		ret = -ENOMEM;
		goto out;
	}

	/* 1. 검증, sg 조각 수 세기 */
	for (i = 0; i < num_cmds; i++) {
		u32 nsg;

		switch (ucmds[i].cmd.opcode) {
		case DRM_NPU_CMD_NOP:
		case DRM_NPU_CMD_GEMM:
		case DRM_NPU_CMD_RELU:
		case DRM_NPU_CMD_REQUANT:
			break;
		case DRM_NPU_CMD_DMA_H2D:
		case DRM_NPU_CMD_DMA_D2H:
			ret = vnpu_job_check_dma(job, file, &ucmds[i].dma, &cmd_bo[i], &nsg);
			if (ret)
				goto out;
			num_sg += nsg;
			if (num_sg > NPU_JOB_MAX_SIZE / sizeof(struct npu_sg)) {
				ret = -E2BIG;
				goto out;
			}
			break;
		default:
			ret = -EINVAL;
			goto out;
		}
	}

	size = sizeof(*hdr) + num_cmds * sizeof(*cmds) + num_sg * sizeof(*sg);
	if (size > NPU_JOB_MAX_SIZE) {
		ret = -E2BIG;		/* 명령은 맞지만 BO 조각이 너무 많다 */
		goto out;
	}

	job->buf = dma_alloc_coherent(job->vdev->drm.dev, size, &job->buf_dma,
				      GFP_KERNEL);
	if (!job->buf) {
		ret = -ENOMEM;
		goto out;
	}
	job->buf_size = size;

	hdr = job->buf;
	cmds = job->buf + sizeof(*hdr);
	sg = (struct npu_sg *)(cmds + num_cmds);

	hdr->magic = cpu_to_le32(NPU_JOB_MAGIC);
	hdr->num_cmds = cpu_to_le16(num_cmds);
	hdr->num_sg = cpu_to_le16(num_sg);
	hdr->rsvd[0] = 0;
	hdr->rsvd[1] = 0;

	/* 2. 채우기 */
	for (i = 0; i < num_cmds; i++) {
		const union vnpu_user_cmd *u = &ucmds[i];

		if (cmd_bo[i]) {
			struct npu_cmd_dma *d = (struct npu_cmd_dma *)&cmds[i];
			struct sg_table *sgt = to_drm_gem_shmem_obj(cmd_bo[i])->sgt;
			u32 nsg;

			nsg = vnpu_sg_range(sgt, u->dma.bo_offset, u->dma.len, &sg[sg_idx]);
			memset(d, 0, sizeof(*d));
			d->opcode = cpu_to_le16(u->dma.opcode);
			d->sg_idx = cpu_to_le32(sg_idx);
			d->sg_cnt = cpu_to_le32(nsg);
			d->dev_off = cpu_to_le32(u->dma.dev_off);
			sg_idx += nsg;
		} else {
			unsigned int a;

			cmds[i].opcode = cpu_to_le16(u->cmd.opcode);
			cmds[i].flags = cpu_to_le16(u->cmd.flags);
			for (a = 0; a < ARRAY_SIZE(cmds[i].arg); a++)
				cmds[i].arg[a] = cpu_to_le32(u->cmd.arg[a]);
		}
	}
	ret = 0;

out:
	kvfree(cmd_bo);
	return ret;
}

/*
 * BO resv를 잠그고 의존성과 fence를 단 뒤 스케줄러에 넣는다.
 *
 * 암시적 동기화: 이 job이 쓰는 BO에 앞선 job이 쓰는 중이면(읽기 BO) 또는 누가 읽거나 쓰는
 * 중이면(쓰기 BO) 그 job을 기다린다. 그리고 이 job의 finished fence를 BO에 달아, 뒤의 job과
 * BO_WAIT이 이 job을 기다리게 한다.
 */
static int vnpu_job_push(struct vnpu_job *job)
{
	struct ww_acquire_ctx ctx;
	u32 i;
	int ret;

	ret = drm_gem_lock_reservations(job->bos, job->bo_count, &ctx);
	if (ret)
		return ret;

	for (i = 0; i < job->bo_count; i++) {
		ret = dma_resv_reserve_fences(job->bos[i]->resv, 1);
		if (ret)
			goto out;
		ret = drm_sched_job_add_implicit_dependencies(&job->base, job->bos[i],
							      job->bo_write[i]);
		if (ret)
			goto out;
	}

	/* 여기부터는 실패하지 않는다: arm한 job은 반드시 push해야 한다 */
	drm_sched_job_arm(&job->base);
	job->finished_fence = dma_fence_get(&job->base.s_fence->finished);
	kref_get(&job->refcount);		/* 스케줄러 몫. free_job에서 놓는다 */
	drm_sched_entity_push_job(&job->base);

	for (i = 0; i < job->bo_count; i++)
		dma_resv_add_fence(job->bos[i]->resv, job->finished_fence,
				   job->bo_write[i] ? DMA_RESV_USAGE_WRITE :
						      DMA_RESV_USAGE_READ);

out:
	drm_gem_unlock_reservations(job->bos, job->bo_count, &ctx);
	return ret;
}

/* in_syncs의 syncobj마다 지금 들어 있는 fence를 job의 의존성으로 건다 */
static int vnpu_job_add_in_syncs(struct vnpu_job *job, struct drm_file *file,
				 const struct drm_npu_submit *args)
{
	u32 __user *handles = u64_to_user_ptr(args->in_syncs);
	u32 i, handle;
	int ret;

	for (i = 0; i < args->in_sync_count; i++) {
		if (get_user(handle, handles + i))
			return -EFAULT;
		/* 없는 handle은 -ENOENT, fence가 없는 syncobj는 -EINVAL */
		ret = drm_sched_job_add_syncobj_dependency(&job->base, file, handle, 0);
		if (ret)
			return ret;
	}
	return 0;
}

/*
 * DRM_IOCTL_NPU_SUBMIT (프로세스 문맥). 실패할 수 있는 일(복사, 검증, 할당, 잠금)은 모두
 * 여기서 끝낸다. 성공하면 job은 큐에 들어갔을 뿐이고, 끝났는지는 out syncobj나 BO_WAIT으로 안다.
 */
int vnpu_ioctl_submit(struct drm_device *dev, void *data, struct drm_file *file)
{
	struct vnpu_file_priv *vpriv = file->driver_priv;
	struct drm_npu_submit *args = data;
	struct drm_syncobj *out_sync = NULL;
	union vnpu_user_cmd *ucmds;
	struct vnpu_job *job;
	int ret, idx;

	if (args->pad || !args->num_cmds || args->num_cmds > VNPU_JOB_MAX_CMDS ||
	    args->in_sync_count > DRM_NPU_MAX_IN_SYNCS)
		return -EINVAL;

	ucmds = kvmalloc_array(args->num_cmds, sizeof(*ucmds), GFP_KERNEL);
	if (!ucmds)
		return -ENOMEM;
	if (copy_from_user(ucmds, u64_to_user_ptr(args->cmds),
			   args->num_cmds * sizeof(*ucmds))) {
		ret = -EFAULT;
		goto out_free_cmds;
	}

	if (!drm_dev_enter(dev, &idx)) {
		ret = -ENODEV;
		goto out_free_cmds;
	}

	job = kzalloc_obj(*job);
	if (!job) {
		ret = -ENOMEM;
		goto out_exit;
	}
	kref_init(&job->refcount);		/* SUBMIT 몫 */
	job->vdev = to_vnpu(dev);
	drm_dev_get(dev);			/* vnpu_job_release에서 놓는다 */

	job->done_fence = kzalloc_obj(*job->done_fence);
	if (!job->done_fence) {
		ret = -ENOMEM;
		goto out_put;
	}

	ret = drm_sched_job_init(&job->base, &vpriv->entity, 1, NULL,
				 file->client_id);
	if (ret)
		goto out_put;

	ret = vnpu_job_add_in_syncs(job, file, args);
	if (!ret && args->out_sync) {
		out_sync = drm_syncobj_find(file, args->out_sync);
		if (!out_sync)
			ret = -ENOENT;
	}
	if (!ret)
		ret = vnpu_job_build(job, file, ucmds, args->num_cmds);
	if (!ret)
		ret = vnpu_job_push(job);
	if (ret)
		drm_sched_job_cleanup(&job->base);	/* 건 의존성 fence도 놓는다 */
	else if (out_sync)
		drm_syncobj_replace_fence(out_sync, job->finished_fence);
	if (out_sync)
		drm_syncobj_put(out_sync);

out_put:
	vnpu_job_put(job);
out_exit:
	drm_dev_exit(idx);
out_free_cmds:
	kvfree(ucmds);
	return ret;
}

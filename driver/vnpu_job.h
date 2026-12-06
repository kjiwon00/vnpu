/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * vnpu job 제출 (vnpu_job.c, DESIGN.md 8절, 11절). 4단계.
 *
 * 사용자의 SUBMIT(BO handle + 오프셋으로 된 명령)을 검증하고 번역해 장치용 job 버퍼
 * (npu_job_hdr + cmds[] + sg[])를 만들고, drm_sched로 job 큐에 SUBMIT_JOB SQE를 보낸다.
 *
 *   fd 하나      = drm_sched_entity 하나 (vnpu_file_priv)
 *   job 큐 하나  = drm_gpu_scheduler 하나 + fence 타임라인 하나 (vnpu_job_queue)
 *
 * 4단계는 job 큐를 VNPU_JOB_QUEUES(1)개만 쓴다. 장치는 큐끼리 동시에 실행하고 장치 메모리를
 * 나누지 않으므로(DESIGN.md 8.4), 큐를 여럿 쓰면 한 fd의 job 순서도 깨질 수 있다.
 * 큐 하나면 모든 job이 제출 순서대로 실행된다. 나머지 job 큐는 장치에 만들어만 둔다.
 *
 * rocket과 달리 장치에 IOMMU가 없어 fd별 주소 공간(vm)이 없고, 장치가 레지스터 명령(task)을
 * 하나씩 받지 않고 job 버퍼 하나를 통째로 받으므로 task 배열도 없다.
 *
 * 게스트 커널에 CONFIG_DRM_SCHED가 있어야 한다 (숨은 심볼, 다른 드라이버가 select).
 */
#ifndef VNPU_JOB_H
#define VNPU_JOB_H

#include <linux/kref.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <drm/gpu_scheduler.h>

/* 스케줄러를 붙여 실제로 쓰는 job 큐 수 (qid 1부터). 위 주석 참고 */
#define VNPU_JOB_QUEUES		1
/* job 하나가 이 시간 안에 끝나지 않으면 timedout_job. TCG에서 큰 GEMM도 들어오도록 넉넉히 */
#define VNPU_JOB_TIMEOUT_MS	5000

struct dma_fence;
struct drm_device;
struct drm_file;
struct drm_gem_object;
struct npu_cqe;
struct vnpu_dev;
struct vnpu_job;
struct vnpu_queue;

/*
 * job 큐 하나(qid 1 ~ max_qid)의 스케줄링 상태. ring 자체(vnpu_queue)는 admin과 함께 쓰는
 * 아래층이라 job 전용 상태는 여기에 둔다.
 *
 * 한 큐의 job은 장치가 순서대로 끝내므로(8.4절) 큐 하나가 fence 타임라인 하나다.
 *
 * cid는 inflight[]의 빈 칸 번호다. 동시에 나가 있는 job은 credit_limit(= q_depth - 1) 이하라
 * 빈 칸이 늘 있다. seqno % q_depth로 정하지 않는 이유: CQE를 잃은 job은 timeout까지 칸을
 * 차지하는데, 그동안 뒤의 job들이 끝나며 credit이 돌아오면 같은 칸 번호가 다시 나온다.
 */
struct vnpu_job_queue {
	struct vnpu_queue *q;			/* &vdev->queues[qid] */
	struct drm_gpu_scheduler sched;
	char name[16];				/* "vnpu-q1". 스케줄러 이름, 로그 */

	u64 fence_context;			/* dma_fence_context_alloc(1) */
	u64 fence_seqno;			/* run_job에서만 올린다 (스케줄러가 직렬화) */
	/*
	 * 이 큐의 hw fence들이 함께 쓰는 lock이고, inflight[]도 보호한다. IRQ(vnpu_job_complete)와
	 * 프로세스 문맥(run_job, timedout, cancel)이 함께 쓰므로 프로세스 쪽은 irqsave로 잡는다.
	 * "inflight[cid]에서 꺼내기"와 "fence signal"을 이 lock 하나로 묶어, 한 job의 fence를
	 * 두 곳에서 signal하는 일이 없게 한다.
	 */
	spinlock_t fence_lock;

	/* q_depth칸. cid → 장치에 나가 있고 아직 signal되지 않은 job. 수명은 drm_device(drmm) */
	struct vnpu_job **inflight;
	/*
	 * 다음에 찾기 시작할 칸. 돌아가며 쓰므로 방금 비운 칸을 바로 다시 쓰지 않는다
	 * (timeout으로 버린 job의 CQE가 늦게 와도 새 job과 섞일 가능성이 줄어든다)
	 */
	u16 next_cid;
};

/* fd 하나의 상태. drm_file->driver_priv. open에서 만들고 postclose에서 지운다 */
struct vnpu_file_priv {
	struct vnpu_dev *vdev;
	struct drm_sched_entity entity;		/* 이 fd의 job 대기열 */
};

struct vnpu_job {
	struct drm_sched_job base;		/* 첫 멤버. 어느 큐인지는 base.sched로 안다 */
	struct kref refcount;
	struct vnpu_dev *vdev;

	/*
	 * 이 job이 쓰는 BO (참조 보유, 중복 없음). 같은 BO를 두 번 잠글 수 없으므로 한 BO는 한 칸만
	 * 차지한다. 장치가 써 넣는 BO(DMA_D2H 대상)는 bo_write가 true이고 dma_resv에 WRITE로,
	 * 읽기만 하는 BO(DMA_H2D 원본)는 READ로 fence를 단다.
	 */
	struct drm_gem_object **bos;
	bool *bo_write;
	u32 bo_count;

	/* 장치용 job 버퍼 (npu_job_hdr + cmds[] + sg[]). SUBMIT_JOB의 cdw0~2 */
	void *buf;
	dma_addr_t buf_dma;
	u32 buf_size;				/* NPU_JOB_MAX_SIZE 이하 */

	u16 cid;				/* run_job에서 inflight[]의 빈 칸으로 정한다 */

	/* base.s_fence->finished의 참조. BO의 dma_resv에 다는 것이 이것이다 */
	struct dma_fence *finished_fence;
	/*
	 * hw fence. SUBMIT에서 할당만 하고(run_job은 할당 금지), run_job이 초기화해 스케줄러에
	 * 돌려준다. 완료 IRQ, timeout, 취소 중 한 곳에서 signal한다.
	 */
	struct dma_fence *done_fence;
};

static inline struct vnpu_job *to_vnpu_job(struct drm_sched_job *sched_job)
{
	return container_of(sched_job, struct vnpu_job, base);
}

static inline struct vnpu_job_queue *to_vnpu_job_queue(struct drm_gpu_scheduler *sched)
{
	return container_of(sched, struct vnpu_job_queue, sched);
}

/*
 * probe: job 큐 생성(CREATE_CQ/SQ) 뒤 스케줄러를 만든다.
 * remove: EN=0 뒤에 부른다. 장치가 버린 job의 fence를 -ECANCELED로 끝내고 스케줄러를 닫는다.
 */
int vnpu_job_init(struct vnpu_dev *vdev);
void vnpu_job_fini(struct vnpu_dev *vdev);

/* drm_driver.open / postclose에서 부른다 */
int vnpu_job_open(struct vnpu_file_priv *vpriv);
void vnpu_job_close(struct vnpu_file_priv *vpriv);

/* job 큐의 vnpu_queue.complete. IRQ 문맥: cid로 job을 찾아 done_fence를 signal한다 */
void vnpu_job_complete(struct vnpu_queue *q, const struct npu_cqe *cqe);

int vnpu_ioctl_submit(struct drm_device *dev, void *data, struct drm_file *file);

#endif /* VNPU_JOB_H */

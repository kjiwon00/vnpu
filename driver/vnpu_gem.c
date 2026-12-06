// SPDX-License-Identifier: GPL-2.0-only
/*
 * vnpu: GEM buffer object (DESIGN.md 11절).
 *
 * 3단계는 HOST BO만 만든다. 메모리는 shmem 헬퍼가 관리하고(페이지 할당, mmap 폴트, 해제),
 * 이 파일은 vnpu의 규칙만 입힌다: 입력 검증, BO 종류, 사용자에게 돌려줄 정보.
 * BO 삭제는 DRM 코어의 GEM_CLOSE가, mmap은 DEFINE_DRM_ACCEL_FOPS의 drm_gem_mmap이 한다.
 *
 * 페이지는 처음 접근할 때 할당된다. 장치가 쓸 DMA 주소(sg_table)는 SUBMIT(4단계)에서
 * drm_gem_shmem_get_pages_sgt()로 만들고, 사용자에게는 끝까지 알려 주지 않는다.
 */

#include <linux/dma-resv.h>
#include <linux/slab.h>
#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/drm_utils.h>

#include <drm/vnpu_accel.h>

#include "vnpu_gem.h"

/*
 * drm_driver.gem_create_object. drm_gem_shmem_create()가 객체를 할당할 때 부른다.
 * 바깥 구조체(vnpu_gem_object) 전체를 할당해야 to_vnpu_bo()가 성립한다.
 * funcs는 비워 둔다: 헬퍼가 기본 shmem 동작을 넣고, 기본 free의 kfree가 이 구조체째 해제한다
 * (base.base가 첫 멤버라 주소가 같다).
 */
struct drm_gem_object *vnpu_gem_create_object(struct drm_device *dev,
					      size_t size)
{
	struct vnpu_gem_object *bo;

	bo = kzalloc_obj(*bo);
	if (!bo)
		return ERR_PTR(-ENOMEM);

	return &bo->base.base;
}

int vnpu_ioctl_bo_create(struct drm_device *dev, void *data,
			 struct drm_file *file)
{
	struct drm_npu_bo_create *args = data;
	struct drm_gem_shmem_object *shmem;
	int ret;

	/* 상한은 PAGE_ALIGN이 넘치는 것도 막는다 */
	if (!args->size || args->size > VNPU_BO_MAX_SIZE)
		return -EINVAL;

	switch (args->type) {
	case DRM_NPU_BO_HOST:
		break;
	case DRM_NPU_BO_DEVICE:
		return -EOPNOTSUPP;	/* BAR2 할당기와 함께 나중에 */
	default:
		return -EINVAL;
	}

	/* 내부에서 vnpu_gem_create_object()로 할당하고 GEM/shmem/mmap 오프셋을 초기화한다 */
	shmem = drm_gem_shmem_create(dev, args->size);
	if (IS_ERR(shmem))
		return PTR_ERR(shmem);

	/* handle이 생기면 같은 fd의 다른 스레드가 볼 수 있으므로, 그 전에 다 채운다 */
	to_vnpu_bo(&shmem->base)->type = args->type;

	/*
	 * handle이 자기 참조를 따로 잡으므로 생성 때 받은 참조는 바로 놓는다.
	 * 실패했으면 이 put으로 참조가 0이 되어 BO가 해제된다.
	 */
	ret = drm_gem_handle_create(file, &shmem->base, &args->handle);
	drm_gem_object_put(&shmem->base);

	return ret;
}

int vnpu_ioctl_bo_info(struct drm_device *dev, void *data,
		       struct drm_file *file)
{
	struct drm_npu_bo_info *args = data;
	struct drm_gem_object *obj;

	obj = drm_gem_object_lookup(file, args->handle);	/* 이 fd의 handle 표만 본다 */
	if (!obj)
		return -ENOENT;

	args->type = to_vnpu_bo(obj)->type;
	args->size = obj->size;
	/* drm_gem_shmem_create()가 이미 만들어 둔 오프셋. mmap(fd, offset)에 넘긴다 */
	args->mmap_offset = drm_vma_node_offset_addr(&obj->vma_node);

	drm_gem_object_put(obj);
	return 0;
}

/*
 * BO의 dma_resv에서 job fence(READ, WRITE 모두)를 훑어 실패한 것이 있으면 -EIO.
 * 다 끝난 뒤에 부른다. _unlocked 반복자는 이미 signal된 fence를 건너뛰므로 잠그고 훑는다.
 * 같은 entity의 다음 job fence가 오면 resv에서 자리를 바꾸므로, 실패는 그 BO를 다시 쓰는
 * job이 성공할 때까지만 보인다.
 */
static int vnpu_bo_fence_error(struct drm_gem_object *obj)
{
	struct dma_resv_iter cursor;
	struct dma_fence *fence;
	int ret;

	ret = dma_resv_lock_interruptible(obj->resv, NULL);
	if (ret)
		return ret;

	dma_resv_for_each_fence(&cursor, obj->resv, DMA_RESV_USAGE_READ, fence) {
		if (fence->error) {
			ret = -EIO;
			break;
		}
	}

	dma_resv_unlock(obj->resv);
	return ret;
}

/*
 * DRM_IOCTL_NPU_BO_WAIT. 이 BO를 읽거나 쓰는 job이 모두 끝날 때까지 기다린다.
 * SUBMIT이 job의 finished fence를 BO의 dma_resv에 달아 두므로(입력 READ, 출력 WRITE),
 * READ usage로 기다리면 둘 다 기다린다. timeout_ns는 절대 시각이다.
 */
int vnpu_ioctl_bo_wait(struct drm_device *dev, void *data,
		       struct drm_file *file)
{
	struct drm_npu_bo_wait *args = data;
	struct drm_gem_object *obj;
	long ret;

	if (args->pad)
		return -EINVAL;

	obj = drm_gem_object_lookup(file, args->handle);
	if (!obj)
		return -ENOENT;

	ret = dma_resv_wait_timeout(obj->resv, DMA_RESV_USAGE_READ, true,
				    drm_timeout_abs_to_jiffies(args->timeout_ns));
	if (ret == 0)
		ret = -ETIMEDOUT;
	else if (ret > 0)
		ret = vnpu_bo_fence_error(obj);

	drm_gem_object_put(obj);
	return ret;
}

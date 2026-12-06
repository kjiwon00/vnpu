/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * vnpu GEM buffer object (vnpu_gem.c, DESIGN.md 11절).
 *
 * 3단계는 HOST BO만 만든다. 데이터는 게스트 RAM의 shmem 페이지에 있고, 사용자는 mmap으로,
 * 장치는 job의 DMA 명령(sg 목록)으로 접근한다. 장치에 IOMMU가 없으므로 rocket처럼 BO를
 * 장치 주소 공간에 매핑하지 않고(vm, drm_mm_node 없음), 사용자에게 DMA 주소도 알려 주지 않는다.
 * DMA 주소는 SUBMIT 때 드라이버가 handle과 오프셋을 검증하고 번역해서 job 버퍼에만 쓴다.
 *
 * 크기는 base.base.size(페이지 단위로 올림)를 쓰므로 따로 두지 않는다.
 */
#ifndef VNPU_GEM_H
#define VNPU_GEM_H

#include <linux/sizes.h>
#include <linux/types.h>
#include <drm/drm_gem_shmem_helper.h>

struct drm_device;
struct drm_file;

/* BO 하나의 최대 크기. 드라이버 정책이다(장치 제약이 아님). 게스트 RAM에 맞춰 조정 */
#define VNPU_BO_MAX_SIZE	SZ_256M

struct vnpu_gem_object {
	struct drm_gem_shmem_object base;

	u32 type;		/* DRM_NPU_BO_HOST. DEVICE BO는 BAR2 할당기와 함께 나중에 */
};

static inline struct vnpu_gem_object *to_vnpu_bo(struct drm_gem_object *obj)
{
	return container_of(to_drm_gem_shmem_obj(obj), struct vnpu_gem_object,
			    base);
}

/* drm_driver.gem_create_object. drm_gem_shmem_create()가 부른다 */
struct drm_gem_object *vnpu_gem_create_object(struct drm_device *dev,
					      size_t size);

/* ioctl (프로세스 문맥) */
int vnpu_ioctl_bo_create(struct drm_device *dev, void *data,
			 struct drm_file *file);	/* 크기, 종류 → handle */
int vnpu_ioctl_bo_info(struct drm_device *dev, void *data,
		       struct drm_file *file);		/* handle → mmap offset, 크기, 종류 */
int vnpu_ioctl_bo_wait(struct drm_device *dev, void *data,
		       struct drm_file *file);		/* handle, 절대 시각 → job이 다 끝날 때까지 */

#endif /* VNPU_GEM_H */

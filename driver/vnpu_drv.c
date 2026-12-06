// SPDX-License-Identifier: GPL-2.0-only
/*
 * vnpu: QEMU 가상 NPU(hw/npu)용 DRM accel 드라이버.
 *
 * 이 파일: 모듈/PCI 등록, DRM 장치 등록, probe/remove, 컨트롤러 enable/disable.
 * 계약: npu_hw.h, DESIGN.md (특히 4.4절 "드라이버가 따르는 순서").
 */

#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/slab.h>

#include <drm/drm_accel.h>
#include <drm/drm_drv.h>
#include <drm/drm_gem.h>	/* DEFINE_DRM_ACCEL_FOPS가 drm_gem_mmap을 쓴다 */
#include <drm/drm_ioctl.h>
#include <drm/drm_print.h>

#include <drm/vnpu_accel.h>

#include "vnpu_drv.h"
#include "vnpu_gem.h"
#include "vnpu_job.h"
#include "vnpu_ring.h"


int vnpu_hw_check_id(struct vnpu_dev *vdev)
{
	u32 id = vnpu_rd32(vdev, NPU_REG_ID);

	if (id != NPU_ID_VALUE) {
		drm_err(&vdev->drm, "unknown device id 0x%08x\n", id);
		return -ENODEV;
	}

	vdev->version = vnpu_rd32(vdev, NPU_REG_VERSION);
	if (NPU_VERSION_MAJOR(vdev->version) !=
	    NPU_VERSION_MAJOR(NPU_VERSION_VALUE)) {
		drm_err(&vdev->drm, "unsupported version %u.%u\n",
			NPU_VERSION_MAJOR(vdev->version),
			vdev->version & 0xffff);
		return -ENODEV;
	}

	vdev->cap = vnpu_rd32(vdev, NPU_REG_CAP);
	return 0;
}

int vnpu_hw_wait_csts(struct vnpu_dev *vdev, u32 mask, u32 val,
		      unsigned int timeout_ms)
{
	const bool fail_on_cfs = val & NPU_CSTS_RDY;
	u32 csts;
	int ret;

	ret = readl_poll_timeout(vdev->regs + NPU_REG_CSTS, csts,
				 (csts & mask) == val ||
				 (fail_on_cfs && (csts & NPU_CSTS_CFS)),
				 100, timeout_ms * USEC_PER_MSEC);
	if (ret) {
		drm_err(&vdev->drm, "CSTS timeout: csts 0x%x, want 0x%x/0x%x\n",
			csts, val, mask);
		return ret;
	}

	if ((csts & mask) != val) {
		drm_err(&vdev->drm, "controller fatal status (CSTS 0x%x)\n", csts);
		return -EIO;
	}

	return 0;
}

int vnpu_hw_disable(struct vnpu_dev *vdev)
{
	vnpu_wr32(vdev, NPU_REG_CTRL, 0);

	return vnpu_hw_wait_csts(vdev, NPU_CSTS_RDY, 0, VNPU_CSTS_TIMEOUT_MS);
}

int vnpu_hw_enable(struct vnpu_dev *vdev)
{
	vnpu_wr32(vdev, NPU_REG_CTRL, NPU_CTRL_EN);

	return vnpu_hw_wait_csts(vdev, NPU_CSTS_RDY, NPU_CSTS_RDY,
				 VNPU_CSTS_TIMEOUT_MS);
}


/*
 * DRM_IOCTL_NPU_GET_PARAM. 값은 모두 probe에서 알아 둔 것이라 장치에 명령을 보내지 않는다.
 *
 * drm_dev_enter/exit: remove가 drm_dev_unplug()를 부른 뒤에는 -ENODEV.
 * 지금은 vdev 필드만 읽어 해제된 메모리를 볼 일은 없지만(vdev는 drmm 수명), 뽑힌 장치의
 * 값을 돌려주지 않도록, 그리고 장치를 만지는 다음 ioctl들과 같은 모양이 되도록 둔다.
 */
static int vnpu_get_param_ioctl(struct drm_device *drm, void *data,
				struct drm_file *file)
{
	struct vnpu_dev *vdev = to_vnpu(drm);
	struct drm_npu_param *args = data;
	int ret = 0;
	int idx;

	if (args->pad)
		return -EINVAL;

	if (!drm_dev_enter(drm, &idx))
		return -ENODEV;

	switch (args->param) {
	case DRM_NPU_PARAM_DEVICE_VERSION:
		args->value = vdev->version;
		break;
	case DRM_NPU_PARAM_FW_VERSION:
		args->value = vdev->fw.version;
		break;
	case DRM_NPU_PARAM_NUM_QUEUES:
		args->value = vdev->max_qid;
		break;
	case DRM_NPU_PARAM_DEVMEM_SIZE:
		args->value = vdev->devmem_size;
		break;
	default:
		ret = -EINVAL;
		break;
	}

	drm_dev_exit(idx);
	return ret;
}

/*
 * DRM 코어가 사용자 구조체를 커널로 복사해 data로 넘기고, 돌아오면 다시 복사해 준다
 * (DRM_IOWR). 그래서 핸들러는 copy_from_user/copy_to_user를 하지 않는다.
 */
static const struct drm_ioctl_desc vnpu_drm_ioctls[] = {
	DRM_IOCTL_DEF_DRV(NPU_GET_PARAM, vnpu_get_param_ioctl, 0),
	DRM_IOCTL_DEF_DRV(NPU_BO_CREATE, vnpu_ioctl_bo_create, 0),
	DRM_IOCTL_DEF_DRV(NPU_BO_INFO, vnpu_ioctl_bo_info, 0),
	DRM_IOCTL_DEF_DRV(NPU_SUBMIT, vnpu_ioctl_submit, 0),
	DRM_IOCTL_DEF_DRV(NPU_BO_WAIT, vnpu_ioctl_bo_wait, 0),
};

/*
 * open() 하나마다 drm_file 하나가 생기고 DRM 코어가 이 함수를 부른다.
 * fd별 상태(스케줄러 entity)를 만들어 file->driver_priv에 단다.
 */
static int vnpu_open(struct drm_device *drm, struct drm_file *file)
{
	struct vnpu_file_priv *vpriv;
	int ret;

	vpriv = kzalloc_obj(*vpriv);
	if (!vpriv)
		return -ENOMEM;
	vpriv->vdev = to_vnpu(drm);

	ret = vnpu_job_open(vpriv);
	if (ret) {
		kfree(vpriv);
		return ret;
	}

	file->driver_priv = vpriv;
	return 0;
}

/* 마지막 close 뒤. GEM handle은 DRM 코어가 이 함수 다음에 정리한다 */
static void vnpu_postclose(struct drm_device *drm, struct drm_file *file)
{
	struct vnpu_file_priv *vpriv = file->driver_priv;

	vnpu_job_close(vpriv);
	kfree(vpriv);
}

DEFINE_DRM_ACCEL_FOPS(vnpu_fops);

static const struct drm_driver vnpu_drm_driver = {
	.driver_features	= DRIVER_COMPUTE_ACCEL | DRIVER_GEM | DRIVER_SYNCOBJ,
	.open			= vnpu_open,
	.postclose		= vnpu_postclose,
	.gem_create_object	= vnpu_gem_create_object,	/* BO를 vnpu_gem_object 크기로 */
	.fops			= &vnpu_fops,
	.ioctls			= vnpu_drm_ioctls,
	.num_ioctls		= ARRAY_SIZE(vnpu_drm_ioctls),
	.name			= DRIVER_NAME,
	.desc			= DRIVER_DESC,
	.major			= 0,
	.minor			= 1,
};


static int vnpu_pci_init(struct vnpu_dev *vdev, struct pci_dev *pdev)
{
	int ret;

	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(64));
	if (ret)
		return ret;

	vdev->regs = pcim_iomap_region(pdev, NPU_BAR_REG, DRIVER_NAME);
	if (IS_ERR(vdev->regs))
		return PTR_ERR(vdev->regs);
	vdev->devmem_start = pci_resource_start(pdev, NPU_BAR_DEVMEM);
	vdev->devmem_size = pci_resource_len(pdev, NPU_BAR_DEVMEM);

	ret = vnpu_hw_check_id(vdev);
	if (ret)
		return ret;

	return vnpu_hw_disable(vdev);
}

/* devres action: 이 action보다 먼저 등록된 자원(ring 메모리, IRQ, 펌웨어 버퍼)이 풀리기 전에 EN=0 */
static void vnpu_hw_disable_action(void *data)
{
	vnpu_hw_disable(data);
}

/*
 * devres action: 스케줄러 정리. EN=0 action보다 뒤에 등록되므로 먼저 실행된다.
 * remove에서는 vnpu_remove()의 EN=0 뒤라서, 장치가 버린 job의 fence를 여기서 끝낼 수 있다.
 */
static void vnpu_job_fini_action(void *data)
{
	vnpu_job_fini(data);
}

/*
 * 장치를 쓸 수 있는 상태로 만든다 (DESIGN.md 4.4 probe 1~6번 + admin 확인).
 *
 * 실패 처리: 자원이 모두 devm/pcim/drmm이라 되돌릴 것은 하나뿐이다. EN=1 뒤에 실패하면
 * 장치가 켜진 채로 ring 메모리가 풀려, 장치가 해제된 메모리에 DMA할 수 있다.
 * 그래서 EN=1 직전에 "EN=0" devres action을 등록한다. devres는 역순으로 풀리므로
 * 이 action이 IRQ와 ring 메모리보다 먼저 실행된다 (probe 실패, remove 둘 다).
 * 펌웨어 DMA 버퍼와 job 큐 ring도 같은 이유로 action 등록 전에 할당한다
 * (vnpu_fw_init, vnpu_queues_alloc). 장치에 알리는 것(vnpu_queues_create)만 EN=1 뒤에 한다.
 */
static int vnpu_dev_init(struct vnpu_dev *vdev, struct pci_dev *pdev)
{
	u64 devmem_size;
	int ret;

	ret = vnpu_pci_init(vdev, pdev);	/* 여기서 EN=0, CAP 읽기까지 끝난다 */
	if (ret)
		return ret;

	ret = vnpu_irq_init(vdev);		/* CAP.NQ와 받은 벡터 수로 max_qid를 정한다 */
	if (ret)
		return ret;

	vdev->queues = devm_kcalloc(&pdev->dev, vdev->max_qid + 1,
				    sizeof(*vdev->queues), GFP_KERNEL);
	if (!vdev->queues)
		return -ENOMEM;

	ret = vnpu_admin_alloc(vdev);		/* admin ring, IRQ 벡터 0 */
	if (ret)
		return ret;
	vnpu_admin_setup(vdev);			/* AQA/ASQ/ACQ. EN=0이어야 한다 */

	ret = vnpu_queues_alloc(vdev);		/* job ring, IRQ 벡터 1 ~ max_qid */
	if (ret)
		return ret;

	ret = vnpu_fw_init(vdev);		/* 파일 → DMA 버퍼. 장치에는 아직 안 보낸다 */
	if (ret)
		return ret;

	ret = devm_add_action_or_reset(&pdev->dev, vnpu_hw_disable_action, vdev);
	if (ret)
		return ret;

	ret = vnpu_hw_enable(vdev);		/* EN=1 → RDY=1 (CFS면 -EIO) */
	if (ret)
		return ret;

	/* admin 경로(SQ → 장치 → CQ → MSI-X → complete) 확인. 펌웨어 없이도 받는 명령이다 */
	ret = vnpu_admin_get_param(vdev, NPU_PARAM_DEVMEM_SIZE, &devmem_size);
	if (ret)
		return ret;
	if (devmem_size != vdev->devmem_size) {
		drm_err(&vdev->drm, "device memory %llu bytes, but BAR2 is %llu\n",
			devmem_size, (u64)vdev->devmem_size);
		return -ENODEV;
	}

	ret = vnpu_fw_boot(vdev);		/* FW_LOAD → FW_STS=READY */
	if (ret)
		return ret;

	ret = vnpu_queues_create(vdev);		/* CREATE_CQ → CREATE_SQ. 펌웨어 READY여야 한다 */
	if (ret)
		return ret;

	ret = vnpu_job_init(vdev);		/* job 큐마다 drm_sched */
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(&pdev->dev, vnpu_job_fini_action, vdev);
	if (ret)
		return ret;

	drm_info(&vdev->drm, "v%u.%u, firmware %s v%u.%u, %u job queue(s), %llu MiB device memory\n",
		 NPU_VERSION_MAJOR(vdev->version), vdev->version & 0xffff,
		 vdev->fw.name, vdev->fw.version >> 16, vdev->fw.version & 0xffff,
		 vdev->max_qid, devmem_size >> 20);
	return 0;
}


static int vnpu_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct vnpu_dev *vdev;
	int ret;

	vdev = devm_drm_dev_alloc(&pdev->dev, &vnpu_drm_driver,
								struct vnpu_dev, drm);
	if (IS_ERR(vdev))
		return PTR_ERR(vdev);
	pci_set_drvdata(pdev, vdev);

	ret = pcim_enable_device(pdev);
	if (ret)
		return ret;
	pci_set_master(pdev);

	ret = vnpu_dev_init(vdev, pdev);
	if (ret)
		return ret;

	ret = drm_dev_register(&vdev->drm, 0);
	if (ret) {
		dev_err(&pdev->dev, "Failed to register DRM device: %d\n", ret);
		return ret;
	}

	return 0;
}

/*
 * 역순 정리:
 *   - drm_dev_unplug (새 ioctl 차단, 진행 중인 것 기다림)
 *   - EN=0 → RDY=0 확인
 *   - 그 다음에 메모리 해제 (devm 자원은 자동)
 */
static void vnpu_remove(struct pci_dev *pdev)
{
	/* TODO */
	struct vnpu_dev *vdev = pci_get_drvdata(pdev);

	drm_dev_unplug(&vdev->drm);   /* 새 ioctl 차단 + 사용자 공간에서 장치 숨김 */
	vnpu_hw_disable(vdev);        /* RDY=0 → 장치가 DMA 멈춤 */
	/* BAR 매핑, PCI enable, vdev 해제는 devm/pcim이 자동으로 */
}

static const struct pci_device_id vnpu_pci_ids[] = {
	{ PCI_DEVICE(NPU_VENDOR_ID, NPU_DEVICE_ID) },
	{ }
};
MODULE_DEVICE_TABLE(pci, vnpu_pci_ids);

static struct pci_driver vnpu_pci_driver = {
	.name		= KBUILD_MODNAME,
	.id_table	= vnpu_pci_ids,
	.probe		= vnpu_probe,
	.remove		= vnpu_remove,
	/* 단계 7: .shutdown, .err_handler(reset_prepare/reset_done) */
};
module_pci_driver(vnpu_pci_driver);

MODULE_DESCRIPTION(DRIVER_DESC);
MODULE_LICENSE("GPL");

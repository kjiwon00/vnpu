// SPDX-License-Identifier: GPL-2.0-only
/*
 * vnpu: 펌웨어 로딩 (DESIGN.md 4.4 probe 5번, 7절).
 *
 * 장치는 FW_LOAD 때 이미지를 DMA로 한 번 읽어 헤더와 CRC만 확인하고, 그 버퍼에 쓰지 않는다.
 * 그래서 이미지는 DMA 버퍼에 한 번 복사해 장치 수명 동안 두고, 파일 사본(struct firmware)은
 * 복사 직후 해제한다. 리셋 뒤에는 펌웨어가 사라지므로 복구 경로는 vnpu_fw_boot()만 다시 부른다.
 * (ivpu는 펌웨어가 자기 메모리를 덮어써서 원본 복원용으로 파일 사본을 계속 들고 있다)
 *
 *   vnpu_fw_init()  EN=1 전, probe에서 한 번. 파일 읽기, 검사, DMA 버퍼에 복사
 *   vnpu_fw_boot()  RDY=1 뒤, probe와 복구마다. FW_LOAD → FW_STS=READY 확인
 */

#include <linux/dma-mapping.h>
#include <linux/firmware.h>
#include <linux/module.h>
#include <drm/drm_print.h>

#include "vnpu_drv.h"

#define VNPU_FW_NAME	"npu_fw.bin"

/* 다른 이미지(예: CRC를 일부러 틀린 테스트 이미지)로 바꿔 볼 때 쓴다. 0444라 로드 뒤 바뀌지 않는다 */
static char *vnpu_firmware;
module_param_named(firmware, vnpu_firmware, charp, 0444);
MODULE_PARM_DESC(firmware, "firmware file name (default: " VNPU_FW_NAME ")");

MODULE_FIRMWARE(VNPU_FW_NAME);

/*
 * 펌웨어 파일을 읽어 장치가 읽을 DMA 버퍼에 복사한다. 장치에는 아직 아무것도 보내지 않는다.
 *
 * EN=1 직전에 등록하는 "EN=0" devres action보다 먼저 불러야 한다. 그래야 DMA 버퍼가
 * 그 action보다 먼저 등록되어, 해제할 때는 EN=0(RDY=0 확인) 뒤에 풀린다 (DESIGN.md 원칙 2).
 */
int vnpu_fw_init(struct vnpu_dev *vdev)
{
	struct device *dev = vdev->drm.dev;
	struct vnpu_fw *vfw = &vdev->fw;
	const struct firmware *fw;
	int ret;

	vfw->name = vnpu_firmware ?: VNPU_FW_NAME;

	ret = request_firmware(&fw, vfw->name, dev);
	if (ret) {
		drm_err(&vdev->drm, "failed to load firmware %s: %d\n",
			vfw->name, ret);
		return ret;
	}

	/* 장치도 거부하지만(INVALID_FIELD), 여기서 거르면 원인이 로그에 분명히 남는다 */
	if (fw->size < sizeof(struct npu_fw_hdr) || fw->size > NPU_FW_MAX_SIZE) {
		drm_err(&vdev->drm, "firmware %s: bad size %zu (%zu ~ %u bytes)\n",
			vfw->name, fw->size, sizeof(struct npu_fw_hdr),
			NPU_FW_MAX_SIZE);
		ret = -EINVAL;
		goto out_release;
	}

	/* fw->data는 vmalloc일 수 있고 DMA 주소가 없다. 장치는 연속된 DMA 버퍼 하나를 읽는다 */
	vfw->buf = dmam_alloc_coherent(dev, fw->size, &vfw->dma_addr,
				       GFP_KERNEL);
	if (!vfw->buf) {
		ret = -ENOMEM;
		goto out_release;
	}
	memcpy(vfw->buf, fw->data, fw->size);
	vfw->size = fw->size;
	ret = 0;

out_release:
	release_firmware(fw);	/* 파일 사본은 더 쓰지 않는다. 복구 때는 vfw->buf를 다시 보낸다 */
	return ret;
}

/*
 * vnpu_fw_init()이 준비한 이미지를 FW_LOAD로 올리고 FW_STS=READY를 확인한다.
 * RDY=1이어야 한다(그 전에는 장치가 DMA하지 않는다). 리셋 뒤 복구에서도 이것만 부른다.
 */
int vnpu_fw_boot(struct vnpu_dev *vdev)
{
	struct vnpu_fw *vfw = &vdev->fw;
	u32 version, sts;
	int ret;

	ret = vnpu_admin_fw_load(vdev, vfw->dma_addr, vfw->size, &version);
	if (ret) {
		drm_err(&vdev->drm, "firmware %s rejected: %d\n", vfw->name, ret);
		return ret;
	}

	/* DESIGN.md 4.4 5번: CQE의 성공만 믿지 않고 장치 상태도 확인한다 */
	sts = vnpu_rd32(vdev, NPU_REG_FW_STS);
	if (sts != NPU_FW_STS_READY) {
		drm_err(&vdev->drm, "firmware %s loaded, but FW_STS is %u\n",
			vfw->name, sts);
		return -EIO;
	}

	vfw->version = version;
	return 0;
}

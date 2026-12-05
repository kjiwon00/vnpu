/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * vnpu 펌웨어 로딩 (vnpu_fw.c, DESIGN.md 7절).
 */
#ifndef VNPU_FW_H
#define VNPU_FW_H

#include <linux/types.h>

struct vnpu_dev;

/* 펌웨어 이미지와 상태. vnpu_dev에 값으로 들어간다 */
struct vnpu_fw {
	const char *name;	/* 읽은 파일 이름 (로그, debugfs용) */
	void *buf;		/* 이미지 사본. 장치가 FW_LOAD 때 DMA로 읽는다 */
	dma_addr_t dma_addr;
	size_t size;
	u32 version;		/* FW_LOAD의 CQE result. major << 16 | minor */
};

/* 프로세스 문맥에서만 */
int vnpu_fw_init(struct vnpu_dev *vdev);	/* probe에서 한 번, EN=1 전 */
int vnpu_fw_boot(struct vnpu_dev *vdev);	/* RDY=1 뒤, probe와 복구마다 */

#endif /* VNPU_FW_H */

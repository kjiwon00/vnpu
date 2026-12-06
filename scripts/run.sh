#!/bin/sh
# QEMU 게스트를 띄운다. 레포 디렉터리가 게스트의 /vnpu로 마운트된다 (9p, mount_tag=vnpu).
#   게스트에서: insmod /vnpu/driver/vnpu.ko
#   펌웨어는 /vnpu/npu_fw.bin에서 읽는다(firmware_class.path). tools/mkfw.py npu_fw.bin으로 만든다.
#   insmod 전에 /vnpu가 마운트되어 있어야 한다.
#
# 경로는 환경 변수로 바꿀 수 있다.
#   QEMU_BUILD  QEMU 빌드 디렉터리   (기본 ~/workspace/qemu/build)
#   KERNEL      게스트 커널 bzImage   (기본 ~/workspace/linux/arch/x86/boot/bzImage)
#   INITRD      initramfs            (기본 ~/workspace/rootfs.cpio.gz)
#   IOMMU       1이면 가상 IOMMU(intel-iommu)를 켠다 (기본 1, 0이면 끈다)
#               켜면 장치의 DMA가 IOMMU 번역을 거치고, 드라이버가 매핑하지 않은 주소는 막힌다.
# 추가 인자는 QEMU에 그대로 넘긴다. 예: scripts/run.sh -trace 'npu_*'
set -e
VNPU=$(cd "$(dirname "$0")/.." && pwd)
QEMU_BUILD=${QEMU_BUILD:-$HOME/workspace/qemu/build}
KERNEL=${KERNEL:-$HOME/workspace/linux/arch/x86/boot/bzImage}
INITRD=${INITRD:-$HOME/workspace/rootfs.cpio.gz}
IOMMU=${IOMMU:-1}

MACHINE=q35
CMDLINE="console=ttyS0 nokaslr firmware_class.path=/vnpu"
IOMMU_DEV=
if [ "$IOMMU" = 1 ]; then
  # intel-iommu는 다른 PCI 장치보다 먼저 만들어야 하고, intremap에는 split irqchip이 필요하다
  MACHINE=q35,kernel-irqchip=split
  CMDLINE="$CMDLINE intel_iommu=on iommu.strict=1"
  IOMMU_DEV="-device intel-iommu,intremap=on"
fi

exec "$QEMU_BUILD/qemu-system-x86_64" -L "$QEMU_BUILD/../pc-bios" \
  -M "$MACHINE" -m 1G -nographic \
  -accel kvm -accel tcg \
  -kernel "$KERNEL" -initrd "$INITRD" \
  -append "$CMDLINE" \
  $IOMMU_DEV \
  -virtfs local,path="$VNPU",mount_tag=vnpu,security_model=none \
  -device pcie-root-port,id=rp \
  -device npu,bus=rp,id=npu0 \
  "$@"

#!/usr/bin/env bash
# Build kernel ARM64 (QEMU virt) có bật các tùy chọn debug mà đề yêu cầu theo dõi:
# lockdep, DEBUG_ATOMIC_SLEEP (ngủ trong ngữ cảnh nguyên tử / khi giữ spinlock),
# KASAN, phát hiện tác vụ treo. Chạy trong WSL/Ubuntu, không cần sudo.
#
#   bash qemu-arm64/build-kernel.sh [CÂY_NGUỒN] [THƯ_MỤC_RA]
#   mặc định: ~/linux-5.15.163 (cây của bài lab)  ->  ~/sbpipe-arm64/linux
#
# Cây nguồn gốc không bị sửa: script chép mã nguồn sang THƯ_MỤC_RA rồi build ở đó.
# Cần: gcc-aarch64-linux-gnu, make, flex, bison, bc, libssl-dev, libelf-dev.
set -euo pipefail

SRC=${1:-$HOME/linux-5.15.163}
OUT=${2:-$HOME/sbpipe-arm64/linux}
source "$(dirname "$(readlink -f "$0")")/common.sh"
# Dùng chung thư mục gốc với make-rootfs và pack ngay từ lần đầu.
prepare_workdir "$(dirname "$OUT")"
OUT="$WORKDIR/$(basename "$OUT")"
[[ ! -L "$OUT" && "$(realpath -m "$OUT")" == "$OUT" && "$OUT" != "$(realpath -m "$SRC")" ]] ||
	{ echo "Thư mục kernel đích không an toàn: $OUT" >&2; exit 1; }
export ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-

if [ -f "$OUT/Makefile" ]; then
	echo "dùng lại mã nguồn đã chép ở $OUT (xóa thư mục này nếu muốn chép lại từ $SRC)"
else
	mkdir -p "$OUT"
	if git -C "$SRC" rev-parse HEAD >/dev/null 2>&1; then
		git -C "$SRC" archive HEAD | tar x -C "$OUT"	# bản sạch, bỏ qua file build x86
		# Ghi lại nguồn chính xác của kernel (pack.sh đưa vào manifest).
		echo "$(git -C "$SRC" log -1 --format='%H %s') ($SRC)" > "$OUT/.sbpipe-source"
	else
		cp -a "$SRC"/. "$OUT"/ && make -C "$OUT" mrproper
		echo "$(make -s -C "$OUT" kernelversion) (bản sao của $SRC, không có git)" > "$OUT/.sbpipe-source"
	fi
fi
cd "$OUT"

make defconfig >/dev/null
sed -i 's/=m$/=n/' .config	# không cần module của kernel: build nhanh hơn nhiều
./scripts/config \
	-e DEBUG_KERNEL -e PROVE_LOCKING -e DEBUG_ATOMIC_SLEEP -e DEBUG_LIST \
	-e KASAN -e KASAN_GENERIC \
	-e DETECT_HUNG_TASK --set-val DEFAULT_HUNG_TASK_TIMEOUT 30 \
	-e IKCONFIG -e IKCONFIG_PROC \
	-e DEVTMPFS -e DEVTMPFS_MOUNT -e VIRTIO_BLK -e VIRTIO_PCI -e VIRTIO_MMIO \
	-e EXT4_FS -e BLK_DEV_INITRD -e MODULES -e MODULE_UNLOAD \
	-d MODULE_SIG -d DEBUG_INFO -d DEBUG_INFO_BTF \
	--set-str LOCALVERSION "-dbg" -d LOCALVERSION_AUTO
make olddefconfig >/dev/null
for opt in PROVE_LOCKING DEBUG_ATOMIC_SLEEP DEBUG_MUTEXES KASAN DETECT_HUNG_TASK \
	   IKCONFIG_PROC DEVTMPFS_MOUNT VIRTIO_BLK MODULE_UNLOAD SMP; do
	grep -q "^CONFIG_$opt=y" .config || { echo "LỖI: CONFIG_$opt chưa bật"; exit 1; }
	echo "CONFIG_$opt=y"
done

make -j"$(nproc)" Image modules
echo
echo "kernel : $OUT/arch/arm64/boot/Image  ($(cat include/config/kernel.release))"
echo "KDIR   : $OUT   (dùng để build sbpipe.ko)"

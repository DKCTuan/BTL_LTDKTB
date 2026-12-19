#!/usr/bin/env bash
# Build sbpipe cho ARM64 rồi đóng gói cả project thành đĩa payload cho QEMU.
#
#   bash qemu-arm64/pack.sh [KDIR] [THƯ_MỤC]
#   mặc định KDIR = ~/sbpipe-arm64/linux (từ build-kernel.sh), THƯ_MỤC = ~/sbpipe-arm64
#   -> THƯ_MỤC/payload.img: tar của project, gồm
#        driver/sbpipe.ko        bản đúng
#        driver/sbpipe_bug1.ko   bản lỗi cố ý: bỏ lock
#        driver/sbpipe_bug2.ko   bản lỗi cố ý: ngủ khi giữ lock
#        tests/sbtest, tests/sbstress   link tĩnh cho arm64
#
#        manifest.txt, manifest.sha256   SHA-256 của mã nguồn, module, chương trình
#                                        test và tên log biên dịch của chính lần build này
#
# Build trong bản sao ở THƯ_MỤC/build vì Kbuild không chấp nhận đường dẫn có dấu cách.
# Log biên dịch được lưu vào logs/build_arm64_*.log (bằng chứng cho TC00).
# Nếu payload cũ còn log chưa lấy về, chúng được chép vào logs/ của project trước.
set -euo pipefail

PROJ=$(cd "$(dirname "$(readlink -f "$0")")/.." && pwd)
KDIR=${1:-$HOME/sbpipe-arm64/linux}
# shellcheck source=common.sh
. "$PROJ/qemu-arm64/common.sh"
prepare_workdir "${2:-$HOME/sbpipe-arm64}"
W=$WORKDIR
export ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-

[ -f "$KDIR/Module.symvers" ] || { echo "chưa có kernel đã build ở $KDIR (chạy build-kernel.sh)"; exit 1; }

# Giữ log của lần chạy trước (nếu chưa pull-logs) trước khi ghi đè payload.
mkdir -p "$PROJ/logs"
if [ -f "$W/payload.img" ] && tar tf "$W/payload.img" sbpipe/logs >/dev/null 2>&1; then
	T=$(mktemp -d)
	tar xf "$W/payload.img" -C "$T" sbpipe/logs
	import_logs "$T/sbpipe/logs" "$PROJ/logs"
	rm -rf "$T"
fi

B=$W/build/sbpipe
rm -rf "$W/build"; mkdir -p "$W/build"
mkdir -p "$B"
cp -r "$PROJ"/{driver,tests,qemu-arm64,run_tests.sh,Makefile,README.md} "$B/"
chmod +x "$B/run_tests.sh"
cd "$B"

mkdir -p logs
BLOG=logs/build_arm64_$(date +%Y%m%d_%H%M%S).log
KO_SAVE=$W/build/ko	# ngoài driver/: "make clean" xóa mọi *.ko trong driver/
mkdir -p "$KO_SAVE"
for bug in 1 2 0; do
	make -C driver KDIR="$KDIR" clean >/dev/null
	# KCFLAGS=-g: kèm thông tin debug để scripts/faddr2line đổi địa chỉ ra dòng mã.
	echo "### make -C driver KDIR=$KDIR BUG=$bug KCFLAGS=-g" >> "$BLOG"
	make -C driver KDIR="$KDIR" BUG=$bug KCFLAGS=-g 2>&1 | tee -a "$BLOG" | grep -E 'warning|error|LD \[M\]'
	[ -f driver/sbpipe.ko ] || { echo "build BUG=$bug thất bại"; exit 1; }
	[ $bug = 0 ] || cp driver/sbpipe.ko "$KO_SAVE/sbpipe_bug$bug.ko"
done
cp "$KO_SAVE"/sbpipe_bug*.ko driver/
ls -l driver/*.ko
echo "cảnh báo khi biên dịch driver: $(grep -c 'warning:' "$BLOG")"

make -C tests clean >/dev/null
echo "### make -C tests CC=aarch64-linux-gnu-gcc (-Wall -Wextra -Werror -static)" >> "$BLOG"
make -C tests CC=aarch64-linux-gnu-gcc CFLAGS="-O2 -g -Wall -Wextra -Werror -static" 2>&1 | tee -a "$BLOG"

# Manifest: gắn module + chương trình test với mã nguồn và log biên dịch đã tạo ra chúng.
{
	echo "date        $(date -Iseconds)"
	echo "kernel      $(cat "$KDIR/include/config/kernel.release") ($KDIR)"
	echo "compiler    $(aarch64-linux-gnu-gcc --version | head -1)"
	echo "build_log   $BLOG"
	git -C "$PROJ" rev-parse HEAD 2>/dev/null | sed 's/^/git_commit  /' || true
	# Môi trường chạy test, để dựng lại được đúng như lúc lấy kết quả.
	echo "kernel_img  $(sha256sum "$KDIR/arch/arm64/boot/Image" | cut -d' ' -f1)  arch/arm64/boot/Image"
	echo "kernel_cfg  $(sha256sum "$KDIR/.config" | cut -d' ' -f1)  .config"
	[ -f "$KDIR/.sbpipe-source" ] && sed 's/^/kernel_src  /' "$KDIR/.sbpipe-source"
	Q="/mnt/c/Program Files/qemu/qemu-system-aarch64.exe"
	[ -x "$Q" ] && echo "qemu        $("$Q" --version 2>/dev/null | head -1 | tr -d '\r')"
	if [ -f "$W/rootfs-arm64.img" ]; then
		echo "rootfs_img  $(sha256sum "$W/rootfs-arm64.img" | cut -d' ' -f1)  rootfs-arm64.img"
		[ -f "$W/rootfs-packages.txt" ] && echo "rootfs_pkgs logs/rootfs-packages.txt ($(wc -l < "$W/rootfs-packages.txt") gói)"
	fi
	sha256sum driver/sbpipe.c driver/Makefile tests/sbtest.c tests/sbstress.c tests/Makefile run_tests.sh Makefile qemu-arm64/boot.ps1 qemu-arm64/*.sh |
		sed 's/^/source      /'
} > manifest.txt
[ -f "$W/rootfs-packages.txt" ] && cp "$W/rootfs-packages.txt" logs/ && cp "$W/rootfs-packages.txt" "$PROJ/logs/"
sha256sum driver/sbpipe.ko driver/sbpipe_bug1.ko driver/sbpipe_bug2.ko \
	tests/sbtest tests/sbstress "$BLOG" > manifest.sha256
cat manifest.txt manifest.sha256
cp "$BLOG" "$PROJ/logs/"
cat manifest.txt manifest.sha256 > "$PROJ/logs/manifest_${BLOG#logs/build_arm64_}"

cd "$W/build"
tar cf "$W/payload.img" sbpipe
# Chừa ít nhất 32 MiB cho guest ghi logs ngược về; làm tròn lên bội số 1 MiB.
SZ=$(stat -c %s "$W/payload.img")
truncate -s $(( (SZ / 1048576 + 33) * 1048576 )) "$W/payload.img"
echo "payload: $W/payload.img ($(( $(stat -c %s "$W/payload.img") / 1048576 )) MiB)"

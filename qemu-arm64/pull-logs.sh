#!/usr/bin/env bash
# Lấy thư mục logs/ mà guest đã lưu vào đĩa payload (khi "exit" hoặc chế độ tự động)
# về project trên máy host.
#
#   bash qemu-arm64/pull-logs.sh [THƯ_MỤC]      mặc định ~/sbpipe-arm64
set -euo pipefail

PROJ=$(cd "$(dirname "$(readlink -f "$0")")/.." && pwd)
W=${1:-$HOME/sbpipe-arm64}
source "$PROJ/qemu-arm64/common.sh"
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
tar xf "$W/payload.img" -C "$T" sbpipe/logs
mkdir -p "$PROJ/logs"
import_logs "$T/sbpipe/logs" "$PROJ/logs"
# Giải mã đúng file .ko đã tạo stack, giữ stack gốc nguyên văn.
KDIR=${2:-$W/linux}
KO="$W/build/sbpipe/driver/sbpipe_bug2.ko"
for s in "$T"/sbpipe/logs/stack_bug2_*.log; do
	[ -s "$s" ] && [ -f "$KO" ] && [ -x "$KDIR/scripts/faddr2line" ] || continue
	grep -q "^$(sha256sum "$KO" | cut -d' ' -f1) " "$s" || continue
	mapfile -t offsets < <(grep -oE 'sbpipe_(read|write)\+0x[0-9a-f]+/0x[0-9a-f]+' "$s" | sort -u)
	if [ "${#offsets[@]}" -ge 2 ]; then
		CROSS_COMPILE=aarch64-linux-gnu- "$KDIR/scripts/faddr2line" "$KO" "${offsets[@]}" > "$T/lines"
		cp "$T/lines" "$PROJ/logs/lines_${s##*/}"
	fi
done
# Kết quả các lần chạy tự động (boot.ps1 -Auto N): exit=0 là chính thức, mọi test đạt.
if [ -f "$PROJ/logs/run_results.txt" ]; then
	echo "---- kết quả các lần chạy tự động ----"
	cat "$PROJ/logs/run_results.txt"
fi
# Mặc định vẫn lấy log kể cả khi test lỗi. --status trả mã của lần chạy mới nhất.
if [ "${3:-}" = --status ]; then
	rc=$(awk '{print $4}' "$T"/sbpipe/logs/result_*.txt | tail -1)
	[[ "$rc" =~ ^exit=[0-3]$ ]] || exit 2
	exit "${rc#exit=}"
fi

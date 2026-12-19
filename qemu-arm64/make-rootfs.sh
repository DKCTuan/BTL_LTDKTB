#!/usr/bin/env bash
# Tạo rootfs Ubuntu 24.04 arm64 tối giản (bash, coreutils, kmod, util-linux...) cho
# QEMU ARM64 virt. Không cần sudo: apt chỉ tải gói vào thư mục riêng, gói được giải
# nén bằng dpkg-deb trong fakeroot, ảnh ext4 được tạo bằng "mke2fs -d".
#
#   bash qemu-arm64/make-rootfs.sh [THƯ_MỤC]      mặc định ~/sbpipe-arm64
#   -> THƯ_MỤC/rootfs-arm64.img (ext4, 512 MiB)
#
# Cần: apt, dpkg-deb, fakeroot, e2fsprogs (có sẵn trên Ubuntu/WSL); mạng tới
# ports.ubuntu.com.
set -euo pipefail

# shellcheck source=common.sh
. "$(dirname "$(readlink -f "$0")")/common.sh"
prepare_workdir "${1:-$HOME/sbpipe-arm64}"
W=$WORKDIR
MIRROR=http://ports.ubuntu.com/ubuntu-ports
SUITE=noble
PKGS="bash coreutils util-linux mount kmod grep sed mawk procps findutils tar gzip
      hostname base-files base-passwd libc-bin ncurses-base nano less"

A=$W/apt
mkdir -p "$A"/lists/partial "$A"/cache/archives/partial "$A"/etc/apt.conf.d \
	"$A"/etc/preferences.d "$A"/etc/sources.list.d
: > "$A"/status
echo "deb [arch=arm64 signed-by=/usr/share/keyrings/ubuntu-archive-keyring.gpg] $MIRROR $SUITE main" > "$A"/sources.list
echo "deb [arch=arm64 signed-by=/usr/share/keyrings/ubuntu-archive-keyring.gpg] $MIRROR $SUITE-updates main" >> "$A"/sources.list

APT=(apt-get -q
	-o APT::Architecture=arm64 -o APT::Architectures=arm64
	-o Dir::State="$A" -o Dir::State::Lists="$A/lists" -o Dir::State::status="$A/status"
	-o Dir::Cache="$A/cache" -o Dir::Etc::SourceList="$A/sources.list"
	-o Dir::Etc::SourceParts="$A/etc/sources.list.d" -o Dir::Etc::Parts="$A/etc/apt.conf.d"
	-o Dir::Etc::PreferencesParts="$A/etc/preferences.d" -o Debug::NoLocking=1)

"${APT[@]}" update
# shellcheck disable=SC2086
"${APT[@]}" install -y --download-only --no-install-recommends $PKGS
DEBS=("$A"/cache/archives/*.deb)
echo "đã tải ${#DEBS[@]} gói, $(du -sh "$A"/cache/archives | cut -f1)"

R=$W/rootfs
rm -rf "$R" "$W"/rootfs-arm64.img
mkdir -p "$R"

# Chạy trong fakeroot để mọi file trong ảnh thuộc root:root.
fakeroot bash -euo pipefail -s "$R" "$W" "${DEBS[@]}" <<'IN_FAKEROOT'
R=$1; W=$2; shift 2
cd "$R"
# Ubuntu 24.04 dùng merged /usr: /bin, /sbin, /lib là symlink vào /usr.
mkdir -p usr/bin usr/sbin usr/lib etc root tmp proc sys dev run var/log
ln -s usr/bin bin; ln -s usr/sbin sbin; ln -s usr/lib lib
for d in "$@"; do
	dpkg-deb --fsys-tarfile "$d" | tar -x --keep-directory-symlink -C "$R"
done
chmod 1777 tmp
# Không chạy postinst của gói, nên tự tạo các file cấu hình tối thiểu.
cp usr/share/base-passwd/passwd.master etc/passwd
cp usr/share/base-passwd/group.master etc/group
echo sbpipe-arm64 > etc/hostname
echo 'PS1="root@sbpipe-arm64:\w# "' > root/.bashrc
# Các lệnh vốn do update-alternatives (trong postinst) tạo ra.
ln -s mawk usr/bin/awk
ln -s bash usr/bin/sh		# /bin/sh (vốn do gói dash cài), cần cho zcat, ...
ln -s nano usr/bin/editor

cat > sbin/sbpipe-init <<'EOF'
#!/bin/bash
# init của rootfs: gắn hệ thống file, chép project từ đĩa thứ hai (/dev/vdb, tạo bởi
# qemu-arm64/pack.sh) vào /root/sbpipe, mở shell root. Gõ "exit" để lưu project
# (kèm logs/) ngược lên /dev/vdb và tắt máy.
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin HOME=/root TERM=vt100
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev 2>/dev/null
mkdir -p /dev/pts; mount -t devpts devpts /dev/pts; ln -sfn /proc/self/fd /dev/fd
mount -t tmpfs tmp /tmp; mount -t tmpfs run /run
hostname -F /etc/hostname
cd /root
if [ -b /dev/vdb ] && tar tf /dev/vdb >/dev/null 2>&1; then
	rm -rf /root/sbpipe && tar xf /dev/vdb -C /root && echo "sbpipe-init: đã chép project vào /root/sbpipe"
	cd /root/sbpipe
fi
echo "sbpipe-init: $(uname -r) $(uname -m), $(nproc) CPU"

save_and_off() {
	if [ -d /root/sbpipe ] && [ -b /dev/vdb ]; then
		tar cf /dev/vdb -C /root sbpipe && echo "sbpipe-init: đã lưu /root/sbpipe (kèm logs) về đĩa payload"
	fi
	sync; echo o > /proc/sysrq-trigger; sleep 10
}

# Chế độ tự động: thêm "sbpipe.auto=N" (N = 0/1/2 = bản đúng / bug 1 / bug 2) vào
# dòng lệnh kernel để chạy run_tests.sh rồi tự tắt máy.
AUTO=$(sed -n 's/.*sbpipe\.auto=\([0-9]\).*/\1/p' /proc/cmdline)
SECS=$(sed -n 's/.*sbpipe\.secs=\([0-9]*\).*/\1/p' /proc/cmdline)
if [ -n "$AUTO" ] && [ -d /root/sbpipe ]; then
	KO=driver/sbpipe.ko; [ "$AUTO" != 0 ] && KO=driver/sbpipe_bug$AUTO.ko
	./run_tests.sh --ko "$KO" --bug "$AUTO" --stress-secs "${SECS:-60}"
	RC=$?
	echo "sbpipe-init: run_tests.sh EXIT=$RC"
	# Kết quả máy đọc được, để máy host kiểm tra sau khi QEMU tắt (pull-logs.sh).
	echo "$(date -Iseconds) bug=$AUTO stress=${SECS:-60} exit=$RC" >> logs/run_results.txt
	save_and_off
fi

echo "sbpipe-init: chạy test:  ./run_tests.sh --ko driver/sbpipe.ko   | thoát: exit"
setsid -c bash -i
save_and_off
EOF
chmod 755 sbin/sbpipe-init
cd "$W"
mke2fs -q -t ext4 -L sbpipe-root -d "$R" rootfs-arm64.img 512M
IN_FAKEROOT

# Ghi lại đúng phiên bản các gói đã dùng, để có thể dựng lại môi trường giống hệt.
for d in "${DEBS[@]}"; do dpkg-deb -f "$d" Package Version | paste -sd' '; done | sort > "$W/rootfs-packages.txt"
echo "rootfs: $W/rootfs-arm64.img  (danh sách gói: $W/rootfs-packages.txt)"

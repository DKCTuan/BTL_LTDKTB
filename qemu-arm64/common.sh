# Dùng chung cho các script trong qemu-arm64/ (source, không chạy trực tiếp).

# prepare_workdir THƯ_MỤC: chỉ chấp nhận thư mục làm việc do các script này tạo ra
# (có file đánh dấu .sbpipe-arm64), hoặc thư mục chưa có / rỗng. Tránh việc truyền
# nhầm đường dẫn rồi các lệnh "rm -rf THƯ_MỤC/build" xóa dữ liệu khác.
# Đặt biến WORKDIR = đường dẫn tuyệt đối đã chuẩn hóa.
prepare_workdir() {
	local w
	w=$(realpath -m "$1")
	case "$w" in
	/ | "$HOME" | /home | /mnt | /mnt/? | /root | /tmp | /usr | /usr/* | /etc | /etc/* | /bin | /var)
		echo "LỖI: không dùng $w làm thư mục làm việc" >&2
		exit 1 ;;
	esac
	if [ -e "$w" ] && [ ! -f "$w/.sbpipe-arm64" ] && [ -n "$(ls -A "$w" 2>/dev/null)" ]; then
		echo "LỖI: $w đã có dữ liệu khác (không có file đánh dấu .sbpipe-arm64)." >&2
		echo "     Chọn thư mục khác, hoặc tạo file đó nếu chắc chắn đây là thư mục của sbpipe." >&2
		exit 1
	fi
	mkdir -p "$w"
	touch "$w/.sbpipe-arm64"
	WORKDIR=$w
}

# Log của từng phiên không được ghi đè. Gộp lịch sử của các payload
# độc lập theo thời gian, giữ cả lịch sử do rootfs phiên bản cũ tạo.
import_logs() {
	local src=$1 dest=$2 f name tmp
	mkdir -p "$dest"
	for f in "$src"/*; do
		[ -f "$f" ] && [ ! -L "$f" ] || continue
		name=${f##*/}
		case $name in
			run_results.txt) continue ;;
			rootfs-packages.txt) cp "$f" "$dest/"; continue ;;
		esac
		if [ -f "$dest/$name" ]; then
			cmp -s "$f" "$dest/$name" || { echo "Trùng tên log khác nội dung: $name" >&2; return 1; }
		else
			cp "$f" "$dest/"
		fi
	done
	tmp=$(mktemp "$dest/.history.XXXXXX")
	{
		for f in "$dest/run_results.txt" "$src/run_results.txt" "$dest"/result_*.txt; do
			if [ -s "$f" ]; then cat "$f"; fi
		done
	} | awk '{print $1,$2,$3,$4}' | LC_ALL=C sort -u > "$tmp"
	mv "$tmp" "$dest/run_results.txt"
}

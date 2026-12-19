#!/usr/bin/env bash
# Chạy toàn bộ bộ test sbpipe (TC00–TC20).
#
#   sudo ./run_tests.sh                     tự biên dịch, chạy bản driver đúng, stress 60 s
#   sudo ./run_tests.sh --bug 1             bản lỗi cố ý: bỏ lock
#   sudo ./run_tests.sh --bug 2             bản lỗi cố ý: ngủ khi giữ lock
#   sudo ./run_tests.sh --stress-secs 120   stress lâu hơn
#   sudo ./run_tests.sh --ko FILE.ko        không biên dịch: dùng module và chương trình
#                                           test build sẵn (guest QEMU không có gcc).
#                                           TC00 dùng log biên dịch ghi trong manifest.txt
#
# Mã thoát:
#   0  mọi test đạt VÀ lần chạy đủ điều kiện chính thức (không test nào bị bỏ qua,
#      stress >= 60 s, bản driver đúng)
#   1  có test không đạt
#   2  không chạy được (thiếu quyền root, 1 CPU, build lỗi, thiếu file)
#   3  không test nào hỏng nhưng lần chạy không chính thức (bỏ qua test, stress ngắn)
#
# Log đầy đủ (kèm dmesg) được lưu trong logs/.
set -u
export LC_ALL=C
cd "$(dirname "$(readlink -f "$0")")" || exit 2

BUG=0
STRESS_SECS=60
KO=
if [ "$(id -u)" -ne 0 ]; then
	echo "Cần quyền root: sudo $0 $*"
	exit 2
fi
while [ $# -gt 0 ]; do
	[ $# -ge 2 ] && [ -n "$2" ] || { echo "Thiếu giá trị cho $1"; exit 2; }
	case "$1" in
	--bug)          BUG="$2"; shift 2 ;;
	--stress-secs)  STRESS_SECS="$2"; shift 2 ;;
	--ko)           KO="$2"; shift 2 ;;
	*) echo "usage: $0 [--bug 0|1|2] [--stress-secs N] [--ko FILE.ko]"; exit 2 ;;
	esac
done

[[ $BUG =~ ^[012]$ && $STRESS_SECS =~ ^[1-9][0-9]{0,4}$ ]] || {
	echo "--bug phải là 0, 1, 2 và --stress-secs là số nguyên 1..99999"; exit 2; }
if [ "$BUG" != 0 ] && { [ "$(uname -m)" != aarch64 ] || ! grep -qw 'init=/sbin/sbpipe-init' /proc/cmdline; }; then
	echo "Chỉ chạy bản lỗi trong guest QEMU ARM64 của project."; exit 2
fi
mkdir -p logs || exit 2
STAMP=$(date +%Y%m%d_%H%M%S)
[ ! -e "logs/test_${STAMP}_bug${BUG}.log" ] || STAMP=${STAMP}_$$
LOG="logs/test_${STAMP}_bug${BUG}.log"
DMESG_LOG="logs/dmesg_${STAMP}_bug${BUG}.log"
exec > >(tee "$LOG") 2>&1
# Mỗi lần chạy có một file kết quả riêng, kể cả khi tiền kiểm thất bại.
trap 'rc=$?; printf "%s bug=%s stress=%s exit=%s log=%s\n" "$(date -Iseconds)" "$BUG" "$STRESS_SECS" "$rc" "$LOG" > "logs/result_${STAMP}_bug${BUG}.txt"' EXIT

# Dấu hiệu lỗi kernel: bất kỳ dòng nào khớp đều làm test đang chạy bị FAIL.
# x86 in "Call Trace:", ARM64 in "Call trace:" và "Internal error: Oops".
BADPAT='Oops|BUG:|WARNING:|Call [Tt]race|Internal error|Unable to handle kernel|general protection fault|kernel BUG|INFO: task .* blocked|soft lockup|hard LOCKUP|UBSAN|KASAN|KCSAN|possible circular locking|possible recursive locking|sleeping function called from invalid context|scheduling while atomic|lock held when returning|refcount_t'

PASS=0
FAIL=0
SKIP=0
RESULTS=()

record() {	# record ID PASS|FAIL|SKIP "mô tả"
	local id=$1 res=$2 desc=$3
	kcheck
	if [ -n "$KBAD" ]; then
		echo "    dmesg có dấu hiệu lỗi kernel trong lúc chạy $id:"
		echo "$KBAD" | sed 's/^/      /'
		res=FAIL
	fi
	RESULTS+=("$(printf '%-5s %-4s %s' "$id" "$res" "$desc")")
	case $res in
	PASS) PASS=$((PASS + 1)) ;;
	SKIP) SKIP=$((SKIP + 1)) ;;
	*)    FAIL=$((FAIL + 1)) ;;
	esac
	echo "==> $id $res"
	echo
}

# Giữ nguyên priority để phát hiện cả pr_warn không có chữ WARNING.
# Không bỏ qua splat. Chỉ tách thông báo taint của external module và
# đúng ba giá trị không hợp lệ do TC17 cố ý truyền. Riêng guest ARM64
# cho phép phân loại thông báo độ trễ hrtimer, vẫn giữ bản raw và đếm riêng.
TIMER_ENV=0
if [ "$(uname -m)" = aarch64 ] && grep -qw 'init=/sbin/sbpipe-init' /proc/cmdline &&
   [ "${SBPIPE_STRICT:-0}" = 0 ]; then
	TIMER_ENV=1
fi
TIMER_RE='^<4>\[[ ]*[0-9]+\.[0-9]+\] hrtimer: interrupt took [0-9]+ ns$'
echo "hrtimer môi trường QEMU: ngoại lệ=$TIMER_ENV (SBPIPE_STRICT=1 để tắt)"
kernel_log() {
	local buf
	buf=$(dmesg --raw) || return 1
	[[ $buf == *"$MARK"* ]] || return 1
	printf '%s\n' "$buf" | sed -n "/$MARK/,\$p"
}
kernel_errors() {
	awk -v pat="$BADPAT" -v allow_timer="$TIMER_ENV" '
		$0 ~ pat { print; next }
		allow_timer && /^<4>\[[ ]*[0-9]+\.[0-9]+\] hrtimer: interrupt took [0-9]+ ns$/ { next }
		/^<[0-4]>/ {
			if ($0 ~ /^<4>\[[^]]+\] sbpipe: loading out-of-tree module taints kernel\.$/) next
			if ($0 ~ /^<3>\[[^]]+\] sbpipe: capacity must be in \[64, 1048576\], got (10|63|1048577)$/) next
			print
		}'
}
# KBAD chỉ chứa những dòng lỗi mới từ lần kiểm tra trước.
# Gọi trực tiếp (không trong $(...)) để KLINES được cập nhật ở shell chính.
KLINES=0
KBAD=
kcheck() {
	local all n
	all=$(kernel_log) || { KBAD="(không đọc được dmesg hoặc mất mốc $MARK)"; return; }
	# Mất dấu mốc = log kernel đã tràn vòng: không thể kết luận là dmesg sạch.
	if [[ ! $all =~ ^\<[0-9]+\> ]]; then KBAD="dmesg thiếu priority"; return; fi
	n=$(printf '%s\n' "$all" | wc -l)
	KBAD=$(printf '%s\n' "$all" | tail -n +$((KLINES + 1)) | kernel_errors)
	KLINES=$n
}

loaded() { grep -q '^sbpipe ' /proc/modules; }
load() {	# load [tham số...]: thành công khi insmod được và có đủ /dev/sbpipe0..1
	insmod "$KO" "$@" || { echo "    LỖI: insmod $KO $* thất bại"; return 1; }
	udevadm settle 2>/dev/null
	[ -c /dev/sbpipe0 ] && [ -c /dev/sbpipe1 ] || { echo "    LỖI: thiếu /dev/sbpipe0..1 sau insmod"; return 1; }
}
unload() {	# thành công khi module không còn nạp
	if loaded; then
		rmmod sbpipe || { echo "    LỖI: rmmod sbpipe thất bại"; return 1; }
	fi
	udevadm settle 2>/dev/null
	! loaded
}
reload() { unload && load "$@"; }
# Không còn dấu vết nào của module (dùng sau rmmod hoặc insmod thất bại).
leftovers() {
	local p left=
	for p in /dev/sbpipe0 /dev/sbpipe1 /sys/class/sbpipe /sys/module/sbpipe; do
		[ -e "$p" ] && left="$left $p"
	done
	grep -qw sbpipe /proc/devices && left="$left /proc/devices"
	echo "$left"
}

echo "=================== sbpipe test suite ==================="
echo "date      : $(date)"
echo "kernel    : $(uname -r)  ($(uname -m))"
echo "cpus      : $(nproc)"
echo "gcc       : $(gcc --version 2>/dev/null | head -1)"
KCONF=$( { zcat /proc/config.gz || cat "/boot/config-$(uname -r)"; } 2>/dev/null |
	grep -E '^CONFIG_(PROVE_LOCKING|DEBUG_ATOMIC_SLEEP|KASAN|DEBUG_MUTEXES)=y' | sed 's/^CONFIG_//; s/=y//' | xargs)
echo "kdebug    : ${KCONF:-không bật (kernel thường)}"
echo "bug mode  : $BUG"
echo "stress    : ${STRESS_SECS}s"
echo
if [ "$(nproc)" -lt 2 ]; then
	echo "LỖI: máy chỉ có 1 CPU. Đề bài yêu cầu kiểm thử trên máy nhiều CPU."
	exit 2
fi

# ---------------------------------------------------------------- build
echo "---- build ----"

NWARN=
BUILT=
BLOG=
if [ -n "$KO" ]; then
	echo "dùng module build sẵn: $KO"
	[ -f "$KO" ] && [ -x tests/sbtest ] && [ -x tests/sbstress ] || {
		echo "thiếu $KO hoặc tests/sbtest, tests/sbstress"; exit 2; }
	# manifest.txt + manifest.sha256 do qemu-arm64/pack.sh tạo. Chỉ chạy tiếp khi:
	#  1) module, chương trình test và log biên dịch khớp checksum của lần build đó,
	#  2) mã nguồn hiện có khớp checksum mã nguồn ghi trong manifest.txt,
	#  3) file --ko đúng là module của chế độ --bug đang chạy.
	if [ ! -s manifest.txt ] || [ ! -s manifest.sha256 ]; then
		echo "Thiếu manifest của pack.sh, dừng trước insmod."; exit 2
	else
		BLOG=$(awk '$1=="build_log"{print $2}' manifest.txt)
		[[ "$BLOG" =~ ^logs/build_arm64_[0-9_]+\.log$ && -s "$BLOG" ]] || { echo "Log build không hợp lệ"; exit 2; }
		for f in driver/sbpipe.ko driver/sbpipe_bug{1,2}.ko tests/sbtest tests/sbstress "$BLOG"; do
			awk -v f="$f" '$2==f{n++} END{exit n!=1}' manifest.sha256 || { echo "Manifest thiếu/trùng $f"; exit 2; }
		done
		for f in driver/sbpipe.c driver/Makefile tests/{sbtest.c,sbstress.c,Makefile} run_tests.sh Makefile qemu-arm64/{boot.ps1,*.sh}; do
			awk -v f="$f" '$1=="source" && $3==f{n++} END{exit n!=1}' manifest.txt || { echo "Manifest thiếu/trùng $f"; exit 2; }
		done
		echo "manifest:"; sed 's/^/  /' manifest.txt
		EXPECT=driver/sbpipe.ko
		[ "$BUG" != 0 ] && EXPECT=driver/sbpipe_bug$BUG.ko
		WANT=$(awk -v f="$EXPECT" '$2==f{print $1}' manifest.sha256)
		GOT=$(sha256sum "$KO" | awk '{print $1}')
		echo "kiểm tra checksum (module, test, log biên dịch; mã nguồn):"
		if sha256sum -c manifest.sha256 &&
		   awk '$1=="source"{print $2"  "$3}' manifest.txt | sha256sum -c - &&
		   [ -n "$WANT" ] && [ "$GOT" = "$WANT" ]; then
			echo "  $KO là $EXPECT của manifest: OK"
			NWARN=$(grep -ci 'warning:' "$BLOG")
		else
			echo "LỖI: không khớp manifest, hoặc $KO không phải $EXPECT (cho --bug $BUG)."
			echo "Dừng: không nạp module chưa xác minh được."
			exit 2
		fi
	fi
else
	BUILT=1
	KO=driver/sbpipe.ko
	make -C driver clean >/dev/null 2>&1
	BUILD_OUT=$(make -C driver BUG="$BUG" 2>&1)
	BUILD_RC=$?
	echo "$BUILD_OUT"
	if [ $BUILD_RC -ne 0 ] || [ ! -f "$KO" ]; then echo "build driver failed"; exit 2; fi
	make -C tests clean && make -C tests || { echo "build tests failed"; exit 2; }
	NWARN=$(echo "$BUILD_OUT" | grep -ci 'warning:')
fi
modinfo "$KO" | grep -E '^(vermagic|srcversion|parm)'
echo "sha256 các file được test:"
sha256sum "$KO" tests/sbtest tests/sbstress | sed 's/^/  /'
echo

MARK="sbpipe-test-${STAMP}-$$"
printf '<6>%s\n' "$MARK" > /dev/kmsg || exit 2
unload || { echo "không gỡ được module sbpipe đang nạp"; exit 2; }

# ---------------------------------------------------------------- TC00: build
echo "[TC00] biên dịch không cảnh báo"
[ -n "$BLOG" ] && [ -f "$BLOG" ] && echo "    log biên dịch: $BLOG" && sed 's/^/      /' "$BLOG"
if [ "$NWARN" = 0 ]; then
	echo "    ok: 0 cảnh báo"; record TC00 PASS "biên dịch không cảnh báo"
else
	echo "    FAIL: $NWARN cảnh báo"; record TC00 FAIL "biên dịch không cảnh báo"
fi

# ---------------------------------------------------------------- TC01: load
echo "[TC01] nạp module, tạo /dev/sbpipe0, /dev/sbpipe1 tự động"
res=PASS
load || res=FAIL
MAJ=$(awk '$2=="sbpipe"{print $1}' /proc/devices)
for i in 0 1; do
	if [ ! -c /dev/sbpipe$i ]; then echo "    FAIL: không có /dev/sbpipe$i"; res=FAIL; continue; fi
	M=$((16#$(stat -c %t /dev/sbpipe$i))); m=$((16#$(stat -c %T /dev/sbpipe$i)))
	echo "    /dev/sbpipe$i: char $M:$m"
	[ "$M" = "$MAJ" ] && [ "$m" = "$i" ] || { echo "    FAIL: số thiết bị sai (major /proc/devices=$MAJ)"; res=FAIL; }
	[ -e /sys/class/sbpipe/sbpipe$i ] || { echo "    FAIL: thiếu /sys/class/sbpipe/sbpipe$i"; res=FAIL; }
done
CAPV=$(cat /sys/module/sbpipe/parameters/capacity 2>/dev/null)
echo "    major động = $MAJ, capacity mặc định = $CAPV"
[ "$CAPV" = 4096 ] || { echo "    FAIL: capacity mặc định phải là 4096"; res=FAIL; }
record TC01 $res "nạp module, tạo thiết bị tự động"

# ---------------------------------------------------------------- TC02..TC15
# Nạp lại module trước mỗi test: test nào cũng bắt đầu từ thiết bị mới (head = 0),
# và trạng thái hỏng do bản driver lỗi không lan sang test sau.
# Chụp stack thật trong TC07 của BUG=2, khi cả hai phía cùng bị chặn.
capture_deadlock() {
	local p comm w r wr deadline=$((SECONDS + 20))
	# Trên TCG, fork/exec cat cho từng PID có thể tốn lâu hơn cả TC07.
	# Chỉ ghép hai PID đang chờ trong cùng một lần quét.
	while ((SECONDS < deadline)); do
		sleep 0.2
		r= wr=
		for p in /proc/[0-9]*; do
			IFS= read -r comm 2>/dev/null < "$p/comm" || continue
			[ "$comm" = sbtest ] || continue
			w=$(<"$p/wchan") || continue
			case $w in sbpipe_write) wr=$p ;; sbpipe_read) r=$p ;; esac
		done
		if [ -n "$wr" ] && [ -n "$r" ]; then
			{
				uname -a
				sha256sum "$KO"
				for p in "$wr" "$r"; do
					echo "pid=${p##*/} wchan=$(cat "$p/wchan") state=$(awk '{print $3}' "$p/stat")"
					cat "$p/stack"
				done
			} > "logs/stack_bug2_${STAMP}.log"
			echo "    stack TC07: logs/stack_bug2_${STAMP}.log"
			return
		fi
	done
	echo "    TC07: không quan sát được đồng thời hai stack trong 20 s"
}
declare -A DESCS
while read -r id desc; do DESCS["$id"]=$desc; done < <(./tests/sbtest list)
for t in TC02 TC03 TC04 TC05 TC06 TC07 TC08 TC09 TC10 TC11 TC12 TC13 TC14 TC15; do
	desc=${DESCS[$t]:-$t}
	if ! reload; then
		echo "[$t] $desc"; echo "    FAIL: không nạp lại được module trước test"
		record "$t" FAIL "$desc"; continue
	fi
	snap=
	if [ "$BUG" = 2 ] && [ "$t" = TC07 ]; then capture_deadlock & snap=$!; fi
	if ./tests/sbtest "$t"; then record "$t" PASS "$desc"; else record "$t" FAIL "$desc"; fi
	[ -z "$snap" ] || wait "$snap"
done

# ---------------------------------------------------------------- TC16: rmmod
echo "[TC16] rmmod khi còn file đang mở; gỡ sạch; nạp/gỡ lặp lại"
res=PASS
if reload && exec 3</dev/sbpipe0; then
	echo "    đã mở /dev/sbpipe0 (fd 3); lsmod: $(lsmod | grep '^sbpipe ')"
	ERR=$(rmmod sbpipe 2>&1)
	if ! loaded; then
		echo "    FAIL: rmmod thành công dù /dev/sbpipe0 còn mở"; res=FAIL
	elif echo "$ERR" | grep -qi "in use"; then
		echo "    ok: rmmod bị từ chối vì module đang được dùng: $ERR"
	else
		echo "    FAIL: rmmod lỗi nhưng không phải vì đang dùng: $ERR"; res=FAIL
	fi
	exec 3<&-
	if unload; then
		LEFT=$(leftovers)
		if [ -z "$LEFT" ]; then
			echo "    ok: sau khi đóng file, rmmod thành công, không còn /dev/sbpipe*, /sys/class/sbpipe, /sys/module/sbpipe, /proc/devices"
		else
			echo "    FAIL: còn sót:$LEFT"; res=FAIL
		fi
	else
		echo "    FAIL: rmmod thất bại sau khi đã đóng file"; res=FAIL
	fi
	for n in $(seq 1 10); do
		if ! load || ! unload || [ -n "$(leftovers)" ]; then
			echo "    FAIL: vòng nạp/gỡ thứ $n"; res=FAIL; break
		fi
	done
	[ $res = PASS ] && echo "    ok: 10 vòng insmod/rmmod liên tiếp, mỗi vòng đều gỡ sạch"
else
	echo "    FAIL: không nạp được module hoặc không mở được /dev/sbpipe0"; res=FAIL
	exec 3<&-
fi
record TC16 $res "rmmod bị từ chối khi còn file mở; gỡ sạch"

# ---------------------------------------------------------------- TC17: capacity
echo "[TC17] tham số capacity: giá trị biên, chức năng ở capacity nhỏ nhất và lớn nhất"
res=PASS
unload || res=FAIL
for bad in 10 63 1048577; do
	if insmod "$KO" capacity=$bad 2>/dev/null; then
		echo "    FAIL: capacity=$bad phải bị từ chối"; res=FAIL; unload
	elif dmesg | sed -n "/$MARK/,\$p" | grep -q "capacity must be in .*got $bad\$" && [ -z "$(leftovers)" ]; then
		echo "    ok: capacity=$bad bị từ chối (EINVAL, có thông báo trong dmesg, không để lại gì)"
	else
		echo "    FAIL: capacity=$bad bị từ chối nhưng không đúng lý do hoặc còn sót tài nguyên"; res=FAIL
	fi
done
for c in 64 65 127 4095 4097 1048576 256 ""; do
	case $c in
	64)      TESTS="TC03 TC06 TC08 TC10 TC12 TC17" ;;	# capacity nhỏ nhất: các test về ranh giới
	65|127|4095|4097) TESTS="TC03 TC17" ;;
	1048576) TESTS="TC03 TC06 TC17" ;;			# capacity lớn nhất
	*)       TESTS="TC17" ;;
	esac
	echo "    capacity = ${c:-mặc định (4096)}: $TESTS"
	# Nạp lại trước từng test con: test nào cũng bắt đầu từ thiết bị mới (head = 0),
	# như ở capacity mặc định (TC12 cần điều này để lỗi rơi vào đoạn chép thứ hai).
	for t in $TESTS; do
		if [ -n "$c" ]; then load capacity=$c; else load; fi || { res=FAIL; continue; }
		got=$(cat /sys/module/sbpipe/parameters/capacity)
		[ "$got" = "${c:-4096}" ] || { echo "    FAIL: capacity = $got, mong đợi ${c:-4096}"; res=FAIL; }
		./tests/sbtest "$t" || res=FAIL
		unload || res=FAIL
	done
done
record TC17 $res "dung lượng buffer = tham số capacity, giá trị biên"

# ---------------------------------------------------------------- TC20: lỗi khi nạp
echo "[TC20] lỗi giữa chừng trong init (fail_at=1..8): insmod thất bại, không để lại gì"
res=PASS
unload || res=FAIL
for n in 1 2 3 4 5 6 7 8; do
	if insmod "$KO" fail_at=$n 2>/dev/null; then
		echo "    FAIL: fail_at=$n nhưng insmod thành công"; res=FAIL; unload; continue
	fi
	udevadm settle 2>/dev/null
	LEFT=$(leftovers)
	if ! dmesg | sed -n "/$MARK/,\$p" | grep -q "fail_at=$n: simulating"; then
		echo "    FAIL: fail_at=$n: không thấy dấu vết đường lỗi trong dmesg"; res=FAIL
	elif [ -n "$LEFT" ]; then
		echo "    FAIL: fail_at=$n: còn sót:$LEFT"; res=FAIL
	else
		echo "    ok: fail_at=$n: insmod thất bại, mọi tài nguyên đã tạo được dọn sạch"
	fi
done
if load && ./tests/sbtest TC02 >/dev/null && unload; then
	echo "    ok: sau 8 lần nạp lỗi, nạp bình thường vẫn hoạt động"
else
	echo "    FAIL: không nạp lại được sau các lần lỗi"; res=FAIL
fi
record TC20 $res "lỗi giữa chừng khi nạp module được dọn sạch"

# ---------------------------------------------------------------- TC18: stress
echo "[TC18] stress: 4 luồng ghi + 4 luồng đọc, ${STRESS_SECS}s, trên CẢ HAI thiết bị cùng lúc"
res=PASS
if reload; then
	# timeout bên ngoài: nếu sbstress kẹt ngay trong open()/khi tạo luồng.
	TMO=$((STRESS_SECS + 180))
	timeout $TMO ./tests/sbstress -d /dev/sbpipe0 -w 4 -r 4 -t "$STRESS_SECS" -s 48 > logs/.stress0 2>&1 &
	P0=$!
	timeout $TMO ./tests/sbstress -d /dev/sbpipe1 -w 4 -r 4 -t "$STRESS_SECS" -s 40 > logs/.stress1 2>&1 &
	P1=$!
	wait $P0; R0=$?
	wait $P1; R1=$?
	echo "  --- /dev/sbpipe0 ---"; sed 's/^/    /' logs/.stress0
	echo "  --- /dev/sbpipe1 ---"; sed 's/^/    /' logs/.stress1
	rm -f logs/.stress0 logs/.stress1
	for r in $R0 $R1; do [ "$r" = 124 ] && echo "    FAIL: sbstress quá ${TMO}s, bị dừng"; done
	[ $R0 -eq 0 ] && [ $R1 -eq 0 ] || res=FAIL
else
	echo "    FAIL: không nạp được module"; res=FAIL
fi
record TC18 $res "stress 4W/4R ${STRESS_SECS}s, dữ liệu tự kiểm chứng"

# ---------------------------------------------------------------- TC19: dmesg
echo "[TC19] dmesg toàn bộ phiên test không có oops/BUG/WARNING; gỡ module sạch cuối phiên"
res=PASS
if unload; then
	LEFT=$(leftovers)
	if [ -n "$LEFT" ]; then echo "    FAIL: sau rmmod cuối phiên còn sót:$LEFT"; res=FAIL; fi
else
	echo "    FAIL: không gỡ được module cuối phiên"; res=FAIL
fi
kernel_log > "$DMESG_LOG" || { echo "    FAIL: mất dmesg"; res=FAIL; }
BAD=$(kernel_errors < "$DMESG_LOG") || res=FAIL
echo "    hrtimer: $(grep -Ec "$TIMER_RE" "$DMESG_LOG") dòng mức 4, ngoại lệ QEMU=$TIMER_ENV"
KLINES=$(wc -l < "$DMESG_LOG")
echo "    các dòng mức warn trở lên (để xem lại bằng tay):"
grep -E '^<[0-4]>' "$DMESG_LOG" | sed 's/^/      /'
if [ -z "$BAD" ]; then
	echo "    ok: không có dòng nào khớp mẫu lỗi ($(wc -l < "$DMESG_LOG") dòng kernel log)"
else
	echo "$BAD" | sed 's/^/    /'; res=FAIL
fi
[ $res = PASS ] && echo "    ok: module đã gỡ, không còn /dev/sbpipe*, /sys/class/sbpipe, /sys/module/sbpipe"
record TC19 $res "dmesg sạch trong suốt phiên test; gỡ module sạch"

# ---------------------------------------------------------------- summary
echo "=================== KẾT QUẢ ==================="
for r in "${RESULTS[@]}"; do echo "  $r"; done
echo "-----------------------------------------------"
echo "  PASS: $PASS   FAIL: $FAIL   SKIP: $SKIP   (bug mode $BUG, stress ${STRESS_SECS}s)"
OFFICIAL=1
[ $((PASS+FAIL+SKIP)) -eq 21 ] || { echo "Thiếu test"; exit 2; }
[ $SKIP -eq 0 ] || { OFFICIAL=0; echo "  không chính thức: có $SKIP test bị bỏ qua"; }
[ "$STRESS_SECS" -ge 60 ] || { OFFICIAL=0; echo "  không chính thức: stress ngắn hơn 60 s"; }
[ "$BUG" = 0 ] || { OFFICIAL=0; echo "  không chính thức: đây là bản driver lỗi cố ý"; }
echo
echo "---- dmesg (từ dấu $MARK) ----"
cat "$DMESG_LOG"
echo
# Không để lại file .ko của bản lỗi cố ý, tránh nạp nhầm về sau.
[ "$BUG" != 0 ] && [ -n "$BUILT" ] && make -C driver clean >/dev/null 2>&1
echo "log: $LOG"
echo "dmesg: $DMESG_LOG"
if [ $FAIL -gt 0 ]; then
	echo "EXIT 1: có test không đạt"; exit 1
elif [ $OFFICIAL = 0 ]; then
	echo "EXIT 3: không test nào hỏng nhưng lần chạy không chính thức"; exit 3
fi
echo "EXIT 0: mọi test đạt, lần chạy chính thức"
exit 0

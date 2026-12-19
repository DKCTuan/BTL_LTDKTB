# sbpipe

Driver thiết bị ký tự cho bài tập lớn môn Lập trình điều khiển thiết bị, học kỳ I năm học 2026–2027.

Hai thiết bị `/dev/sbpipe0` và `/dev/sbpipe1` hoạt động độc lập. Mỗi thiết bị có bộ đệm vòng, mutex và hai hàng đợi. Dữ liệu được đọc theo thứ tự ghi. Với yêu cầu ghi tối đa 64 byte, driver chờ đủ chỗ cho cả khối.

Bản chuẩn đạt **21/21** ca trên QEMU ARM64 với 4 CPU và Linux 5.15.163-dbg. Hai bản cố ý gây lỗi lần lượt trượt 2 và 8 ca. Xem [log từng phiên](logs/README.md).

## Đối chiếu mã nguồn với log

Thẻ [qemu-arm64-20261219](https://github.com/DKCTuan/BTL_LTDKTB/tree/qemu-arm64-20261219) giữ đúng mã nguồn của ba lần chạy. Sau đó chỉ có chú thích và README được chỉnh lại. Khi đối chiếu SHA-256, dùng tệp tại thẻ này vì cả phần chú thích cũng được tính vào mã băm.

```bash
git diff qemu-arm64-20261219 HEAD -- driver tests run_tests.sh qemu-arm64
```

## Cấu trúc thư mục

```
driver/sbpipe.c           mã nguồn driver
driver/Makefile           make | make BUG=1 | make BUG=2
tests/sbtest.c            test chức năng TC02–TC15, TC17 (C, fork + poll)
tests/sbstress.c          TC18: stress 4 luồng ghi + 4 luồng đọc (pthreads)
run_tests.sh              chạy TC00–TC20, thu log và trả mã thoát
qemu-arm64/               dựng và chạy môi trường QEMU ARM64 (xem bên dưới)
logs/                     kết quả, dmesg, console và manifest
```

## QEMU ARM64

Build ở WSL/Ubuntu (không cần sudo), chạy bằng QEMU trên Windows.
Cần: `gcc-aarch64-linux-gnu`, `make`, `flex`, `bison`, `bc`, `libssl-dev`,
`libelf-dev`, `fakeroot`, `e2fsprogs` trong WSL; QEMU cho Windows ở
`C:\Program Files\qemu`. Kernel, rootfs và payload nằm trong `~/sbpipe-arm64` của WSL. Log bằng chứng được lưu ở `logs/` trong project.

**1. Dựng môi trường (một lần):**

Cần mã nguồn kernel 5.15.163: dùng cây của bài lab (`~/linux-5.15.163`), hoặc tải về:

```bash
git clone --depth 1 --branch v5.15.163 \
  https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git ~/linux-5.15.163
```

```bash
bash qemu-arm64/build-kernel.sh   # kernel 5.15.163-dbg từ ~/linux-5.15.163, khoảng 15 phút
bash qemu-arm64/make-rootfs.sh    # rootfs Ubuntu 24.04 arm64 tối giản, tải ~16 MB
```

Cả ba bước dùng chung thư mục làm việc có dấu `.sbpipe-arm64`. Lần đầu,
`build-kernel.sh` khởi tạo dấu này trước khi sao chép kernel. Nếu thư mục có
dữ liệu khác mà chưa có dấu, chọn thư mục chuyên dụng mới. Với đường dẫn
tùy chỉnh dùng lần lượt `build-kernel.sh SRC W/linux`, `make-rootfs.sh W` và
`pack.sh W/linux W`. Dùng đường dẫn tuyệt đối, không có khoảng trắng cho W.
Khi đã có W/linux/Makefile, script dùng lại bản sao kernel và in thông báo.
`pack.sh` ghi vào manifest: SHA-256 của kernel Image, `.config`, rootfs, commit nguồn
kernel, phiên bản QEMU; danh sách gói rootfs nằm ở `logs/rootfs-packages.txt`.

**2. Build driver + test cho ARM64 và đóng gói** (chạy lại mỗi khi sửa mã nguồn):

```bash
bash qemu-arm64/pack.sh           # sbpipe.ko, sbpipe_bug1.ko, sbpipe_bug2.ko, test tĩnh
                                  # log biên dịch -> logs/build_arm64_*.log (TC00)
```

**3. Chạy** (PowerShell, trong thư mục project):

```powershell
powershell -ExecutionPolicy Bypass -File qemu-arm64\boot.ps1
```

Guest khởi động thẳng vào shell root ở `/root/sbpipe` (đã có sẵn project). Trong guest:

```bash
./run_tests.sh --ko driver/sbpipe.ko                  # bản đúng
./run_tests.sh --ko driver/sbpipe_bug1.ko --bug 1     # bản lỗi: bỏ lock
./run_tests.sh --ko driver/sbpipe_bug2.ko --bug 2     # bản lỗi: ngủ khi giữ lock
exit                                                  # lưu logs/ về đĩa payload, tắt máy
```

Chỉ chạy hai bản cố ý lỗi trong guest cô lập. Dùng các lệnh sau trong PowerShell
để chạy tuần tự. Mỗi bản có thời lượng stress cấu hình 60 giây. Bài kiểm tra
có thể kết thúc sớm khi phát hiện dữ liệu hỏng.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File qemu-arm64\boot.ps1 -Auto 1
powershell -NoProfile -ExecutionPolicy Bypass -File qemu-arm64\boot.ps1 -Auto 2
powershell -NoProfile -ExecutionPolicy Bypass -File qemu-arm64\boot.ps1 -Auto 0
```

Kiểm tra `$LASTEXITCODE` sau từng lệnh. Hai bản lỗi dự kiến trả 1. Bản đúng
phải trả 0. Mỗi lần tự động lưu console riêng trong `logs/serial_*.log` và
trả mã của guest sau khi guest ghi payload thành công. Nếu thiếu trạng thái
hoặc QEMU treo quá thời lượng stress cộng 2.400 giây, mã trả về là 2.
Không mở đồng thời hai máy ảo ghi vào cùng một payload. Nếu cần chạy song
song, dùng các bản sao độc lập của kernel Image, rootfs và payload với `-Dir` lựa chọn thư mục tương ứng.

Mã thoát của `run_tests.sh`: **0** = mọi test đạt và lần chạy chính thức (không bỏ
qua test nào, stress ≥ 60 s, bản driver đúng); **1** = có test không đạt; **2** =
không chạy được; **3** = không test nào hỏng nhưng lần chạy không chính thức.

**4. Thu log trong WSL**

```bash
bash qemu-arm64/pull-logs.sh      # lấy kết quả và giải mã stack BUG=2
# Muốn trả mã guest mới nhất thay vì chỉ thu log:
bash qemu-arm64/pull-logs.sh ~/sbpipe-arm64 ~/sbpipe-arm64/linux --status
```

Lấy log trước khi build lại để `scripts/faddr2line` dùng đúng binary.
Mỗi lần chạy tạo `result_*_bugN.txt` kèm tên log. Khi kéo log, script tổng hợp
`run_results.txt`, từ chối thay log cùng tên khác nội dung. `stack_bug2_*.log`
lưu stack thật trong TC07, `lines_stack_bug2_*.log` là kết quả giải mã nếu
đúng SHA-256 và đã tìm thấy cả hai địa chỉ.

Ghi chú: guest không có gcc, nên `run_tests.sh --ko` không biên dịch. `pack.sh` ghi
`manifest.txt` (SHA-256 mã nguồn, tên log biên dịch, môi trường) và `manifest.sha256`
(SHA-256 của module, chương trình test và log biên dịch). Trong guest, `run_tests.sh`
chỉ chạy khi mã nguồn, module, test và log biên dịch đều khớp manifest **và** file
`--ko` đúng là module của chế độ `--bug` đang chạy; nếu không, script dừng trước khi
nạp module (mã thoát 2). QEMU giả lập ARM64 trên CPU x86
nên chậm hơn máy thật, nhưng 4 CPU ảo vẫn chạy song song thật (MTTCG).

## Ubuntu x86-64

```bash
sudo apt install build-essential linux-headers-$(uname -r)
make                                       # driver/sbpipe.ko + tests/sbtest + tests/sbstress
sudo insmod driver/sbpipe.ko capacity=8192 # capacity mặc định 4096, cho phép 64..1048576
sudo rmmod sbpipe
sudo ./run_tests.sh                        # tự biên dịch và chạy TC00–TC20
```

Máy ảo cần ít nhất 2 CPU và quyền đọc `/proc/PID/syscall`. Bước đóng gói tự thiết lập quyền chạy trong guest. Nếu bật Secure Boot, kernel sẽ từ chối module chưa ký.
Đường dẫn project không được có dấu cách (Kbuild không hỗ trợ).

## Thử nhanh bằng tay

```bash
exec 3>/dev/sbpipe0          # giữ một writer mở trước, để reader không nhận EOF ngay
cat /dev/sbpipe0 3>&- &      # reader; "3>&-": cat không được giữ fd ghi số 3
reader=$!
echo hello >&3               # reader in ra "hello"
exec 3>&-                    # đóng writer cuối cùng: cat nhận EOF và kết thúc
wait "$reader"
```

Kiểm thử đường lỗi khi nạp: `insmod driver/sbpipe.ko fail_at=N` (N = 1..8) làm init
thất bại ở bước thứ N; sau đó không được còn `/dev/sbpipe*`, `/sys/class/sbpipe`
hay dòng `sbpipe` trong `/proc/devices` (TC20 kiểm tra cả 8 bước).

Chạy riêng một test (module phải đang được nạp):

```bash
./tests/sbtest list
./tests/sbtest TC04 TC11
./tests/sbstress -d /dev/sbpipe0 -w 4 -r 4 -t 60
```

## Kiểm thử hai bản lỗi

| Bản driver | Test không đạt |
|---|---|
| `BUG=1`: bỏ lock trong read/write | TC09, TC18 (bản ghi mất khung, sai số thứ tự, bị đọc hai lần, hỏng) |
| `BUG=2`: write() ngủ khi giữ mutex | TC07, TC08, TC09, TC11, TC15, TC17 (TC08 ở capacity 64): deadlock, test quá thời hạn. TC19 (cảnh báo hung task) và TC18 (khi không đủ chỗ cho cả bản ghi) phụ thuộc lịch chạy |

### Tái hiện lỗi giữ mutex trong BUG=2

Trong guest (`boot.ps1`, shell tương tác):

```bash
insmod driver/sbpipe_bug2.ko
exec 5<>/dev/sbpipe0                       # giữ một fd đọc + ghi
head -c 4096 /dev/zero > /dev/sbpipe0      # làm đầy buffer
printf x >&5 & W=$!                        # writer: ngủ vì đầy, vẫn giữ mutex
while [ "$(cat /proc/$W/wchan)" != sbpipe_write ]; do kill -0 "$W" || break; sleep 0.1; done
head -c 1 <&5 & R=$!                       # reader: kẹt khi lấy mutex
sleep 2; cat /proc/$W/stack; echo; cat /proc/$R/stack
```

Trên máy host, đổi `hàm+offset` ở dòng `sbpipe_write+...`, `sbpipe_read+...` (ARM64 có thêm dòng `__switch_to` ở đầu) ra dòng mã nguồn:

```bash
cd ~/sbpipe-arm64 && CROSS_COMPILE=aarch64-linux-gnu- \
  linux/scripts/faddr2line build/sbpipe/driver/sbpipe_bug2.ko sbpipe_write+0x... sbpipe_read+0x...
```

## Đọc kết quả

- TC08 kiểm tra đủ 30 byte trống bằng một writer nonblocking thứ hai. `POLLOUT` chỉ bảo đảm còn ít nhất một byte trống.
- TC13 dùng `poll(..., -1)` trong tiến trình con. Tiến trình cha áp hạn 5 giây sau khi kích hoạt sự kiện, tránh PASS do poll tự kiểm tra lại khi hết hạn.
- TC15 kiểm tra thêm hai writer cần 1 và 64 byte. TC17 kiểm tra cả 65, 127, 4095 và 4097 byte.
- TC19 lưu `dmesg --raw` từ mốc trong `/dev/kmsg`. Kiểm tra cả mẫu lỗi và priority kernel 0–4, tách thông báo taint do nạp module ngoài cây và ba thông báo capacity sai của TC17. Riêng guest ARM64, mặc định tách thêm đúng dòng mức 4 `hrtimer: interrupt took <số> ns` để đếm riêng. Để tính cả dòng này là lỗi, chạy `SBPIPE_STRICT=1 ./run_tests.sh --ko driver/sbpipe.ko` trong guest tương tác. Chúng vẫn được lưu trong log. Mất mốc hoặc không đọc được priority làm test thất bại.
- TC20 kiểm tra các dấu vết đăng ký bên ngoài, sau đó nạp lại module. Test này không tự chứng minh không có rò rỉ reference nội bộ.
- Bản BUG=1 bỏ lock dùng bộ nhớ được khởi tạo về 0. Chỉ dùng bản lỗi trong guest QEMU của project. Không nạp bản lỗi trên máy làm việc.

## Danh sách test

| ID   | Kiểm tra |
|------|----------|
| TC00 | biên dịch không cảnh báo |
| TC01 | nạp module, `/dev/sbpipe0`, `/dev/sbpipe1` tạo tự động, major động |
| TC02 | `lseek()`/`pread()` → `ESPIPE` |
| TC03 | `read()` có dữ liệu: tối đa số byte yêu cầu, FIFO, xóa byte đã đọc, vòng ring; read/write 0 byte |
| TC04 | `read()` rỗng, còn writer → ngủ đến khi có dữ liệu |
| TC05 | `read()` rỗng, không còn writer → 0; nhiều writer và fd `dup()`: EOF chỉ khi writer cuối đóng |
| TC06 | `write()` còn chỗ → ghi tối đa, trả số byte |
| TC07 | `write()` đầy → ngủ đến khi có chỗ |
| TC08 | `write()` ≤ 64 byte nguyên tử (tất định) |
| TC09 | `write()` ≤ 64 byte không bị trộn, không mất/lặp, đúng thứ tự (8 tiến trình, có số thứ tự) |
| TC10 | `O_NONBLOCK` → `EAGAIN` |
| TC11 | tín hiệu khi đang ngủ → `-ERESTARTSYS` (EINTR / tự khởi động lại với SA_RESTART) |
| TC12 | con trỏ user không hợp lệ (1, NULL, vắt qua trang, lỗi ở đoạn chép thứ hai khi vòng ring) → `EFAULT`, buffer không đổi |
| TC13 | `poll()` báo POLLIN/POLLOUT/POLLHUP đúng; poll đang chờ được đánh thức (kể cả khi writer cuối đóng) |
| TC14 | hai thiết bị độc lập |
| TC15 | không ngủ khi giữ lock mà phía đánh thức cần |
| TC16 | `rmmod` bị từ chối khi còn file mở; gỡ sạch sau khi đóng; 10 vòng nạp/gỡ |
| TC17 | dung lượng = tham số `capacity`; 10, 63, 1048577 bị từ chối; chạy test chức năng ở 64 và 1048576 |
| TC18 | stress 4W/4R ≥ 60 s trên cả hai thiết bị, dữ liệu tự kiểm chứng |
| TC19 | dmesg không có oops/BUG/WARNING trong cả phiên test |
| TC20 | init lỗi giữa chừng (`fail_at=1..8`), kiểm tra các đăng ký còn sót và khả năng nạp lại |

## Kết quả trên QEMU ARM64

BUG=0 đạt **21/21**, mã thoát 0. Trong phiên này không có dòng `hrtimer: interrupt took`, nên kết quả giữ nguyên khi đối chiếu với tiêu chí nghiêm ngặt. Hai bản lỗi cố ý phải trả mã 1.

Ba bản dùng cùng [manifest](logs/manifest_20261219_191828.log) và [log biên dịch](logs/build_arm64_20261219_191828.log). Mỗi guest ARM64 có 4 CPU và bản sao đĩa riêng. Giờ trong tên log guest là UTC. Tên log build và serial dùng giờ máy Windows (UTC+7).

| Bản | Kết quả và mã thoát | Log và kernel |
|---|---|---|
| BUG=0 | 21/21 đạt, exit=0 | [test](logs/test_20261219_122200_bug0.log) · [dmesg](logs/dmesg_20261219_122200_bug0.log) |
| BUG=1 | 19/21 đạt, exit=1 | [test](logs/test_20261219_122203_bug1.log) · [dmesg](logs/dmesg_20261219_122203_bug1.log) |
| BUG=2 | 13/21 đạt, exit=1 | [test](logs/test_20261219_122200_bug2.log) · [dmesg](logs/dmesg_20261219_122200_bug2.log) |

Xem [chỉ mục theo phiên](logs/README.md), [stack TC07](logs/stack_bug2_20261219_122200.log) và [địa chỉ đã giải mã](logs/lines_stack_bug2_20261219_122200.log).

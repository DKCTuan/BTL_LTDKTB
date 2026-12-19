# Kiểm thử sbpipe trên QEMU ARM64

Ba phiên chạy từ commit [ca9640f](https://github.com/DKCTuan/BTL_LTDKTB/commit/ca9640f28c9d8139a4495e6137c19b79d5b11294). Mỗi phiên dùng một máy ảo 4 CPU, 2 GiB RAM, kernel 5.15.163-dbg và đĩa dữ liệu khôi phục từ cùng một bản gốc. Thời gian stress đặt ở 60 giây. Chương trình có thể dừng sớm khi phát hiện lỗi.

[Manifest](manifest_20261219_225639.log) · [Log biên dịch](build_arm64_20261219_225639.log) · [Các gói rootfs](rootfs-packages.txt)

| Phiên | Đạt | Ca không đạt | Mã thoát | Kiểm thử | Kernel | Console |
|---|---|---|---|---|---|---|
| BUG=0 | 21/21 | Không có | [0](result_20261219_163417_bug0.txt) | [test](test_20261219_163417_bug0.log) | [dmesg](dmesg_20261219_163417_bug0.log) | [serial](serial_20261219_233208_388_bug0.log) |
| BUG=1 | 19/21 | TC09, TC18 | [1](result_20261219_155905_bug1.txt) | [test](test_20261219_155905_bug1.log) | [dmesg](dmesg_20261219_155905_bug1.log) | [serial](serial_20261219_225706_978_bug1.log) |
| BUG=2 | 14/21 | TC07, TC08, TC09, TC11, TC15, TC17, TC19 | [1](result_20261219_161046_bug2.txt) | [test](test_20261219_161046_bug2.log) | [dmesg](dmesg_20261219_161046_bug2.log) | [serial](serial_20261219_230835_638_bug2.log) |

## Cách đọc log

Các dòng `==> TCxx` cho biết kết quả sau khi kiểm tra nhật ký kernel. Tên tệp test, dmesg và result dùng giờ UTC trong máy ảo. Tên tệp serial và log biên dịch dùng UTC+7.

Mỗi phiên có một tệp `result_*` kèm tên log. Trong [run_results.txt](run_results.txt), thời điểm script kiểm thử trả về và thời điểm guest ghi kết quả có thể lệch nhau một giây. Hai dòng cùng bản và cùng mã thoát ở hai thời điểm đó thuộc cùng một lượt chạy.

Ở TC07 của BUG=2, [ngăn xếp](stack_bug2_20261219_161046.log) và [kết quả faddr2line](lines_stack_bug2_20261219_161046.log) cho thấy bên ghi chờ ở dòng 240 khi vẫn giữ mutex mà bên đọc cần ở dòng 171.

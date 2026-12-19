# Chỉ mục log kiểm thử ARM64

Lấy tên tệp `test_*` làm khóa cho một lần chạy. Cùng một hàng dùng cùng mốc UTC của guest cho `test_*`, `dmesg_*` và `result_*`. Tên console và bản build dùng giờ Windows (UTC+7). Các bản có module lỗi cố ý được đánh dấu BUG=1 và BUG=2.

[Manifest dùng cho bảng](manifest_20261219_191828.log) · [Log biên dịch](build_arm64_20261219_191828.log) · [Các gói rootfs](rootfs-packages.txt)

| Phiên | Đạt / tổng | Không đạt | Test | Kernel | Mã thoát | Console |
|---|---|---|---|---|---|---|
| BUG=0 | 21/21 | Không có | [test](test_20261219_122200_bug0.log) | [dmesg](dmesg_20261219_122200_bug0.log) | [0](result_20261219_122200_bug0.txt) | [serial](serial_20261219_191858_406_bug0.log) |
| BUG=1 | 19/21 | TC09, TC18 | [test](test_20261219_122203_bug1.log) | [dmesg](dmesg_20261219_122203_bug1.log) | [1](result_20261219_122203_bug1.txt) | [serial](serial_20261219_191858_405_bug1.log) |
| BUG=2 | 13/21 | TC07, TC08, TC09, TC11, TC15, TC17, TC18, TC19 | [test](test_20261219_122200_bug2.log) | [dmesg](dmesg_20261219_122200_bug2.log) | [1](result_20261219_122200_bug2.txt) | [serial](serial_20261219_191858_404_bug2.log) |

Stack TC07 của BUG=2 được [ghi trực tiếp trong guest](stack_bug2_20261219_122200.log). Có thể đối chiếu dòng 171 và 240 trong [kết quả faddr2line](lines_stack_bug2_20261219_122200.log). Chỉ đọc stack này cùng module BUG=2 trong manifest nêu trên.

## Tiêu chí

BUG=0 đạt **21/21**, mã thoát 0. Trong phiên này không có dòng `hrtimer: interrupt took`, nên kết quả giữ nguyên khi đối chiếu với tiêu chí nghiêm ngặt. Hai bản lỗi cố ý phải trả mã 1.

Các dòng `==> TCxx` là kết quả sau khi kiểm tra kernel. Mỗi lượt có một tệp `result_*`. Bảng trên liên kết cả console của host và tệp nguyên văn từ guest.

# Biên dịch: make            (bản đúng)
#            make BUG=1      (bản lỗi cố ý: bỏ lock)
#            make BUG=2      (bản lỗi cố ý: ngủ khi giữ lock)
# Đổi BUG thì chạy "make clean" trước.
obj-m := sbpipe.o

BUG ?= 0
ccflags-y := -DSBPIPE_BUG=$(BUG)

KDIR ?= /lib/modules/$(shell uname -r)/build

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean

.PHONY: all clean

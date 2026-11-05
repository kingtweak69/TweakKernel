# From the TweakLinux root: make -f native/Makefile native
# TweakKernel headers are the authoritative ABI 2 contract.
TWEAKKERNEL ?= ../TweakKernel
CC := clang
LD := ld.lld
OUT := build/native
CFLAGS := -target x86_64-unknown-none -std=c11 -ffreestanding -O2 \
  -fno-builtin -fno-stack-protector -fno-omit-frame-pointer \
  -fno-unwind-tables -fno-asynchronous-unwind-tables -fno-pic -mno-red-zone \
  -Wall -Wextra -Werror -I$(TWEAKKERNEL)/include -Inative
.PHONY: native native-check
native: $(OUT)/tlrun-tk.tk $(OUT)/hello-linux.elf $(OUT)/read-file-linux.elf $(OUT)/mmap-stat-linux.elf
$(OUT):
	mkdir -p $(OUT)
$(OUT)/tlrun_tk.o: native/tlrun_tk.c native/decode_native.h native/native_files.h native/native_vm.h | $(OUT)
	$(CC) $(CFLAGS) -c -o $@ $<
$(OUT)/decode.o: src/decode.c native/decode_native.h | $(OUT)
	$(CC) $(CFLAGS) -DTL_NATIVE -c -o $@ $<
$(OUT)/enter.o: native/enter.S | $(OUT)
	$(CC) $(CFLAGS) -c -o $@ $<
$(OUT)/tlrun-tk.tk: $(OUT)/tlrun_tk.o $(OUT)/decode.o $(OUT)/enter.o native/link.ld
	$(LD) -m elf_x86_64 -nostdlib -z max-page-size=4096 -T native/link.ld -o $@ $(OUT)/tlrun_tk.o $(OUT)/decode.o $(OUT)/enter.o
$(OUT)/hello_linux.o: native/hello_linux.S | $(OUT)
	$(CC) -target x86_64-unknown-none -c -o $@ $<
$(OUT)/hello-linux.elf: $(OUT)/hello_linux.o native/guest.ld
	$(LD) -m elf_x86_64 -nostdlib -z max-page-size=4096 -T native/guest.ld -o $@ $(OUT)/hello_linux.o
$(OUT)/read_file_linux.o: native/read_file_linux.S | $(OUT)
	$(CC) -target x86_64-unknown-none -c -o $@ $<
$(OUT)/read-file-linux.elf: $(OUT)/read_file_linux.o native/guest.ld
	$(LD) -m elf_x86_64 -nostdlib -z max-page-size=4096 -T native/guest.ld -o $@ $(OUT)/read_file_linux.o
$(OUT)/mmap_stat_linux.o: native/mmap_stat_linux.S | $(OUT)
	$(CC) -target x86_64-unknown-none -c -o $@ $<
$(OUT)/mmap-stat-linux.elf: $(OUT)/mmap_stat_linux.o native/guest.ld
	$(LD) -m elf_x86_64 -nostdlib -z max-page-size=4096 -T native/guest.ld -o $@ $(OUT)/mmap_stat_linux.o
native-check: native
	readelf -h -l $(OUT)/tlrun-tk.tk
	readelf -h -l $(OUT)/hello-linux.elf
	readelf -h -l $(OUT)/read-file-linux.elf
	readelf -h -l $(OUT)/mmap-stat-linux.elf
	! readelf -l $(OUT)/tlrun-tk.tk | grep -Eq '(INTERP|DYNAMIC)'
	! nm -u $(OUT)/tlrun-tk.tk | grep -q .

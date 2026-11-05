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
native: $(OUT)/tlrun-tk.tk $(OUT)/hello-linux.elf $(OUT)/read-file-linux.elf $(OUT)/mmap-stat-linux.elf $(OUT)/dyn-hello-linux.elf $(OUT)/ld-tweaklinux.so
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
$(OUT)/dyn_hello_linux.o: native/dyn_hello_linux.S | $(OUT)
	$(CC) -target x86_64-unknown-none -c -o $@ $<
$(OUT)/dyn-hello-linux.elf: $(OUT)/dyn_hello_linux.o native/guest_interp.ld
	$(LD) -m elf_x86_64 -nostdlib -z max-page-size=4096 -T native/guest_interp.ld -o $@ $(OUT)/dyn_hello_linux.o
$(OUT)/ld_tweaklinux.o: native/ld_tweaklinux.S | $(OUT)
	$(CC) -target x86_64-unknown-none -c -o $@ $<
$(OUT)/ld-tweaklinux.so: $(OUT)/ld_tweaklinux.o native/interp.ld
	$(LD) -m elf_x86_64 -shared -nostdlib -z max-page-size=4096 -T native/interp.ld -o $@ $(OUT)/ld_tweaklinux.o
native-check: native
	readelf -h -l $(OUT)/tlrun-tk.tk
	readelf -h -l $(OUT)/hello-linux.elf
	readelf -h -l $(OUT)/read-file-linux.elf
	readelf -h -l $(OUT)/mmap-stat-linux.elf
	readelf -h -l $(OUT)/dyn-hello-linux.elf
	readelf -h -l $(OUT)/ld-tweaklinux.so
	readelf -h $(OUT)/ld-tweaklinux.so | grep 'DYN (Shared object file)'
	readelf -l $(OUT)/dyn-hello-linux.elf | grep INTERP
	! readelf -r $(OUT)/ld-tweaklinux.so | grep -E '^0+[0-9a-fA-F]+[[:space:]]'
	! readelf -l $(OUT)/tlrun-tk.tk | grep -Eq '(INTERP|DYNAMIC)'
	! nm -u $(OUT)/tlrun-tk.tk | grep -q .

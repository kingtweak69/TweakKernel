# TweakKernel M0
#   make        build the UEFI disk image
#   make test   host-side unit tests
#   make qemu   boot under QEMU and check the serial proof
#   make check  unit tests plus QEMU acceptance

ROOT := $(abspath .)
BUILD := $(ROOT)/build
CC := gcc
LD := ld
OBJCOPY := objcopy
PYTHON := python3

KERNEL_CFLAGS := -std=c11 -ffreestanding -fno-stack-protector -fno-pic -fno-pie \
	-mno-red-zone -mgeneral-regs-only -mcmodel=kernel -m64 \
	-fno-omit-frame-pointer -fno-asynchronous-unwind-tables -fno-builtin \
	-Wall -Wextra -Werror -Wno-unused-function \
	-I$(ROOT)/include -I$(ROOT) -I$(BUILD)
BOOT_CFLAGS := -std=c11 -ffreestanding -fno-stack-protector -fshort-wchar \
	-mno-red-zone -mgeneral-regs-only -m64 -fPIC -fno-asynchronous-unwind-tables \
	-fno-builtin -Wall -Wextra -Werror \
	-I$(ROOT)/include -I$(ROOT) -I$(ROOT)/boot/uefi
HOST_CFLAGS := -std=c11 -Wall -Wextra -Werror -fno-builtin -I$(ROOT)/include -I$(ROOT) -I$(BUILD)

KERNEL_SRCS := \
	kernel/core/kmain.c \
	kernel/core/string.c \
	kernel/core/compiler_rt.c \
	kernel/core/printf.c \
	kernel/core/fbcon.c \
	kernel/core/panic.c \
	kernel/core/pmm.c \
	kernel/core/vmm.c \
	kernel/core/heap.c \
	kernel/core/timer.c \
	kernel/core/task.c \
	kernel/core/handle.c \
	kernel/core/port.c \
	kernel/core/sched.c \
	kernel/core/userva.c \
	kernel/core/usercopy.c \
	kernel/core/userelf.c \
	kernel/core/process.c \
	kernel/core/kobject.c \
	kernel/core/namespace.c \
	kernel/core/io.c \
	kernel/core/vm.c \
	kernel/core/syscall.c \
	kernel/core/accept.c \
	kernel/core/pe.c \
	kernel/core/fat.c \
	kernel/core/part.c \
	kernel/core/volume.c \
	kernel/core/image.c \
	kernel/core/elfexe.c \
	kernel/core/pipe.c \
	kernel/core/input.c \
	kernel/core/hid.c \
	kernel/core/usbstor.c \
	kernel/core/ventoy.c \
	kernel/core/vtoydev.c \
	kernel/core/display.c \
	kernel/core/pcidev.c \
	kernel/core/native.c \
	kernel/core/tfs.c \
	kernel/core/tfs_cache.c \
	kernel/core/clock.c \
	kernel/core/kupdate.c \
	kernel/platform/uefi/memmap.c \
	kernel/platform/pc/uart.c \
	kernel/platform/pc/pic.c \
	kernel/platform/pc/pit.c \
	kernel/platform/pc/pci.c \
	kernel/platform/pc/ps2.c \
	kernel/platform/pc/ps2_set1.c \
	kernel/platform/pc/rtc.c \
	kernel/drivers/nvme.c \
	kernel/drivers/virtio.c \
	kernel/drivers/xhci.c \
	kernel/drivers/uhci.c \
	kernel/drivers/gpu.c \
	kernel/core/amdip.c \
	kernel/arch/x86_64/cpu.c \
	kernel/arch/x86_64/va.c \
	kernel/arch/x86_64/paging.c \
	kernel/arch/x86_64/gdt.c \
	kernel/arch/x86_64/idt.c \
	kernel/arch/x86_64/stack.c \
	kernel/arch/x86_64/fpu.c \
	kernel/arch/x86_64/fpustate.c

KERNEL_ASM := kernel/arch/x86_64/boot.S kernel/arch/x86_64/context.S kernel/arch/x86_64/syscall.S
BOOT_SRCS := boot/uefi/boot.c boot/uefi/reloc.c boot/uefi/elf.c kernel/core/ventoy.c \
	kernel/core/string.c kernel/core/compiler_rt.c kernel/platform/uefi/memmap.c

KERNEL_OBJS := $(patsubst %.c,$(BUILD)/kernel/%.o,$(KERNEL_SRCS)) \
	$(patsubst %.S,$(BUILD)/kernel/%.o,$(KERNEL_ASM)) \
	$(BUILD)/kernel/isr.o \
	$(BUILD)/kernel/user_blobs.o
BOOT_OBJS := $(patsubst %.c,$(BUILD)/boot/%.o,$(BOOT_SRCS))

.PHONY: all test qemu check clean

all: $(BUILD)/disk.img $(BUILD)/data.img $(BUILD)/tweakos-usb.img

$(BUILD)/tweak_build.h: | $(BUILD)
	@id=$$(git -C $(ROOT) rev-parse --short HEAD 2>/dev/null || echo nogit); \
	date=$$(date -u +%Y-%m-%dT%H:%M:%SZ); \
	printf '#define TWEAK_BUILD_ID "%s"\n#define TWEAK_BUILD_DATE "%s"\n' "$$id" "$$date" > $@

$(BUILD)/isr.S $(BUILD)/isr_table.h: scripts/gen_isr.py | $(BUILD)
	$(PYTHON) $(ROOT)/scripts/gen_isr.py

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/kernel/%.o: %.c $(BUILD)/tweak_build.h $(BUILD)/isr_table.h $(wildcard $(ROOT)/include/tweak/*.h) \
		$(wildcard $(ROOT)/kernel/drivers/*.h) $(wildcard $(ROOT)/kernel/platform/pc/*.h)
	@mkdir -p $(dir $@)
	$(CC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD)/kernel/%.o: %.S
	@mkdir -p $(dir $@)
	$(CC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD)/kernel/isr.o: $(BUILD)/isr.S
	$(CC) $(KERNEL_CFLAGS) -c $< -o $@

USER_CFLAGS := -std=c11 -ffreestanding -fno-stack-protector -mno-red-zone \
	-mgeneral-regs-only -m64 -fno-pic -fno-pie -fno-builtin \
	-fno-asynchronous-unwind-tables -Wall -Wextra -Werror -O2 -I$(ROOT)/user
USER_LDFLAGS := -nostdlib -static -no-pie -Wl,-z,max-page-size=0x1000 -Wl,--build-id=none \
	-T $(ROOT)/user/user.ld

$(BUILD)/user/%.elf: user/%.c user/start.S user/sys.S user/user.ld user/tweak.h user/m4lib.h user/m5lib.h \
		user/m7lib.h | $(BUILD)
	@mkdir -p $(dir $@)
	$(CC) $(USER_CFLAGS) $(USER_LDFLAGS) -o $@ $(ROOT)/user/start.S $(ROOT)/user/sys.S $<

M3_IMAGES := $(addprefix $(BUILD)/user/,m3parent.elf m3sender.elf m3hold.elf m3ro.elf m3nx.elf m3div.elf m3fp.elf)
M4_IMAGES := $(addprefix $(BUILD)/user/,m4parent.elf m4child.elf m4mt.elf m4exc.elf m4compat.elf)
M5_IMAGES := $(addprefix $(BUILD)/user/,m5main.elf)
M7_IMAGES := $(addprefix $(BUILD)/user/,m7main.elf)

$(BUILD)/user_blobs.c: $(BUILD)/user/init.elf $(BUILD)/user/worker.elf $(BUILD)/user/fault.elf \
		$(BUILD)/user/ud.elf $(BUILD)/user/m2parent.elf $(BUILD)/user/m2child.elf \
		$(BUILD)/user/m2hold.elf $(M3_IMAGES) $(M4_IMAGES) $(M5_IMAGES) $(M7_IMAGES) scripts/embed_user.py
	$(PYTHON) $(ROOT)/scripts/embed_user.py $@ $(BUILD)/user/init.elf $(BUILD)/user/worker.elf \
		$(BUILD)/user/fault.elf $(BUILD)/user/ud.elf $(BUILD)/user/m2parent.elf \
		$(BUILD)/user/m2child.elf $(BUILD)/user/m2hold.elf $(M3_IMAGES) $(M4_IMAGES) $(M5_IMAGES) $(M7_IMAGES)

$(BUILD)/kernel/user_blobs.o: $(BUILD)/user_blobs.c $(BUILD)/tweak_build.h
	@mkdir -p $(dir $@)
	$(CC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD)/kernel.elf: $(KERNEL_OBJS) linker/kernel.ld
	$(LD) -nostdlib -static -z max-page-size=0x1000 -T $(ROOT)/linker/kernel.ld -o $@ $(KERNEL_OBJS)

$(BUILD)/boot/%.o: %.c $(wildcard $(ROOT)/include/tweak/*.h) $(wildcard $(ROOT)/boot/uefi/*.h)
	@mkdir -p $(dir $@)
	$(CC) $(BOOT_CFLAGS) -c $< -o $@

$(BUILD)/boot.so: $(BOOT_OBJS) linker/elf_x86_64_efi.lds
	$(LD) -nostdlib -shared -Bsymbolic -z nocombreloc -T $(ROOT)/linker/elf_x86_64_efi.lds -o $@ $(BOOT_OBJS)

$(BUILD)/BOOTX64.EFI: $(BUILD)/boot.so scripts/elf2efi.sh
	sh $(ROOT)/scripts/elf2efi.sh $(OBJCOPY) $< $@

$(BUILD)/disk.img: $(BUILD)/BOOTX64.EFI $(BUILD)/kernel.elf scripts/mkimage.py
	$(PYTHON) $(ROOT)/scripts/mkimage.py $(BUILD)/BOOTX64.EFI $(BUILD)/kernel.elf $@

# BIOS boot (machines and VPSes without UEFI, such as Contabo's): a boot
# sector for the GPT's protective MBR and a stage 2 that hands the same
# kernel the same TweakHandoff (boot/bios/).
BIOS_CFLAGS := -std=c11 -ffreestanding -fno-stack-protector -fno-pic -fno-pie \
	-mno-red-zone -mgeneral-regs-only -m64 -mcmodel=small -fno-asynchronous-unwind-tables \
	-fno-builtin -Os -Wall -Wextra -Werror -I$(ROOT)/include -I$(ROOT)
BIOS_C := boot/bios/bios.c boot/uefi/elf.c kernel/core/string.c kernel/core/compiler_rt.c
BIOS_OBJS := $(BUILD)/bios/stage2.o $(patsubst %.c,$(BUILD)/bios/%.o,$(BIOS_C))

$(BUILD)/bios/%.o: %.c $(wildcard $(ROOT)/include/tweak/*.h)
	@mkdir -p $(dir $@)
	$(CC) $(BIOS_CFLAGS) -c $< -o $@

$(BUILD)/bios/stage2.o: boot/bios/stage2.S
	@mkdir -p $(dir $@)
	$(CC) -c $< -o $@

$(BUILD)/bios/stage2.elf: $(BIOS_OBJS) boot/bios/stage2.ld
	$(LD) -nostdlib -static -no-pie -T $(ROOT)/boot/bios/stage2.ld -o $@ $(BIOS_OBJS)

$(BUILD)/stage2.bin: $(BUILD)/bios/stage2.elf
	$(OBJCOPY) -O binary $< $@

$(BUILD)/mbr.bin: boot/bios/mbr.S
	@mkdir -p $(BUILD)/bios
	$(CC) -c $< -o $(BUILD)/bios/mbr.o
	$(LD) -Ttext 0x7C00 --oformat binary -e _start -o $@ $(BUILD)/bios/mbr.o
	@test $$(stat -c %s $@) -le 440 || { echo "mbr.bin is over 440 bytes" >&2; exit 1; }

# M7: Windows test images, built by a real Windows toolchain (clang for
# x86_64-pc-windows-msvc, lld-link, llvm-dlltool), and the NVMe data disk.
PE_CC := clang
PE_LINK := lld-link
PE_DLLTOOL := llvm-dlltool
PE_CFLAGS := -ffreestanding -fno-builtin -fno-stack-protector -O2 -Wall -Wextra -Werror
PE_LDFLAGS := /nologo /nodefaultlib /dynamicbase
PE_DIR := $(BUILD)/pe
PE_DEPS := user/pe/tkpe.h | $(BUILD)

$(PE_DIR)/%.obj: user/pe/%.c $(PE_DEPS)
	@mkdir -p $(PE_DIR)
	$(PE_CC) --target=x86_64-pc-windows-msvc $(PE_CFLAGS) -c $< -o $@
$(PE_DIR)/old32.obj: user/pe/old32.c $(PE_DEPS)
	@mkdir -p $(PE_DIR)
	$(PE_CC) --target=i686-pc-windows-msvc $(PE_CFLAGS) -c $< -o $@
$(PE_DIR)/hello.exe: $(PE_DIR)/hello.obj
	$(PE_LINK) $(PE_LDFLAGS) /entry:mainCRTStartup /subsystem:console /out:$@ $<
$(PE_DIR)/kernel32.lib: user/pe/kernel32.def | $(BUILD)
	@mkdir -p $(PE_DIR)
	$(PE_DLLTOOL) -m i386:x86-64 -d $< -l $@
$(PE_DIR)/imports.exe: $(PE_DIR)/imports.obj $(PE_DIR)/kernel32.lib
	$(PE_LINK) $(PE_LDFLAGS) /entry:mainCRTStartup /subsystem:console /out:$@ $^
$(PE_DIR)/tkldr.dll: $(PE_DIR)/tkldr.obj
	$(PE_LINK) $(PE_LDFLAGS) /dll /entry:LdrEntry /out:$@ $<
$(PE_DIR)/old32.exe: $(PE_DIR)/old32.obj
	$(PE_LINK) /nologo /nodefaultlib /machine:x86 /entry:mainCRTStartup /subsystem:console /out:$@ $<

PE_IMAGES := $(PE_DIR)/hello.exe $(PE_DIR)/imports.exe $(PE_DIR)/tkldr.dll $(PE_DIR)/old32.exe

# M8: TweakOS Native userland (native/, Rust no_std for x86_64-unknown-none).
# cargo picks the pinned toolchain from native/rust-toolchain.toml.
CARGO := cargo
NATIVE_BINS := init tsh hello gpu net nc claude audio
# net is built apart: ring (the cryptography under rustls) refuses to
# compile unless cfg says SSE2 is on, because many -none kernels do not save
# SIMD registers. TweakKernel does, and ring's C and assembly (which use SSE)
# check the CPU at run time, so cfg alone is told: the Rust code generation
# keeps the target's soft-float defaults (enabling SSE there miscompiles).
NATIVE_RING_CFG := --config 'target.x86_64-unknown-none.rustflags=["-A","explicit_builtin_cfgs_in_flags","--cfg","target_feature=\"sse\"","--cfg","target_feature=\"sse2\""]'
NATIVE_OUT := $(BUILD)/native
NATIVE_SRCS := $(ROOT)/native/VERSION $(shell find $(ROOT)/native -name '*.rs' -o -name '*.toml' -o -name 'Cargo.lock' | grep -v /target/) \
	kernel/font/font8x8_basic.h
$(NATIVE_OUT)/.built: $(NATIVE_SRCS) | $(BUILD)
	cd $(ROOT)/native && $(CARGO) build --release --locked --target-dir $(BUILD)/native-target --workspace --exclude net
	cd $(ROOT)/native && $(CARGO) build --release --locked --target-dir $(BUILD)/native-target-net -p net $(NATIVE_RING_CFG)
	@mkdir -p $(NATIVE_OUT)
	for b in $(filter-out net,$(NATIVE_BINS)); do cp $(BUILD)/native-target/x86_64-unknown-none/release/$$b $(NATIVE_OUT)/$$b; done
	cp $(BUILD)/native-target-net/x86_64-unknown-none/release/net $(NATIVE_OUT)/net
	touch $@
.PHONY: native
native: $(NATIVE_OUT)/.built

$(BUILD)/data.img: $(PE_IMAGES) $(NATIVE_OUT)/.built scripts/mkdata.py scripts/tweakfs.py
	$(PYTHON) $(ROOT)/scripts/mkdata.py $@ \
		"1:/Games/Tweak Test/Hello World.exe=$(PE_DIR)/hello.exe" \
		"1:/Games/Tweak Test/imports.exe=$(PE_DIR)/imports.exe" \
		"1:/Games/Tweak Test/tkldr.dll=$(PE_DIR)/tkldr.dll" \
		"1:/Games/Legacy/old32.exe=$(PE_DIR)/old32.exe" \
		"3:/TweakOS/System/init=$(NATIVE_OUT)/init" \
		"3:/TweakOS/System/tsh=$(NATIVE_OUT)/tsh" \
		"3:/TweakOS/System/hello=$(NATIVE_OUT)/hello" \
		"3:/TweakOS/System/gpu=$(NATIVE_OUT)/gpu" \
		"3:/TweakOS/System/net=$(NATIVE_OUT)/net" \
		"3:/TweakOS/System/nc=$(NATIVE_OUT)/nc" \
		"3:/TweakOS/System/claude=$(NATIVE_OUT)/claude" \
		"3:/TweakOS/System/audio=$(NATIVE_OUT)/audio" \
		"3:/TweakOS/System/tkldr.dll=$(PE_DIR)/tkldr.dll" \
		"3:/TweakOS/System/version.txt=$(ROOT)/native/VERSION"

# M16: the TweakOS Native USB stick (EFI partition + TweakFS root).
# MediaTek Wi-Fi firmware (redistributable), when scripts/fetch-mediatek-firmware.sh
# has put it in build/firmware/mediatek.
WIFI_FW_ITEMS := $(foreach f,$(wildcard $(BUILD)/firmware/mediatek/*),"TweakOS/Firmware/mediatek/$(notdir $(f))=$(f)")
$(BUILD)/tweakos-usb.img: $(BUILD)/BOOTX64.EFI $(BUILD)/kernel.elf $(BUILD)/mbr.bin $(BUILD)/stage2.bin $(NATIVE_OUT)/.built $(PE_IMAGES) \
		scripts/mkusb.py scripts/mkimage.py scripts/mkdata.py scripts/tweakfs.py
	$(PYTHON) $(ROOT)/scripts/mkusb.py $(BUILD)/BOOTX64.EFI $(BUILD)/kernel.elf $@ \
		"TweakOS/System/init=$(NATIVE_OUT)/init" \
		"TweakOS/System/tsh=$(NATIVE_OUT)/tsh" \
		"TweakOS/System/hello=$(NATIVE_OUT)/hello" \
		"TweakOS/System/gpu=$(NATIVE_OUT)/gpu" \
		"TweakOS/System/net=$(NATIVE_OUT)/net" \
		"TweakOS/System/nc=$(NATIVE_OUT)/nc" \
		"TweakOS/System/claude=$(NATIVE_OUT)/claude" \
		"TweakOS/System/audio=$(NATIVE_OUT)/audio" \
		"TweakOS/System/tkldr.dll=$(PE_DIR)/tkldr.dll" \
		"TweakOS/Share/Licenses/mt76.txt=$(ROOT)/native/mtfw/LICENSE-mt76" \
		"TweakOS/System/version.txt=$(ROOT)/native/VERSION" \
		"Games/Hello World.exe=$(PE_DIR)/hello.exe" \
		$(WIFI_FW_ITEMS)
.PHONY: usb
usb: $(BUILD)/tweakos-usb.img

$(BUILD)/host-tests: tests/test_main.c tests/stubs.c $(wildcard include/tweak/*.h) kernel/core/string.c kernel/core/pmm.c \
		kernel/core/heap.c kernel/platform/uefi/memmap.c boot/uefi/elf.c kernel/arch/x86_64/va.c \
		kernel/core/handle.c kernel/core/port.c kernel/core/sched.c kernel/core/userva.c kernel/core/userelf.c
	$(CC) $(HOST_CFLAGS) -o $@ tests/test_main.c tests/stubs.c kernel/core/string.c \
		kernel/core/pmm.c kernel/core/heap.c kernel/platform/uefi/memmap.c boot/uefi/elf.c \
		kernel/arch/x86_64/va.c kernel/core/handle.c kernel/core/port.c kernel/core/sched.c \
		kernel/core/userva.c kernel/core/userelf.c

test: $(BUILD)/kernel.elf $(BUILD)/host-tests
	$(BUILD)/host-tests $(BUILD)/kernel.elf

qemu: $(BUILD)/disk.img $(BUILD)/data.img $(BUILD)/tweakos-usb.img
	sh $(ROOT)/scripts/qemu.sh

check: test qemu

clean:
	rm -rf $(BUILD)

M3_CORE_SRCS := tests/test_m3.c tests/stubs.c kernel/core/handle.c kernel/core/heap.c \
	kernel/core/port.c kernel/core/userva.c kernel/core/string.c
M3_PAGING_SRCS := tests/test_paging.c tests/stubs.c kernel/arch/x86_64/paging.c \
	kernel/core/usercopy.c kernel/core/userva.c kernel/core/string.c
$(BUILD)/m3-core-tests: $(M3_CORE_SRCS) $(wildcard include/tweak/*.h) | $(BUILD)
	$(CC) $(HOST_CFLAGS) -o $@ $(M3_CORE_SRCS)
$(BUILD)/m3-paging-tests: $(M3_PAGING_SRCS) $(wildcard include/tweak/*.h) | $(BUILD)
	$(CC) $(HOST_CFLAGS) -o $@ $(M3_PAGING_SRCS)
.PHONY: test-m3
test-m3: $(BUILD)/m3-core-tests $(BUILD)/m3-paging-tests
	$(BUILD)/m3-core-tests
	$(BUILD)/m3-paging-tests
test: test-m3

M4_HOST_SRCS := tests/test_m4.c tests/kstubs.c tests/stubs.c kernel/core/process.c kernel/core/syscall.c \
	kernel/core/kobject.c kernel/core/namespace.c kernel/core/io.c kernel/core/vm.c kernel/core/accept.c kernel/core/port.c kernel/core/handle.c \
	kernel/core/pe.c kernel/core/fat.c kernel/core/part.c kernel/core/volume.c kernel/core/image.c kernel/core/elfexe.c \
	kernel/core/pipe.c kernel/core/input.c kernel/core/hid.c kernel/core/usbstor.c kernel/core/ventoy.c kernel/core/display.c kernel/core/pcidev.c kernel/core/native.c \
	kernel/core/tfs.c kernel/core/clock.c kernel/core/kupdate.c \
	kernel/core/heap.c kernel/arch/x86_64/paging.c kernel/core/usercopy.c kernel/core/userva.c \
	kernel/core/userelf.c kernel/core/sched.c kernel/core/string.c kernel/arch/x86_64/fpustate.c \
	$(BUILD)/user_blobs.c
$(BUILD)/m4-host-tests: $(M4_HOST_SRCS) $(wildcard include/tweak/*.h) tests/kstubs.h | $(BUILD)
	$(CC) $(HOST_CFLAGS) -I$(ROOT)/tests -o $@ $(M4_HOST_SRCS)
.PHONY: test-m4
test-m4: $(BUILD)/m4-host-tests
	$(BUILD)/m4-host-tests
test: test-m4

$(BUILD)/timer-host-tests: tests/test_timer.c kernel/core/timer.c include/tweak/timer.h | $(BUILD)
	$(CC) $(HOST_CFLAGS) -o $@ tests/test_timer.c
.PHONY: test-timer
test-timer: $(BUILD)/timer-host-tests
	$(BUILD)/timer-host-tests
test: test-timer

# ASan/UBSan builds of every host binary (same sources, sanitizer flags added).
SAN_FLAGS := -g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined
HOST_MAIN_SRCS := tests/test_main.c tests/stubs.c kernel/core/string.c kernel/core/pmm.c kernel/core/heap.c \
	kernel/platform/uefi/memmap.c boot/uefi/elf.c kernel/arch/x86_64/va.c kernel/core/handle.c kernel/core/port.c \
	kernel/core/sched.c kernel/core/userva.c kernel/core/userelf.c
.PHONY: test-sanitize
test-sanitize: $(BUILD)/kernel.elf $(BUILD)/user_blobs.c
	$(CC) $(HOST_CFLAGS) $(SAN_FLAGS) -o $(BUILD)/san-host-tests $(HOST_MAIN_SRCS)
	$(CC) $(HOST_CFLAGS) $(SAN_FLAGS) -o $(BUILD)/san-m3-core $(M3_CORE_SRCS)
	$(CC) $(HOST_CFLAGS) $(SAN_FLAGS) -o $(BUILD)/san-m3-paging $(M3_PAGING_SRCS)
	$(CC) $(HOST_CFLAGS) $(SAN_FLAGS) -I$(ROOT)/tests -o $(BUILD)/san-m4-host $(M4_HOST_SRCS)
	$(BUILD)/san-host-tests $(BUILD)/kernel.elf | tail -1
	$(BUILD)/san-m3-core
	$(BUILD)/san-m3-paging
	$(BUILD)/san-m4-host

M5_HOST_SRCS := tests/test_m5.c tests/kstubs.c tests/stubs.c kernel/core/process.c kernel/core/syscall.c \
	kernel/core/kobject.c kernel/core/namespace.c kernel/core/io.c kernel/core/vm.c kernel/core/accept.c kernel/core/port.c kernel/core/handle.c \
	kernel/core/pe.c kernel/core/fat.c kernel/core/part.c kernel/core/volume.c kernel/core/image.c kernel/core/elfexe.c \
	kernel/core/pipe.c kernel/core/input.c kernel/core/hid.c kernel/core/usbstor.c kernel/core/ventoy.c kernel/core/display.c kernel/core/pcidev.c kernel/core/native.c \
	kernel/core/tfs.c kernel/core/clock.c kernel/core/kupdate.c \
	kernel/core/heap.c kernel/arch/x86_64/paging.c kernel/core/usercopy.c kernel/core/userva.c \
	kernel/core/userelf.c kernel/core/sched.c kernel/core/string.c kernel/arch/x86_64/fpustate.c \
	$(BUILD)/user_blobs.c
$(BUILD)/m5-host-tests: $(M5_HOST_SRCS) $(wildcard include/tweak/*.h) tests/kstubs.h | $(BUILD)
	$(CC) $(HOST_CFLAGS) -I$(ROOT)/tests -o $@ $(M5_HOST_SRCS)
.PHONY: test-m5
test-m5: $(BUILD)/m5-host-tests
	$(BUILD)/m5-host-tests
test: test-m5
test-sanitize: test-sanitize-m5
.PHONY: test-sanitize-m5
test-sanitize-m5: $(BUILD)/user_blobs.c
	$(CC) $(HOST_CFLAGS) $(SAN_FLAGS) -I$(ROOT)/tests -o $(BUILD)/san-m5-host $(M5_HOST_SRCS)
	$(BUILD)/san-m5-host

M7_HOST_SRCS := tests/test_m7.c tests/kstubs.c tests/stubs.c kernel/core/process.c kernel/core/syscall.c \
	kernel/core/kobject.c kernel/core/namespace.c kernel/core/io.c kernel/core/vm.c kernel/core/accept.c kernel/core/port.c kernel/core/handle.c \
	kernel/core/pe.c kernel/core/fat.c kernel/core/part.c kernel/core/volume.c kernel/core/image.c kernel/core/elfexe.c \
	kernel/core/pipe.c kernel/core/input.c kernel/core/hid.c kernel/core/usbstor.c kernel/core/ventoy.c kernel/core/display.c kernel/core/pcidev.c kernel/core/native.c \
	kernel/core/tfs.c kernel/core/clock.c kernel/core/kupdate.c \
	kernel/core/heap.c kernel/arch/x86_64/paging.c kernel/core/usercopy.c kernel/core/userva.c \
	kernel/core/userelf.c kernel/core/sched.c kernel/core/string.c kernel/arch/x86_64/fpustate.c \
	$(BUILD)/user_blobs.c
M7_TEST_ARGS := $(BUILD)/data.img $(PE_DIR)/hello.exe $(PE_DIR)/imports.exe $(PE_DIR)/tkldr.dll $(PE_DIR)/old32.exe
$(BUILD)/m7-host-tests: $(M7_HOST_SRCS) $(wildcard include/tweak/*.h) tests/kstubs.h | $(BUILD)
	$(CC) $(HOST_CFLAGS) -I$(ROOT)/tests -o $@ $(M7_HOST_SRCS)
.PHONY: test-m7
test-m7: $(BUILD)/m7-host-tests $(BUILD)/data.img
	$(BUILD)/m7-host-tests $(M7_TEST_ARGS)
test: test-m7
test-sanitize: test-sanitize-m7
.PHONY: test-sanitize-m7
test-sanitize-m7: $(BUILD)/user_blobs.c $(BUILD)/data.img
	$(CC) $(HOST_CFLAGS) $(SAN_FLAGS) -I$(ROOT)/tests -o $(BUILD)/san-m7-host $(M7_HOST_SRCS)
	$(BUILD)/san-m7-host $(M7_TEST_ARGS)

M8_HOST_SRCS := $(subst tests/test_m7.c,tests/test_m8.c,$(M7_HOST_SRCS)) kernel/platform/pc/ps2_set1.c
M8_TEST_ARGS := $(BUILD)/data.img $(NATIVE_OUT)/hello $(NATIVE_OUT)/init $(NATIVE_OUT)/tsh $(BUILD)/user/m4child.elf
$(BUILD)/m8-host-tests: $(M8_HOST_SRCS) $(wildcard include/tweak/*.h) tests/kstubs.h | $(BUILD)
	$(CC) $(HOST_CFLAGS) -I$(ROOT)/tests -o $@ $(M8_HOST_SRCS)
.PHONY: test-m8
test-m8: $(BUILD)/m8-host-tests $(BUILD)/data.img
	$(BUILD)/m8-host-tests $(M8_TEST_ARGS)
test: test-m8
test-sanitize: test-sanitize-m8
.PHONY: test-sanitize-m8
test-sanitize-m8: $(BUILD)/user_blobs.c $(BUILD)/data.img
	$(CC) $(HOST_CFLAGS) $(SAN_FLAGS) -I$(ROOT)/tests -o $(BUILD)/san-m8-host $(M8_HOST_SRCS)
	$(BUILD)/san-m8-host $(M8_TEST_ARGS)

# M9: TweakFS. test_tfs runs the filesystem alone (with crash injection) on an
# image built by scripts/tweakfs.py and writes its result back for the same
# tool to check; test_m9 drives the TweakFS syscalls.
TFS_TEST_SRCS := tests/test_tfs.c tests/stubs.c kernel/core/tfs.c kernel/core/heap.c kernel/core/string.c
$(BUILD)/tfs-test.img: scripts/tweakfs.py | $(BUILD)
	printf 'hello\n' > $(BUILD)/tfs-hello.txt
	$(PYTHON) $(ROOT)/scripts/tweakfs.py mkfs $@ 8192 TESTROOT "TweakOS/System/hello.txt=$(BUILD)/tfs-hello.txt" "Users/"
$(BUILD)/tfs-host-tests: $(TFS_TEST_SRCS) $(wildcard include/tweak/*.h) | $(BUILD)
	$(CC) $(HOST_CFLAGS) -o $@ $(TFS_TEST_SRCS)
M9_HOST_SRCS := $(subst tests/test_m8.c,tests/test_m9.c,$(M8_HOST_SRCS)) kernel/platform/pc/rtc.c
$(BUILD)/m9-host-tests: $(M9_HOST_SRCS) $(wildcard include/tweak/*.h) tests/kstubs.h | $(BUILD)
	$(CC) $(HOST_CFLAGS) -I$(ROOT)/tests -o $@ $(M9_HOST_SRCS)
.PHONY: test-tfs test-m9
test-tfs: $(BUILD)/tfs-host-tests $(BUILD)/tfs-test.img
	$(BUILD)/tfs-host-tests $(BUILD)/tfs-test.img $(BUILD)/tfs-test-out.img
	$(PYTHON) $(ROOT)/scripts/tweakfs.py check $(BUILD)/tfs-test-out.img
	test "$$($(PYTHON) $(ROOT)/scripts/tweakfs.py cat $(BUILD)/tfs-test-out.img Users/written-by-c.txt)" = "written by the C implementation"
	test "$$($(PYTHON) $(ROOT)/scripts/tweakfs.py snaps $(BUILD)/tfs-test-out.img | cut -d' ' -f2)" = "crashbase"
	test "$$($(PYTHON) $(ROOT)/scripts/tweakfs.py cat $(BUILD)/tfs-test-out.img crash/after.txt)" = "after the snapshot"
	! $(PYTHON) $(ROOT)/scripts/tweakfs.py ls $(BUILD)/tfs-test-out.img --snap crashbase crash | grep -q after.txt
	$(PYTHON) $(ROOT)/scripts/tweakfs.py ls $(BUILD)/tfs-test-out.img --snap crashbase crash | grep -q existing.bin
test-m9: $(BUILD)/m9-host-tests $(BUILD)/data.img
	$(BUILD)/m9-host-tests $(BUILD)/data.img
test: test-tfs test-m9
test-sanitize: test-sanitize-m9
.PHONY: test-sanitize-m9
test-sanitize-m9: $(BUILD)/user_blobs.c $(BUILD)/data.img $(BUILD)/tfs-test.img
	$(CC) $(HOST_CFLAGS) $(SAN_FLAGS) -o $(BUILD)/san-tfs-host $(TFS_TEST_SRCS)
	$(BUILD)/san-tfs-host $(BUILD)/tfs-test.img $(BUILD)/san-tfs-test-out.img | tail -1
	$(CC) $(HOST_CFLAGS) $(SAN_FLAGS) -I$(ROOT)/tests -o $(BUILD)/san-m9-host $(M9_HOST_SRCS)
	$(BUILD)/san-m9-host $(BUILD)/data.img

# 0.17.0: the AMD IP discovery parser (GPU survey).
GPU_HOST_SRCS := tests/test_gpu.c kernel/core/amdip.c kernel/core/string.c
$(BUILD)/gpu-host-tests: $(GPU_HOST_SRCS) include/tweak/amdip.h | $(BUILD)
	$(CC) $(HOST_CFLAGS) -o $@ $(GPU_HOST_SRCS)
.PHONY: test-gpu test-sanitize-gpu
test-gpu: $(BUILD)/gpu-host-tests
	$(BUILD)/gpu-host-tests
test: test-gpu
test-sanitize: test-sanitize-gpu
test-sanitize-gpu:
	$(CC) $(HOST_CFLAGS) $(SAN_FLAGS) -o $(BUILD)/san-gpu-host $(GPU_HOST_SRCS)
	$(BUILD)/san-gpu-host

# tweak-rt's pure modules (time zones), on the host.
.PHONY: test-rt-host
test-rt-host:
	mkdir -p $(BUILD)
	rustc --edition 2024 --test -o $(BUILD)/rt-host-tests $(ROOT)/native/tweak-rt/hosttest/tz_test.rs
	$(BUILD)/rt-host-tests -q
test: test-rt-host

# MediaTek MT7922 Wi-Fi formats (native/mtfw), on the host. Uses MediaTek's
# files when scripts/fetch-mediatek-firmware.sh has downloaded them.
.PHONY: test-mtfw
test-mtfw:
	cd $(ROOT)/native && $(CARGO) test --locked -q -p mtfw --target x86_64-unknown-linux-gnu --target-dir $(BUILD)/mtfw-target
test: test-mtfw

# 0.18.0: NVIDIA firmware parsing (native/nvfw), on the host. Uses NVIDIA's
# files when scripts/fetch-nvidia-firmware.sh has downloaded them.
.PHONY: test-nvfw
test-nvfw:
	cd $(ROOT)/native && $(CARGO) test --locked -q -p nvfw --target x86_64-unknown-linux-gnu --target-dir $(BUILD)/nvfw-target
test: test-nvfw

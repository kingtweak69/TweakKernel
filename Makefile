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
	kernel/core/dev.c \
	kernel/core/vm.c \
	kernel/core/syscall.c \
	kernel/core/accept.c \
	kernel/platform/uefi/memmap.c \
	kernel/platform/pc/uart.c \
	kernel/core/earlymark.c \
	kernel/platform/pc/pic.c \
	kernel/platform/pc/apic.c \
	kernel/platform/pc/acpi.c \
	kernel/platform/pc/pci.c \
	kernel/platform/pc/pcidecode.c \
	kernel/platform/pc/acpicheck.c \
	kernel/platform/pc/iommu_pt.c \
	kernel/platform/pc/iommu.c \
	kernel/platform/pc/delay.c \
	kernel/core/device.c \
	kernel/platform/pc/pit.c \
	kernel/platform/pc/ps2.c \
	kernel/arch/x86_64/cpu.c \
	kernel/arch/x86_64/va.c \
	kernel/arch/x86_64/paging.c \
	kernel/arch/x86_64/gdt.c \
	kernel/arch/x86_64/idt.c \
	kernel/arch/x86_64/stack.c \
	kernel/arch/x86_64/fpu.c \
	kernel/arch/x86_64/fpustate.c

KERNEL_ASM := kernel/arch/x86_64/boot.S kernel/arch/x86_64/context.S kernel/arch/x86_64/syscall.S
BOOT_SRCS := boot/uefi/boot.c boot/uefi/reloc.c boot/uefi/elf.c \
	kernel/core/string.c kernel/core/compiler_rt.c kernel/platform/uefi/memmap.c

KERNEL_OBJS := $(patsubst %.c,$(BUILD)/kernel/%.o,$(KERNEL_SRCS)) \
	$(patsubst %.S,$(BUILD)/kernel/%.o,$(KERNEL_ASM)) \
	$(BUILD)/kernel/isr.o \
	$(BUILD)/kernel/user_blobs.o
BOOT_OBJS := $(patsubst %.c,$(BUILD)/boot/%.o,$(BOOT_SRCS))

# make shell (see the end of this file).
ifeq ($(SHELL_MODE),1)
KERNEL_CFLAGS += -DTWEAK_BOOT_SHELL
KERNEL_OBJS += $(BUILD)/kernel/shell_image.o
$(BUILD)/kernel/shell_image.o: kernel/core/shell_image.S $(TWEAKSHELL_ELF)
	@mkdir -p $(dir $@)
	$(CC) $(KERNEL_CFLAGS) '-DTWEAKSHELL_ELF="$(TWEAKSHELL_ELF)"' -c $< -o $@
endif

.PHONY: all test qemu check clean

all: $(BUILD)/disk.img

$(BUILD)/tweak_build.h: | $(BUILD)
	@id=$$(git -C $(ROOT) rev-parse --short HEAD 2>/dev/null || echo nogit); \
	date=$$(date -u +%Y-%m-%dT%H:%M:%SZ); \
	printf '#define TWEAK_BUILD_ID "%s"\n#define TWEAK_BUILD_DATE "%s"\n' "$$id" "$$date" > $@

$(BUILD)/isr.S $(BUILD)/isr_table.h: scripts/gen_isr.py | $(BUILD)
	$(PYTHON) $(ROOT)/scripts/gen_isr.py $(BUILD)

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/kernel/%.o: %.c $(BUILD)/tweak_build.h $(BUILD)/isr_table.h $(wildcard $(ROOT)/include/tweak/*.h)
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

$(BUILD)/user/%.elf: user/%.c user/start.S user/sys.S user/user.ld user/tweak.h user/m4lib.h user/m5lib.h user/m6lib.h user/m7lib.h | $(BUILD)
	@mkdir -p $(dir $@)
	$(CC) $(USER_CFLAGS) $(USER_LDFLAGS) -o $@ $(ROOT)/user/start.S $(ROOT)/user/sys.S $<

M3_IMAGES := $(addprefix $(BUILD)/user/,m3parent.elf m3sender.elf m3hold.elf m3ro.elf m3nx.elf m3div.elf m3fp.elf)
M4_IMAGES := $(addprefix $(BUILD)/user/,m4parent.elf m4child.elf m4mt.elf m4exc.elf m4compat.elf)
M5_IMAGES := $(addprefix $(BUILD)/user/,m5main.elf)
M6_IMAGES := $(addprefix $(BUILD)/user/,m6main.elf tsh.elf)
M7_IMAGES := $(addprefix $(BUILD)/user/,m7main.elf)

$(BUILD)/user_blobs.c: $(BUILD)/user/init.elf $(BUILD)/user/worker.elf $(BUILD)/user/fault.elf \
		$(BUILD)/user/ud.elf $(BUILD)/user/m2parent.elf $(BUILD)/user/m2child.elf \
		$(BUILD)/user/m2hold.elf $(M3_IMAGES) $(M4_IMAGES) $(M5_IMAGES) $(M6_IMAGES) $(M7_IMAGES) scripts/embed_user.py
	$(PYTHON) $(ROOT)/scripts/embed_user.py $@ $(BUILD)/user/init.elf $(BUILD)/user/worker.elf \
		$(BUILD)/user/fault.elf $(BUILD)/user/ud.elf $(BUILD)/user/m2parent.elf \
		$(BUILD)/user/m2child.elf $(BUILD)/user/m2hold.elf $(M3_IMAGES) $(M4_IMAGES) $(M5_IMAGES) $(M6_IMAGES) $(M7_IMAGES)

$(BUILD)/kernel/user_blobs.o: $(BUILD)/user_blobs.c $(BUILD)/tweak_build.h
	@mkdir -p $(dir $@)
	$(CC) $(KERNEL_CFLAGS) -c $< -o $@

$(BUILD)/kernel.elf: $(KERNEL_OBJS) linker/kernel.ld
	$(LD) -nostdlib -static -z max-page-size=0x1000 -T $(ROOT)/linker/kernel.ld -o $@ $(KERNEL_OBJS)

$(BUILD)/boot/%.o: %.c $(BUILD)/tweak_build.h $(wildcard $(ROOT)/include/tweak/*.h) $(wildcard $(ROOT)/boot/uefi/*.h)
	@mkdir -p $(dir $@)
	$(CC) $(BOOT_CFLAGS) -c $< -o $@

$(BUILD)/boot.so: $(BOOT_OBJS) linker/elf_x86_64_efi.lds
	$(LD) -nostdlib -shared -Bsymbolic -z nocombreloc -T $(ROOT)/linker/elf_x86_64_efi.lds -o $@ $(BOOT_OBJS)

$(BUILD)/BOOTX64.EFI: $(BUILD)/boot.so scripts/elf2efi.sh
	sh $(ROOT)/scripts/elf2efi.sh $(OBJCOPY) $< $@

# Legacy BIOS boot (boot/bios): stage 1 in the protective MBR, stage 2 in a
# BIOS boot partition. 32-bit code; flat binaries.
BIOS_CFLAGS := -m32 -std=c11 -ffreestanding -fno-stack-protector -fno-pic -fno-pie \
	-mgeneral-regs-only -fno-builtin -fno-asynchronous-unwind-tables -Os \
	-Wall -Wextra -Werror -I$(ROOT)/include -I$(BUILD) -I$(ROOT)
BIOS_LDFLAGS := -m elf_i386 -z noexecstack --no-warn-rwx-segments

$(BUILD)/bios/%.o: boot/bios/%.S
	@mkdir -p $(dir $@)
	$(CC) -m32 -c $< -o $@

$(BUILD)/bios/stage2.o: boot/bios/stage2.c $(wildcard include/tweak/*.h) $(BUILD)/tweak_build.h
	@mkdir -p $(dir $@)
	$(CC) $(BIOS_CFLAGS) -c $< -o $@

$(BUILD)/bios/mbr.bin: $(BUILD)/bios/mbr.o
	$(LD) $(BIOS_LDFLAGS) -Ttext=0x7C00 -e _start -o $(BUILD)/bios/mbr.elf $<
	$(OBJCOPY) -O binary -j .text $(BUILD)/bios/mbr.elf $@

$(BUILD)/bios/stage2.bin: $(BUILD)/bios/entry.o $(BUILD)/bios/stage2.o boot/bios/bios.ld
	$(LD) $(BIOS_LDFLAGS) --defsym=ORIGIN_ADDR=0x8000 -T $(ROOT)/boot/bios/bios.ld \
		-o $(BUILD)/bios/stage2.elf $(BUILD)/bios/entry.o $(BUILD)/bios/stage2.o
	$(OBJCOPY) -O binary $(BUILD)/bios/stage2.elf $@

$(BUILD)/disk.img: $(BUILD)/BOOTX64.EFI $(BUILD)/kernel.elf $(BUILD)/bios/mbr.bin $(BUILD)/bios/stage2.bin scripts/mkimage.py
	$(PYTHON) $(ROOT)/scripts/mkimage.py $(BUILD)/BOOTX64.EFI $(BUILD)/kernel.elf $@ \
		$(BUILD)/bios/mbr.bin $(BUILD)/bios/stage2.bin

$(BUILD)/host-tests: tests/test_main.c tests/stubs.c $(wildcard include/tweak/*.h) kernel/core/string.c kernel/core/pmm.c \
		kernel/core/heap.c kernel/platform/uefi/memmap.c boot/uefi/elf.c kernel/arch/x86_64/va.c \
		kernel/core/handle.c kernel/core/port.c kernel/core/sched.c kernel/core/userva.c kernel/core/userelf.c \
		kernel/platform/pc/pcidecode.c kernel/platform/pc/acpicheck.c kernel/platform/pc/iommu_pt.c
	$(CC) $(HOST_CFLAGS) -o $@ tests/test_main.c tests/stubs.c kernel/core/string.c \
		kernel/core/pmm.c kernel/core/heap.c kernel/platform/uefi/memmap.c boot/uefi/elf.c \
		kernel/platform/pc/pcidecode.c kernel/platform/pc/acpicheck.c kernel/platform/pc/iommu_pt.c \
		kernel/arch/x86_64/va.c kernel/core/handle.c kernel/core/port.c kernel/core/sched.c \
		kernel/core/userva.c kernel/core/userelf.c

test: $(BUILD)/kernel.elf $(BUILD)/host-tests
	$(BUILD)/host-tests $(BUILD)/kernel.elf

qemu: $(BUILD)/disk.img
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
	kernel/core/kobject.c kernel/core/namespace.c kernel/core/io.c kernel/core/dev.c kernel/core/vm.c kernel/core/accept.c kernel/core/port.c kernel/core/handle.c \
	kernel/core/heap.c kernel/arch/x86_64/paging.c kernel/core/usercopy.c kernel/core/userva.c \
	kernel/core/userelf.c kernel/core/sched.c kernel/core/string.c kernel/arch/x86_64/fpustate.c \
	$(BUILD)/user_blobs.c
$(BUILD)/m4-host-tests: $(M4_HOST_SRCS) $(wildcard include/tweak/*.h) tests/kstubs.h | $(BUILD)
	$(CC) $(HOST_CFLAGS) -I$(ROOT)/tests -o $@ $(M4_HOST_SRCS)
.PHONY: test-m4
test-m4: $(BUILD)/m4-host-tests
	$(BUILD)/m4-host-tests
test: test-m4

# ASan/UBSan builds of every host binary (same sources, sanitizer flags added).
SAN_FLAGS := -g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined
HOST_MAIN_SRCS := tests/test_main.c tests/stubs.c kernel/core/string.c kernel/core/pmm.c kernel/core/heap.c \
	kernel/platform/uefi/memmap.c boot/uefi/elf.c kernel/arch/x86_64/va.c kernel/core/handle.c kernel/core/port.c \
	kernel/core/sched.c kernel/core/userva.c kernel/core/userelf.c kernel/platform/pc/pcidecode.c \
	kernel/platform/pc/acpicheck.c kernel/platform/pc/iommu_pt.c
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
	kernel/core/kobject.c kernel/core/namespace.c kernel/core/io.c kernel/core/dev.c kernel/core/vm.c kernel/core/accept.c kernel/core/port.c kernel/core/handle.c \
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

M6_HOST_SRCS := $(subst tests/test_m5.c,tests/test_m6.c,$(M5_HOST_SRCS))
$(BUILD)/m6-host-tests: $(M6_HOST_SRCS) $(wildcard include/tweak/*.h) tests/kstubs.h | $(BUILD)
	$(CC) $(HOST_CFLAGS) -I$(ROOT)/tests -o $@ $(M6_HOST_SRCS)
.PHONY: test-m6
test-m6: $(BUILD)/m6-host-tests
	$(BUILD)/m6-host-tests
test: test-m6
test-sanitize: test-sanitize-m6
.PHONY: test-sanitize-m6
test-sanitize-m6: $(BUILD)/user_blobs.c
	$(CC) $(HOST_CFLAGS) $(SAN_FLAGS) -I$(ROOT)/tests -o $(BUILD)/san-m6-host $(M6_HOST_SRCS)
	$(BUILD)/san-m6-host

# ---- TweakShell boot image ---------------------------------------------------
#   make shell TWEAKSHELL_ELF=/path/to/tweakshell   (the tweakshell-tweakkernel
#   release binary) builds build/shell/disk.img: the same kernel with no
#   acceptance chain, booting straight into TweakShell on the framebuffer.
#   make shell-qemu boots it, types a few commands and saves a screenshot.

.PHONY: shell shell-qemu
shell:
	@if [ -z "$(TWEAKSHELL_ELF)" ] || [ ! -f "$(TWEAKSHELL_ELF)" ]; then \
		echo "set TWEAKSHELL_ELF to the tweakshell-tweakkernel binary" >&2; exit 1; fi
	$(MAKE) BUILD=$(ROOT)/build/shell SHELL_MODE=1 TWEAKSHELL_ELF=$(abspath $(TWEAKSHELL_ELF)) $(ROOT)/build/shell/disk.img

shell-qemu: shell
	sh $(ROOT)/scripts/qemu-shell.sh

# ---- Real-hardware acceptance image ------------------------------------------
#   sudo scripts/nvme-scratch.sh /mnt/unreal   writes hw-nvme.conf
#   make hw                                     builds build/hw/disk.img
#   The full acceptance chain, except that M7's NVMe test is pinned to the
#   drive with NVME_SERIAL and reads/writes only blocks NVME_BASE ..
#   NVME_BASE+2047: the scratch file nvme-scratch.sh made and verified.

.PHONY: hw
hw:
	@if [ ! -f $(ROOT)/hw-nvme.conf ]; then \
		echo "run: sudo scripts/nvme-scratch.sh /mnt/unreal  (writes hw-nvme.conf)" >&2; exit 1; fi
	$(MAKE) BUILD=$(ROOT)/build/hw HW_MODE=1 $(ROOT)/build/hw/disk.img

ifeq ($(HW_MODE),1)
include $(ROOT)/hw-nvme.conf
ifeq ($(strip $(NVME_SERIAL)),)
$(error hw-nvme.conf has no NVME_SERIAL)
endif
ifeq ($(strip $(NVME_BASE)),)
$(error hw-nvme.conf has no NVME_BASE)
endif
USER_CFLAGS += '-DTWEAK_NVME_SERIAL="$(NVME_SERIAL)"' -DTWEAK_NVME_BASE=$(NVME_BASE)UL
$(BUILD)/user/m7main.elf: $(ROOT)/hw-nvme.conf
endif

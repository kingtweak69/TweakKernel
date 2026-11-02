#include "tweak/arch.h"
#include "kernel/platform/pc/pic.h"
#include "kernel/platform/pc/apic.h"

#define PIC1_CMD 0x20
#define PIC1_DATA 0x21
#define PIC2_CMD 0xA0
#define PIC2_DATA 0xA1

static void io_wait(void) {
    arch_outb(0x80, 0);
}

void pic_remap(u8 master_offset, u8 slave_offset) {
    u8 a1 = arch_inb(PIC1_DATA);
    u8 a2 = arch_inb(PIC2_DATA);
    arch_outb(PIC1_CMD, 0x11);
    io_wait();
    arch_outb(PIC2_CMD, 0x11);
    io_wait();
    arch_outb(PIC1_DATA, master_offset);
    io_wait();
    arch_outb(PIC2_DATA, slave_offset);
    io_wait();
    arch_outb(PIC1_DATA, 0x04);
    io_wait();
    arch_outb(PIC2_DATA, 0x02);
    io_wait();
    arch_outb(PIC1_DATA, 0x01);
    io_wait();
    arch_outb(PIC2_DATA, 0x01);
    io_wait();
    arch_outb(PIC1_DATA, a1);
    arch_outb(PIC2_DATA, a2);
}

void pic_set_masks(u8 master, u8 slave) {
    arch_outb(PIC1_DATA, master);
    arch_outb(PIC2_DATA, slave);
}

void pic_eoi(u8 irq) {
    if (irq >= 8) {
        arch_outb(PIC2_CMD, 0x20);
    }
    arch_outb(PIC1_CMD, 0x20);
}

void pic_unmask(u8 irq) {
    if (irq < 8) {
        arch_outb(PIC1_DATA, (u8)(arch_inb(PIC1_DATA) & ~(1u << irq)));
    } else {
        arch_outb(PIC2_DATA, (u8)(arch_inb(PIC2_DATA) & ~(1u << (irq - 8))));
        arch_outb(PIC1_DATA, (u8)(arch_inb(PIC1_DATA) & ~(1u << 2)));
    }
}

void pc_irq_eoi(u8 isa_irq) {
    if (apic_active()) {
        lapic_eoi();
    } else {
        pic_eoi(isa_irq);
    }
}

void pc_irq_unmask(u8 isa_irq) {
    if (apic_active()) {
        ioapic_route_isa(isa_irq, (u8)(32 + isa_irq));
    } else {
        pic_unmask(isa_irq);
    }
}

const char *pc_irq_controller(void) {
    return apic_active() ? "ioapic" : "8259";
}

static void default_irq(u8 vector) {
    u8 irq = (u8)(vector - 32);
    pc_irq_eoi(irq);
}

void pc_interrupts_init(void) {
    pic_remap(32, 40);
    for (u8 irq = 0; irq < 16; irq++) {
        arch_irq_install((u8)(32 + irq), default_irq);
    }
    /* Mask everything. The PIT driver unmasks IRQ0. */
    pic_set_masks(0xFF, 0xFF);
}

#pragma once

#include "tweak/types.h"

void pic_remap(u8 master_offset, u8 slave_offset);
void pic_set_masks(u8 master, u8 slave);
void pic_eoi(u8 irq);
void pc_interrupts_init(void);
void pic_unmask(u8 irq);

/* M7: the interrupt-controller seam for ISA IRQs. Before apic_switch() (or
 * when there is no usable APIC) these drive the 8259; after it, the LAPIC
 * (EOI) and the IOAPIC (routing, with MADT source overrides). */
void pc_irq_eoi(u8 isa_irq);
void pc_irq_unmask(u8 isa_irq);
const char *pc_irq_controller(void);

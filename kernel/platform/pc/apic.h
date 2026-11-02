#pragma once

#include "tweak/types.h"

/* M7: local APIC (x2APIC when the CPU has it, else xAPIC through the MMIO
 * window) and I/O APICs from the ACPI MADT. The 8259 and PIT stay as the
 * fallback when there is no APIC or no MADT. */

#define APIC_SPURIOUS_VECTOR 0xFFu

/* Finds and enables the LAPIC, maps and masks every IOAPIC. 0 on success. */
int apic_init(void);
/* Calibrates the LAPIC timer against the running PIT tick and moves the
 * system tick (vector 32) to it at hz; masks the 8259. 0 on success. */
int apic_switch(u32 hz);
int apic_active(void);
void lapic_eoi(void);
u32 lapic_id(void);
/* Routes ISA IRQ irq (MADT overrides applied) to vector on this CPU. */
int ioapic_route_isa(u8 irq, u8 vector);
/* Routes a global system interrupt (level, active low: PCI INTx). */
int ioapic_route_gsi(u32 gsi, u8 vector, int level, int active_low);
u32 apic_cpu_count(void);
/* Address and data an MSI/MSI-X capability needs to hit vector on this CPU
 * (fixed delivery, edge, physical destination). */
void apic_msi_message(u8 vector, u64 *address, u32 *data);

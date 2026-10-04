#include "tweak/arch.h"

void x86_va_split(u64 virt, X86VaParts *out) {
    out->offset = (u16)(virt & 0xFFF);
    out->pt = (u16)((virt >> 12) & 0x1FF);
    out->pd = (u16)((virt >> 21) & 0x1FF);
    out->pdpt = (u16)((virt >> 30) & 0x1FF);
    out->pml4 = (u16)((virt >> 39) & 0x1FF);
}

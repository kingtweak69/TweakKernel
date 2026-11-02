#pragma once

#include "tweak/types.h"

void pic_remap(u8 master_offset, u8 slave_offset);
void pic_set_masks(u8 master, u8 slave);
void pic_eoi(u8 irq);
void pc_interrupts_init(void);

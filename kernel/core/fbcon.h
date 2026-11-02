#pragma once

#include "tweak/bootinfo.h"

int fbcon_init(const FbInfo *fb);
void fbcon_use_hhdm(u64 hhdm_base);
void fbcon_use_mapping(u64 virt);
int fbcon_mapped(void);
/* Stops drawing for good (no usable mapping of the framebuffer). */
void fbcon_detach(void);
void fbcon_putc(char c);
int fbcon_ready(void);
/* While suspended (a program owns the framebuffer) nothing is drawn. Resuming
 * clears the screen and restarts at the top left. */
void fbcon_suspend(int on);

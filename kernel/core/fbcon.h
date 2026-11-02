#pragma once

#include "tweak/bootinfo.h"

int fbcon_init(const FbInfo *fb);
void fbcon_use_hhdm(u64 hhdm_base);
int fbcon_map_window(u64 window, u64 window_size);
void fbcon_putc(char c);
int fbcon_ready(void);
void fbcon_suspend(int on);

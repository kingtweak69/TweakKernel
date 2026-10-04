#pragma once

#include "tweak/bootinfo.h"

int fbcon_init(const FbInfo *fb);
void fbcon_putc(char c);
int fbcon_ready(void);

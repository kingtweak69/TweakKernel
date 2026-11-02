#pragma once

#include "tweak/bootinfo.h"
#include "tweak/syscall.h"

/* The boot framebuffer as a user-mappable device (M8). One process at a
 * time owns it: the first DISPLAY_MAP takes it and the kernel console stops
 * drawing; when the owner dies, ownership is released and the console
 * resumes. Serial logging is unaffected. */

struct Process;
void display_init(const FbInfo *fb);
int display_info(TweakDisplayInfo *out);
int display_map(struct Process *p, u64 *out);
void display_release(struct Process *p);

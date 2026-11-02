#pragma once

#include "tweak/bootinfo.h"

/* Steps (1-2 are the loader's): 3 yellow kernel entry, 4 green BSS and
 * stack ready, 5 cyan kmain, 6 blue console set up. */
void early_mark(const TweakHandoff *h, u32 step);

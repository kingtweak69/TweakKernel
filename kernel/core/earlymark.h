#pragma once

#include "tweak/bootinfo.h"

/* Steps: 3 kernel entry, 4 kmain, 5 console ready (1-2 are the loader's). */
void early_mark(const TweakHandoff *h, u32 step);

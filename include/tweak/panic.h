#pragma once

#include "tweak/types.h"

void panic_at(const char *file, int line, const char *msg) TWEAK_NORETURN;
#define panic(msg) panic_at(__FILE__, __LINE__, (msg))

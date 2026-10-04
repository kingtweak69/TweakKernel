#pragma once

#include "tweak/types.h"

void task_init(void);
void task_spawn(const char *name, void (*entry)(void));
void task_yield(void);
void task_exit(void) TWEAK_NORETURN;
const char *task_current_name(void);
u64 task_current_id(void);
u32 task_count(void);

#pragma once

#include "tweak/types.h"

typedef int (*HeapGrowFn)(u64 new_committed);

void heap_init(void *base, u64 initial, u64 capacity, HeapGrowFn grow);
void *kmalloc(u64 nbytes);
void kfree(void *ptr);
int heap_self_test(void);
u64 heap_committed(void);

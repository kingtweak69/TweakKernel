#pragma once

#include "tweak/types.h"

void *tweak_memcpy(void *dst, const void *src, u64 n);
void *tweak_memset(void *dst, int c, u64 n);
int tweak_memcmp(const void *a, const void *b, u64 n);
u64 tweak_strlen(const char *s);
int tweak_strcmp(const char *a, const char *b);
void tweak_strcpy(char *dst, const char *src, u64 cap);

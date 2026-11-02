#pragma once

#include <stddef.h>
#include <stdint.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t i8;
typedef int16_t i16;
typedef int32_t i32;
typedef int64_t i64;
typedef uintptr_t uptr;

#define TWEAK_PACKED __attribute__((packed))
#define TWEAK_ALIGN(n) __attribute__((aligned(n)))
#define TWEAK_NORETURN __attribute__((noreturn))
#define TWEAK_UNUSED __attribute__((unused))

#define TWEAK_ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

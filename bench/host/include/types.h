#pragma once

// PC bench (gcc -m32): GodMode9's common/types.h with the integer types of
// devkitARM, where u32 is `unsigned long`. This keeps "%lu" right for u32 and
// lets -Wformat catch real mismatches, as on the console.

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#define BIT(x) (1 << (x))
#define ALIGN(n)        __attribute__((aligned(n)))
#define PACKED_ALIGN(n) __attribute__((packed, aligned(n)))
#define PACKED_STRUCT   PACKED_ALIGN(4)

typedef uint8_t  u8;
typedef uint16_t u16;
typedef unsigned long u32;
typedef unsigned long long u64;

typedef int8_t   s8;
typedef int16_t  s16;
typedef long     s32;
typedef long long s64;

typedef volatile u8 vu8;
typedef volatile u16 vu16;
typedef volatile u32 vu32;
typedef volatile u64 vu64;

typedef volatile s8  vs8;
typedef volatile s16 vs16;
typedef volatile s32 vs32;
typedef volatile s64 vs64;

_Static_assert(sizeof(u32) == 4, "build the bench with gcc -m32");

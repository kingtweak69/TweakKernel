#ifndef TL_DECODE_NATIVE_H
#define TL_DECODE_NATIVE_H
#include <stdint.h>
#include <stddef.h>
struct tl_insn { int len; int op_off; int is_syscall; };
int tl_decode(const uint8_t *p, size_t n, struct tl_insn *out);
int tl_next(const uint8_t *p, size_t n, struct tl_insn *out, int *pad);
#endif

#pragma once

#include "tweak/types.h"

/* Canonical user span. Rejects the kernel half, overflow, and empty ranges. */
int user_span_ok(u64 addr, u64 len);
/* ELF program-header flags to a user PTE. NX is set when the segment is not executable. */
int user_pte_flags(u32 pf, u64 *out);

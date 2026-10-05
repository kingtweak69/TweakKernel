#pragma once

#include "tweak/types.h"

/* Lower-half canonical address: bits 63:47 are clear. */
int user_canonical(u64 addr);
/* Canonical user span. Rejects the kernel half, overflow, and empty ranges. */
int user_span_ok(u64 addr, u64 len);
/* How many 4 KiB pages a checked span covers. */
int user_span_pages(u64 addr, u64 len, u64 *pages_out);
/* ELF program-header flags to a user PTE. Rejects write+execute. NX if not executable. */
int user_pte_flags(u32 pf, u64 *out);
/* Four paging-structure entries. Write requires the writable bit on every level. */
int user_pte_chain_ok(u64 pml4e, u64 pdpte, u64 pde, u64 pte, int write);
/* SYSRET is safe only for a canonical user RIP, user CS, and benign RFLAGS. */
int user_resume_sysret_ok(u64 rip, u64 rflags, u64 cs);
/* Synchronous user faults. Not NMI, double fault, or machine check; never kernel CS. */
int user_fault_contained(u64 vector, u64 cs);

/* Anonymous map commit. The cursor moves only when every page and the handle exist. */
typedef struct {
    u64 base;
    u64 bytes;
    u32 got;
    u32 need;
} UserMapTxn;

int user_map_txn_begin(UserMapTxn *txn, u64 cursor, u64 window_base, u64 window_limit, u64 len);
void user_map_txn_note(UserMapTxn *txn);
int user_map_txn_finish(UserMapTxn *txn, u64 *cursor, int handle_ok);

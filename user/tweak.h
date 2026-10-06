#pragma once

#define TWEAK_PROT_READ 1
#define TWEAK_PROT_WRITE 2
#define TWEAK_PROT_EXEC 4

#define TWEAK_ERR_NOSYS 1
#define TWEAK_ERR_FAULT 2
#define TWEAK_ERR_INVAL 3
#define TWEAK_ERR_NOMEM 4
#define TWEAK_ERR_BADH 5
#define TWEAK_ERR_PERM 6
#define TWEAK_ERR_AGAIN 7

long tweak_write(const char *buf, unsigned long len);
long tweak_yield(void);
void tweak_exit(long status);
long tweak_map(unsigned long len);
long tweak_handle(long id);
unsigned long tweak_ticks(void);
long tweak_call(unsigned long number);
long tweak_sleep(unsigned long ticks);
long tweak_spawn(const char *name, unsigned long len, long port);
long tweak_wait(long id);
long tweak_anon(unsigned long len, unsigned long prot);
long tweak_unmap(long id);
long tweak_port(void);
long tweak_send(long id, const char *buf, unsigned long len);
long tweak_recv(long id, char *buf, unsigned long len);
long tweak_abi(void);
long tweak_inherit(void);

#define TWEAK_RIGHT_SEND 4u
#define TWEAK_RIGHT_RECV 8u
long tweak_close(long id);
long tweak_protect(long id, unsigned long prot);
long tweak_dup_port(long id, unsigned long rights);

/* ---- M4 native ABI (syscalls 19-47). Arguments 3..5 travel in r10, r8, r9. ---- */
#define TWEAK_ERR_STATE 8
#define TWEAK_RIGHT_READ 1u
#define TWEAK_RIGHT_WRITE 2u
#define TWEAK_RIGHT_WAIT 16u
#define TWEAK_RIGHT_MANAGE 32u
#define TWEAK_RIGHT_SIGNAL 64u
#define TWEAK_RIGHT_EXEC 128u
#define TWEAK_RIGHT_QUERY 256u
#define TWEAK_HANDLE_PORT 2
#define TWEAK_HANDLE_PROC 3
#define TWEAK_HANDLE_THREAD 4
#define TWEAK_HANDLE_EVENT 5
#define TWEAK_HANDLE_SEMAPHORE 6
#define TWEAK_HANDLE_SECTION 7
#define TWEAK_WAIT_TIMEOUT 0x102
#define TWEAK_WAIT_INFINITE (~0UL)
#define TWEAK_EVENT_MANUAL 1u
#define TWEAK_EVENT_SIGNALED 2u
#define TWEAK_TLS_FS 0
#define TWEAK_TLS_GS 1
#define TWEAK_EXIT_NORMAL 1
#define TWEAK_EXIT_FAULT 2
#define TWEAK_EXIT_KILLED 3
#define TWEAK_PROT_NONE 0
#define TWEAK_VM_COMMIT 1u
#define TWEAK_VM_STATE_FREE 1
#define TWEAK_VM_STATE_RESERVED 2
#define TWEAK_VM_STATE_COMMITTED 3
#define TWEAK_VM_TYPE_PRIVATE 2
#define TWEAK_VM_TYPE_SECTION 3
#define TWEAK_EXC_CONTINUE 0
#define TWEAK_EXC_TERMINATE 1

typedef struct {
    unsigned int size;
    unsigned int reason;
    long status;
    unsigned long detail;
    unsigned long id;
} TweakExitInfo;

typedef struct {
    unsigned long base, size, region_base, region_size;
    unsigned int state, prot, type, reserved;
} TweakVmInfo;

typedef struct {
    unsigned int size;
    unsigned int version;
    unsigned long vector, error_code, fault_address;
    unsigned long rip, rsp, rflags;
    unsigned long rax, rbx, rcx, rdx, rsi, rdi, rbp;
    unsigned long r8, r9, r10, r11, r12, r13, r14, r15;
    unsigned long reserved[2];
} TweakExceptionRecord;

long tweak_thread_create(void *entry, unsigned long stack, unsigned long arg, unsigned long flags,
                         unsigned long fs_base, unsigned long gs_base);
void tweak_thread_exit(long status);
/* Return address planted on new thread stacks: exits with the entry's return value. */
void tweak_thread_return(void);
long tweak_thread_self(void);
long tweak_tls_set(long which, unsigned long base);
unsigned long tweak_tls_get(long which);
long tweak_wait_one(long id, unsigned long timeout);
long tweak_wait_any(const long *ids, unsigned long count, unsigned long timeout);
long tweak_event_create(unsigned long flags);
long tweak_event_set(long id);
long tweak_event_reset(long id);
long tweak_sem_create(unsigned long initial, unsigned long max);
long tweak_sem_release(long id, unsigned long count);
long tweak_handle_dup(long id, unsigned long rights, long target_process);
long tweak_handle_info(long id);
long tweak_exit_info(long id, TweakExitInfo *out, unsigned long size);
long tweak_process_self(void);
long tweak_process_terminate(long id, long status);
long tweak_vm_reserve(unsigned long base, unsigned long size, unsigned long prot, unsigned long flags);
long tweak_vm_commit(unsigned long addr, unsigned long size, unsigned long prot);
long tweak_vm_decommit(unsigned long addr, unsigned long size);
long tweak_vm_release(unsigned long base);
long tweak_vm_protect(unsigned long addr, unsigned long size, unsigned long prot);
long tweak_vm_query(unsigned long addr, TweakVmInfo *out, unsigned long size);
long tweak_section_create(unsigned long size, unsigned long flags);
long tweak_section_map(long id, unsigned long base, unsigned long prot, unsigned long offset, unsigned long size);
long tweak_section_unmap(unsigned long base);
long tweak_exc_handler(void *entry);
long tweak_exc_return(TweakExceptionRecord *rec, unsigned long action);
long tweak_abi_info(unsigned long which);
/* Raw call with up to six arguments, for malformed-argument probes. */
long tweak_raw6(unsigned long num, unsigned long a0, unsigned long a1, unsigned long a2, unsigned long a3,
                unsigned long a4);

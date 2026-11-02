.section .text
.global tweak_write
.global tweak_yield
.global tweak_exit
.global tweak_map
.global tweak_handle
.global tweak_ticks
.global tweak_call
.global tweak_sleep
.global tweak_spawn
.global tweak_wait
.global tweak_anon
.global tweak_unmap
.global tweak_port
.global tweak_send
.global tweak_recv
.global tweak_abi
.global tweak_inherit

tweak_write:
    movq $0, %rax
    syscall
    ret

tweak_yield:
    movq $1, %rax
    syscall
    ret

tweak_exit:
    movq $2, %rax
    syscall
    jmp tweak_exit

tweak_map:
    movq $3, %rax
    syscall
    ret

tweak_handle:
    movq $4, %rax
    syscall
    ret

tweak_ticks:
    movq $5, %rax
    syscall
    ret

/* rdi = syscall number. Used to prove an unknown number is rejected. */
tweak_call:
    movq %rdi, %rax
    xorq %rdi, %rdi
    syscall
    ret

tweak_sleep:
    movq $6, %rax
    syscall
    ret

tweak_spawn:
    movq $7, %rax
    syscall
    ret

tweak_wait:
    movq $8, %rax
    syscall
    ret

tweak_anon:
    movq $9, %rax
    syscall
    ret

tweak_unmap:
    movq $10, %rax
    syscall
    ret

tweak_port:
    movq $11, %rax
    syscall
    ret

tweak_send:
    movq $12, %rax
    syscall
    ret

tweak_recv:
    movq $13, %rax
    syscall
    ret

tweak_abi:
    movq $14, %rax
    syscall
    ret

tweak_inherit:
    movq $15, %rax
    syscall
    ret

.section .note.GNU-stack, "", @progbits

.section .text
.global tweak_close
.global tweak_protect
.global tweak_dup_port
tweak_close:
    movq $16, %rax
    syscall
    ret
tweak_protect:
    movq $17, %rax
    syscall
    ret
tweak_dup_port:
    movq $18, %rax
    syscall
    ret

/* M4 stubs: SysV passes argument 3 in rcx, which SYSCALL clobbers; the
 * Tweak ABI takes it in r10. */
.macro TWEAKSYS name, num
.global \name
\name:
    movq %rcx, %r10
    movq $\num, %rax
    syscall
    ret
.endm

TWEAKSYS tweak_thread_create, 19
TWEAKSYS tweak_thread_self, 21
TWEAKSYS tweak_tls_set, 22
TWEAKSYS tweak_tls_get, 23
TWEAKSYS tweak_wait_one, 24
TWEAKSYS tweak_wait_any, 25
TWEAKSYS tweak_event_create, 26
TWEAKSYS tweak_event_set, 27
TWEAKSYS tweak_event_reset, 28
TWEAKSYS tweak_sem_create, 29
TWEAKSYS tweak_sem_release, 30
TWEAKSYS tweak_handle_dup, 31
TWEAKSYS tweak_handle_info, 32
TWEAKSYS tweak_exit_info, 33
TWEAKSYS tweak_process_self, 34
TWEAKSYS tweak_process_terminate, 35
TWEAKSYS tweak_vm_reserve, 36
TWEAKSYS tweak_vm_commit, 37
TWEAKSYS tweak_vm_decommit, 38
TWEAKSYS tweak_vm_release, 39
TWEAKSYS tweak_vm_protect, 40
TWEAKSYS tweak_vm_query, 41
TWEAKSYS tweak_section_create, 42
TWEAKSYS tweak_section_map, 43
TWEAKSYS tweak_section_unmap, 44
TWEAKSYS tweak_exc_handler, 45
TWEAKSYS tweak_exc_return, 46
TWEAKSYS tweak_abi_info, 47
TWEAKSYS tweak_handle_limit, 48
TWEAKSYS tweak_wait_multiple, 49
TWEAKSYS tweak_mutex_create, 50
TWEAKSYS tweak_mutex_release, 51
TWEAKSYS tweak_thread_suspend, 52
TWEAKSYS tweak_thread_resume, 53
TWEAKSYS tweak_thread_terminate, 54
TWEAKSYS tweak_thread_get_context, 55
TWEAKSYS tweak_thread_set_context, 56
TWEAKSYS tweak_apc_dispatcher, 57
TWEAKSYS tweak_apc_queue, 58
TWEAKSYS tweak_apc_return, 59
TWEAKSYS tweak_ns_create, 60
TWEAKSYS tweak_ns_open, 61
TWEAKSYS tweak_file_create, 62
TWEAKSYS tweak_file_read, 63
TWEAKSYS tweak_file_write, 64
TWEAKSYS tweak_file_query, 65
TWEAKSYS tweak_completion_create, 66
TWEAKSYS tweak_completion_post, 67
TWEAKSYS tweak_completion_get, 68
TWEAKSYS tweak_io_submit, 69
TWEAKSYS tweak_io_cancel, 70
TWEAKSYS tweak_fb_acquire, 71
TWEAKSYS tweak_input_open, 72
TWEAKSYS tweak_input_read, 73
TWEAKSYS tweak_term_create, 74
TWEAKSYS tweak_term_read, 75
TWEAKSYS tweak_term_write, 76
TWEAKSYS tweak_term_control, 77
TWEAKSYS tweak_term_query, 78
TWEAKSYS tweak_spawn_ex, 79
TWEAKSYS tweak_inherit_ex, 80
TWEAKSYS tweak_device_list, 81
TWEAKSYS tweak_device_claim, 82
TWEAKSYS tweak_device_config, 83
TWEAKSYS tweak_device_map_region, 84
TWEAKSYS tweak_device_irq, 85
TWEAKSYS tweak_dma_alloc, 86
TWEAKSYS tweak_dma_free, 87
TWEAKSYS tweak_device_reset, 88

.global tweak_thread_exit
tweak_thread_exit:
    movq $20, %rax
    syscall
    jmp tweak_thread_exit

.global tweak_thread_return
tweak_thread_return:
    movq %rax, %rdi
    jmp tweak_thread_exit

/* rdi = number, rsi.. = arguments 0..4 */
.global tweak_raw6
tweak_raw6:
    movq %rdi, %rax
    movq %rsi, %rdi
    movq %rdx, %rsi
    movq %rcx, %rdx
    movq %r8, %r10
    movq %r9, %r8
    syscall
    ret

.section .note.GNU-stack, "", @progbits

#include "tweak/task.h"
#include "tweak/arch.h"
#include "tweak/heap.h"
#include "tweak/panic.h"
#include "tweak/string.h"

enum { TASK_READY = 1, TASK_RUNNING = 2, TASK_DEAD = 3 };

typedef struct Task {
    u64 id;
    u32 state;
    char name[16];
    u64 rsp;
    u8 *stack;
    struct Task *next;
} Task;

#define TASK_CAP 8
#define TASK_STACK 16384

extern void task_entry_asm(void);

static Task g_tasks[TASK_CAP];
static u32 g_count;
static Task *g_current;

const char *task_current_name(void) {
    return g_current ? g_current->name : "none";
}

u64 task_current_id(void) {
    return g_current ? g_current->id : 0;
}

u32 task_count(void) {
    return g_count;
}

static Task *pick_next(Task *from) {
    Task *t = from->next ? from->next : from;
    for (u32 i = 0; i < g_count; i++) {
        if (t->state == TASK_READY || t->state == TASK_RUNNING) {
            return t;
        }
        t = t->next;
    }
    panic("no runnable task");
}

void task_init(void) {
    tweak_memset(g_tasks, 0, sizeof(g_tasks));
    Task *idle = &g_tasks[0];
    idle->id = 1;
    idle->state = TASK_RUNNING;
    tweak_strcpy(idle->name, "idle", sizeof(idle->name));
    idle->next = idle;
    g_current = idle;
    g_count = 1;
}

void task_spawn(const char *name, void (*entry)(void)) {
    if (g_count >= TASK_CAP) {
        panic("task table full");
    }
    if (entry == 0) {
        panic("task entry is null");
    }
    u8 *stack = kmalloc(TASK_STACK);
    if (!stack) {
        panic("task stack allocation failed");
    }
    u64 top = ((u64)stack + TASK_STACK) & ~15ULL;
    top -= 8; /* entry rsp must be 8 mod 16 after ret */
    Task *t = &g_tasks[g_count++];
    t->id = g_count;
    t->state = TASK_READY;
    tweak_strcpy(t->name, name ? name : "task", sizeof(t->name));
    t->stack = stack;
    t->rsp = arch_forge_stack(top, (u64)entry);
    t->next = g_current->next;
    g_current->next = t;
}

void task_yield(void) {
    arch_cli();
    Task *prev = g_current;
    Task *next = pick_next(prev);
    if (next == prev) {
        arch_sti();
        return;
    }
    if (prev->state == TASK_RUNNING) {
        prev->state = TASK_READY;
    }
    next->state = TASK_RUNNING;
    g_current = next;
    arch_switch(&prev->rsp, &next->rsp);
    arch_sti();
}

void task_exit(void) {
    if (g_current == 0 || g_current == &g_tasks[0]) {
        panic("idle task exited");
    }
    g_current->state = TASK_DEAD;
    task_yield();
    panic("resumed a dead task");
}

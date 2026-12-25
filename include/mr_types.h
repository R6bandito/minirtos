#ifndef MR_TYPES_H
#define MR_TYPES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mr_config.h"
#include "mr_err.h"

/* ==========================================================================
 * 1. Alignment & Static Storage Definition Helpers
 * ========================================================================== */

#if defined(__GNUC__) || defined(__clang__)
#define MR_ALIGNED_8 __attribute__((__aligned__(8)))
#else
#define MR_ALIGNED_8
#endif

/*
 * Underlying stack element type.
 * Using uint64_t naturally enforces 8-byte alignment required by Cortex-M AAPCS
 * across exception boundaries without relying on dynamic padding.
 */
typedef uint64_t mr_stack_elem_t;

/* Required byte alignment for task stack base and size. */
#define MR_STACK_ALIGN_BYTES    (sizeof(mr_stack_elem_t))

/* Compute number of 8-byte elements required to cover `bytes`. */
#define MR_STACK_ELEMS(bytes) \
    (((size_t)(bytes) + MR_STACK_ALIGN_BYTES - 1u) / MR_STACK_ALIGN_BYTES)

/* Declare an 8-byte aligned task stack array in caller storage. */
#define MR_STACK_DEFINE(name, bytes) \
    mr_stack_elem_t name[MR_STACK_ELEMS(bytes)] MR_ALIGNED_8

/* Declare an aligned static backing buffer for mr_mq_t fixed-slot ring storage. */
#define MR_MQ_BUF_DEFINE(name, msg_type, capacity) \
    msg_type name[(capacity)] MR_ALIGNED_8

/* ==========================================================================
 * 2. Tick & Timeout Constants
 * ========================================================================== */

typedef uint32_t mr_tick_t;

#define MR_NO_WAIT              ((mr_tick_t)0u)
#define MR_WAIT_FOREVER         ((mr_tick_t)0xFFFFFFFFu)

/*
 * Maximum finite delay/timeout allowed by modulo-2^32 half-space ordering:
 * (int32_t)(wake_tick - now_tick) > 0 requires timeout <= 0x7FFFFFFFu (~24.85 days @ 1kHz).
 */
#define MR_TICK_MAX_DELAY       ((mr_tick_t)0x7FFFFFFFu)

/*
 * Convert milliseconds (`ms` >= 1) to ticks with ceiling rounding + 1 extra
 * guard tick, ensuring physical elapsed delay is strictly >= `ms` even when
 * invoked immediately before a SysTick boundary (prevents 0.01ms early wakeup).
 */
#define MR_MS_TO_TICKS_AT_LEAST(ms) \
    ((mr_tick_t)(((((uint64_t)(ms) * (uint64_t)(MR_CFG_TICK_HZ)) + 999ULL) / 1000ULL) + 1ULL))

/* ==========================================================================
 * 3. Intrusive Queue Node & Wait Queue Head Layout
 * ========================================================================== */

/*
 * Doubly-linked circular intrusive list node (8 bytes on 32-bit targets).
 * Serves both as a sentinel list head and as an embedded member node inside TCBs
 * and mutexes. An unlinked node points to itself (prev == self && next == self).
 */
typedef struct mr_list_node {
    struct mr_list_node *prev;
    struct mr_list_node *next;
} mr_list_node_t;

/*
 * Unified kernel wait queue head (8 bytes on 32-bit targets).
 * Tasks blocked on semaphores, mutexes, or message queues link their
 * `tcb->sched_node` here ordered by `tcb->eff_prio` (0 highest, FIFO tie-break).
 */
typedef struct mr_waitq {
    mr_list_node_t list;
} mr_waitq_t;

/* ==========================================================================
 * 4. Task Control Block (TCB) Layout
 * ========================================================================== */

/* Task entry function signature. Returning safely triggers self-exit via LR trampoline. */
typedef void (*mr_task_fn_t)(void *arg);

/* Task lifecycle states. */
typedef enum {
    MR_TASK_STATE_TERMINATED = 0u,  /* Uninitialized or terminated; memory belongs to caller */
    MR_TASK_STATE_READY      = 1u,  /* Runnable and linked in ready_list[eff_prio] */
    MR_TASK_STATE_RUNNING    = 2u,  /* Currently executing (also at head of ready_list[eff_prio]) */
    MR_TASK_STATE_BLOCKED    = 3u,  /* Sleeping on tick_list and/or waiting on an mr_waitq_t */
    MR_TASK_STATE_DYING      = 4u   /* Self-deleting; awaiting PendSV PSP switch-off before release */
} mr_task_state_t;

/* 32-bit live task magic ("MRTK") paired with g_mr_all_tasks to prevent live TCB overwrite. */
#define MR_TASK_MAGIC_ALIVE     ((uint32_t)0x4D52544Bu)

/* Bottom-of-stack sentinel pattern placed at stack_base[0] during mr_task_init(). */
#define MR_STACK_CANARY_MAGIC   ((mr_stack_elem_t)0xDEADBEEFCAFEBABEULL)

/* Internal per-task schedule flags stored in mr_task_t.sched_flags. */
#define MR_TF_NONE              ((uint8_t)0u)
#define MR_TF_IDLE              ((uint8_t)(1u << 0)) /* Marks the built-in kernel Idle task */
#define MR_TF_MQ_URGENT         ((uint8_t)(1u << 1)) /* Blocked MQ sender is an urgent head-insert */

/*
 * Task Control Block (mr_task_t) — 92 bytes on 32-bit Cortex-M4, zero implicit padding.
 *
 * Storage belongs to the caller; do not read or mutate fields directly outside
 * minirtos kernel routines.
 *
 * HARD ABI CONTRACT FOR ASSEMBLY PORT:
 *   - `sp` MUST remain at byte offset 0.
 *   - `exc_return` sits immediately after `sp` as the Phase 2 FPU anchor.
 */
typedef struct mr_task {
    /* --- Group 0: Assembly Hard-ABI Context Zone --- */
    void               *sp;             /* [Offset 0] Saved top-of-stack pointer (PSP) */
    uint32_t            exc_return;     /* Saved EXC_RETURN (0xFFFFFFFDu; FPU anchor for Phase 2) */

    /* --- Group 1: Stack Boundary & Canary Zone --- */
    mr_stack_elem_t    *stack_base;     /* Lowest usable 8B-aligned stack address (canary slot) */
    size_t              stack_bytes;    /* Usable aligned stack capacity in bytes */

    /* --- Group 2: Lifecycle, Identity & Priority Zone --- */
    uint32_t            magic;          /* MR_TASK_MAGIC_ALIVE while registered; 0 when released */
    const char         *name;           /* Diagnostic ASCII task name (never NULL after init) */
    uint8_t             state;          /* mr_task_state_t value */
    uint8_t             base_prio;      /* Static assigned priority (0..30 user, 31 Idle) */
    uint8_t             eff_prio;       /* Effective priority (boosted <= base_prio under PI) */
    uint8_t             sched_flags;    /* Internal MR_TF_* flags */

    /* --- Group 3: Entry, Time-Slicing & Wakeup Handshake Zone --- */
    mr_task_fn_t        entry;          /* Task entry function */
    void               *arg;            /* User opaque entry argument */
    uint32_t            time_slice;     /* Configured round-robin quantum in ticks (>= 1) */
    uint32_t            slice_rem;      /* Remaining ticks in current quantum */
    mr_tick_t           wake_tick;      /* Absolute wakeup tick when linked in tick_list */
    mr_err_t            wait_err;       /* Unblock reason written by signaller or tick timeout */
    void               *wait_obj;       /* IPC object / waitq currently blocking this task */
    void               *wait_msg;       /* Direct message staging pointer during blocked MQ transfer */

    /* --- Group 4: Intrusive Queue Nodes (disjoint roles, zero dynamic allocation) --- */
    mr_list_node_t      sched_node;     /* Links into ready_list[eff_prio] OR waitq->list */
    mr_list_node_t      timer_node;     /* Links into global sorted tick_list during delay/timeout */
    mr_list_node_t      all_node;       /* Links into global live task registry g_mr_all_tasks */
    mr_list_node_t      held_mutex_list;/* List head of all mr_mutex_t currently owned by this task */
} mr_task_t;

/* ==========================================================================
 * 5. Kernel Lifecycle, Hooks & IPC Control Block Layouts
 * ========================================================================== */

/* Kernel global execution state. */
typedef enum {
    MR_KERNEL_STATE_UNINIT  = 0u,   /* Prior to mr_kernel_init() */
    MR_KERNEL_STATE_INITED  = 1u,   /* Initialized; pre-start task/IPC setup allowed */
    MR_KERNEL_STATE_RUNNING = 2u    /* Scheduler active after mr_kernel_start() */
} mr_kernel_state_t;

/* Asynchronous or unrecoverable kernel fault codes delivered to mr_panic_hook_t. */
typedef enum {
    MR_PANIC_NONE            = 0u,
    MR_PANIC_STACK_OVERFLOW  = 1u,  /* Bottom-of-stack canary corrupted */
    MR_PANIC_EXIT_WITH_MUTEX = 2u,  /* Task called mr_task_exit()/returned while holding mutex */
    MR_PANIC_INVARIANT       = 3u,  /* Kernel invariant audit detected structural corruption */
    MR_PANIC_INTERNAL        = 4u   /* Unrecoverable internal state violation */
} mr_panic_reason_t;

/* User-installable fatal fault callback (must not return to normal scheduling). */
typedef void (*mr_panic_hook_t)(mr_panic_reason_t reason, const mr_task_t *fault_task);

/* Optional Idle task background callback (e.g. __WFI(); MUST NOT invoke blocking APIs). */
typedef void (*mr_idle_hook_t)(void);

/* 32-bit IPC initialization magic tags ("MRSM", "MRMX", "MRMQ"). */
#define MR_SEM_MAGIC_INIT       ((uint32_t)0x4D52534Du)
#define MR_MUTEX_MAGIC_INIT     ((uint32_t)0x4D524D58u)
#define MR_MQ_MAGIC_INIT        ((uint32_t)0x4D524D51u)

/*
 * Counting / Binary Semaphore Control Block — 20 bytes on 32-bit Cortex-M4.
 */
typedef struct mr_sem {
    uint32_t            magic;          /* MR_SEM_MAGIC_INIT when initialized; 0 after deinit */
    uint32_t            count;          /* Current available token count (0 .. max_count) */
    uint32_t            max_count;      /* Ceiling count (>= 1; binary semaphore uses 1) */
    mr_waitq_t          waitq;          /* Tasks blocked in mr_sem_take(), ordered by eff_prio */
} mr_sem_t;

/*
 * Non-Recursive Priority-Inheritance Mutex Control Block — 24 bytes on 32-bit Cortex-M4.
 */
typedef struct mr_mutex {
    uint32_t            magic;          /* MR_MUTEX_MAGIC_INIT when initialized; 0 after deinit */
    mr_task_t          *owner;          /* Current lock owner task, or NULL when unlocked */
    mr_waitq_t          waitq;          /* Tasks blocked in mr_mutex_lock(), ordered by eff_prio */
    mr_list_node_t      held_node;      /* Links into owner->held_mutex_list while locked */
} mr_mutex_t;

/*
 * Fixed-Slot Ring-Buffer Message Queue Control Block — 36 bytes on 32-bit Cortex-M4.
 * Ring invariant (even across mr_mq_send_urgent head retreats):
 *   (head + count) % capacity == tail, with 0 <= count <= capacity.
 */
typedef struct mr_mq {
    uint32_t            magic;          /* MR_MQ_MAGIC_INIT when initialized; 0 after deinit */
    uint8_t            *buf;            /* Caller-provided backing buffer (msg_size * capacity) */
    uint32_t            msg_size;       /* Byte size of a single message slot (>= 1) */
    uint16_t            capacity;       /* Total number of message slots (1 .. 65535) */
    uint16_t            head;           /* Slot index of next message to dequeue */
    uint16_t            tail;           /* Slot index of next normal FIFO enqueue */
    uint16_t            count;          /* Number of currently buffered messages */
    mr_waitq_t          recv_waitq;     /* Tasks blocked waiting to receive on empty queue */
    mr_waitq_t          send_waitq;     /* Tasks blocked waiting to send on full queue */
} mr_mq_t;

/* Compile-time ABI and alignment invariants. */
MR_STATIC_ASSERT(sizeof(mr_stack_elem_t) == 8u, stack_elem_must_be_8_bytes);
MR_STATIC_ASSERT(offsetof(mr_task_t, sp) == 0u, tcb_sp_must_be_at_offset_0);

#endif /* MR_TYPES_H */

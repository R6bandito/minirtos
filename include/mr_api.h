#ifndef MR_API_H
#define MR_API_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mr_config.h"
#include "mr_err.h"
#include "mr_types.h"
#include "mr_port.h"

/*
 * minirtos Public API (Step 2-A batch: Kernel state, hooks & concurrency locks).
 * Full contract matrix and error code specifications: doc/manual.md.
 */

/* ==========================================================================
 * 1. Kernel Lifecycle State & System Hooks
 * ========================================================================== */

/* Initialize kernel global queues and built-in static Idle task (prio 31). */
mr_err_t          mr_kernel_init(void);

/* Select highest-priority ready task and start scheduling. */
mr_err_t          mr_kernel_start(void);

/* Query current kernel lifecycle state (UNINIT / INITED / RUNNING). */
mr_kernel_state_t mr_kernel_get_state(void);

/* Register optional fatal fault callback (pass NULL to restore halt default). */
void              mr_panic_hook_set(mr_panic_hook_t hook);

/* Register optional Idle task callback (e.g. __WFI(); MUST NOT block). */
void              mr_idle_hook_set(mr_idle_hook_t hook);

/* ==========================================================================
 * 2. Two-Level Concurrency Protection
 * ========================================================================== */

/*
 * Level 1 — Hard critical section (thread & managed ISR safe, nestable).
 * Uses caller-local `mr_irq_state_t` (BASEPRI save/restore on Cortex-M4),
 * structurally matching minibuf's MB_CRIT_ENTER/EXIT pattern.
 */
mr_irq_state_t    mr_irq_save(void);
void              mr_irq_restore(mr_irq_state_t state);

/* Return true when executing inside an interrupt/exception handler (IPSR != 0). */
bool              mr_in_isr(void);

/*
 * Level 2 — Scheduler lock (thread-only, nestable, interrupts stay ENABLED).
 * Freezes task preemption without raising BASEPRI; deferred reschedule fires
 * when the outermost mr_sched_unlock() drops nesting back to 0.
 * Errors: MR_ERR_ISR_CTX, MR_ERR_STATE (kernel not RUNNING or unlock underflow).
 */
mr_err_t          mr_sched_lock(void);
mr_err_t          mr_sched_unlock(void);

/* ==========================================================================
 * 3. Task Lifecycle, Scheduling & Diagnostics (Step 2-C)
 * ========================================================================== */

/*
 * Initialize and enqueue a caller-owned task control block and 8B-aligned stack.
 * Errors: MR_ERR_ISR_CTX, MR_ERR_STATE, MR_ERR_INVAL, MR_ERR_BUSY,
 *         MR_ERR_ALIGN, MR_ERR_SIZE.
 */
mr_err_t          mr_task_init(mr_task_t       *task,
                               const char      *name,
                               mr_task_fn_t     entry,
                               void            *arg,
                               uint8_t          prio,
                               mr_stack_elem_t *stack_buf,
                               size_t           stack_bytes,
                               uint32_t         time_slice);

/*
 * Delete ANOTHER task synchronously (caller-owned memory returns immediately
 * upon MR_OK). Refuses self-delete, Idle task, and tasks holding mutexes.
 * Errors: MR_ERR_ISR_CTX, MR_ERR_INVAL, MR_ERR_STATE, MR_ERR_BUSY.
 */
mr_err_t          mr_task_delete(mr_task_t *task);

/* Self-delete current task (transitions to DYING; memory returns post-PendSV). */
void              mr_task_exit(void);

/* Cooperatively yield CPU to the next peer at the same priority level. */
mr_err_t          mr_task_yield(void);

/* Return pointer to currently executing TCB, or NULL before kernel start. */
mr_task_t        *mr_task_self(void);

/* Query task lifecycle state (returns TERMINATED if `task == NULL`). */
mr_task_state_t   mr_task_get_state(const mr_task_t *task);

/* Check bottom-of-stack magic canary (MR_OK / MR_ERR_STATE / MR_ERR_INVAL). */
mr_err_t          mr_task_check_stack_canary(const mr_task_t *task);

/* ==========================================================================
 * 4. System Tick & Relative Task Delay (Step 4)
 * ========================================================================== */

/*
 * Decoupled system tick heartbeat (safe to call from SysTick_Handler alongside
 * HAL_IncTick, a hardware timer ISR, LPTIM wake, or host_test loops).
 * Early-returns safely before kernel reaches MR_KERNEL_STATE_RUNNING.
 */
void              mr_tick_isr(void);

/* Return current monotonic 32-bit tick counter (wraps cleanly modulo 2^32). */
mr_tick_t         mr_tick_get(void);

/*
 * Block current task for `ticks` ticks (1 .. MR_TICK_MAX_DELAY).
 * Passing `ticks == 0` delegates to mr_task_yield().
 * Use MR_MS_TO_TICKS_AT_LEAST(ms) for guaranteed >= ms millisecond sleeps.
 * Errors: MR_ERR_ISR_CTX, MR_ERR_INVAL, MR_ERR_STATE.
 */
mr_err_t          mr_task_delay(mr_tick_t ticks);

/* ==========================================================================
 * 5. Counting / Binary Semaphore (Step 5-B)
 * ========================================================================== */

mr_err_t          mr_sem_init(mr_sem_t *sem, uint32_t init_count, uint32_t max_count);
mr_err_t          mr_sem_deinit(mr_sem_t *sem);
mr_err_t          mr_sem_take(mr_sem_t *sem, mr_tick_t timeout);
mr_err_t          mr_sem_give(mr_sem_t *sem);
mr_err_t          mr_sem_give_from_isr(mr_sem_t *sem);
mr_err_t          mr_sem_get_count(const mr_sem_t *sem, uint32_t *out_count);

/* ==========================================================================
 * 6. Fixed-Slot Ring Message Queue & Zero-Copy Mailbox (Step 5-C)
 *
 * Tip: To use as a pointer mailbox (RT-Thread style), initialize with
 * `msg_size = sizeof(void *)` and pass pointer addresses into send/recv.
 * ========================================================================== */

mr_err_t          mr_mq_init(mr_mq_t *mq, void *msg_buf, uint32_t msg_size, uint16_t capacity);
mr_err_t          mr_mq_deinit(mr_mq_t *mq);

mr_err_t          mr_mq_send(mr_mq_t *mq, const void *msg, mr_tick_t timeout);
mr_err_t          mr_mq_send_urgent(mr_mq_t *mq, const void *msg, mr_tick_t timeout);
mr_err_t          mr_mq_recv(mr_mq_t *mq, void *out_msg, mr_tick_t timeout);

mr_err_t          mr_mq_send_from_isr(mr_mq_t *mq, const void *msg);
mr_err_t          mr_mq_send_urgent_from_isr(mr_mq_t *mq, const void *msg);
mr_err_t          mr_mq_recv_from_isr(mr_mq_t *mq, void *out_msg);
mr_err_t          mr_mq_get_count(const mr_mq_t *mq, uint16_t *out_count);

/* ==========================================================================
 * 7. Debug Invariant Audit (MR_CFG_CHECK_LEVEL >= 2)
 * ========================================================================== */

#if (MR_CFG_CHECK_LEVEL >= 2)
mr_err_t          mr_debug_verify_invariants(void);
mr_err_t          mr_debug_verify_mq(const mr_mq_t *mq);
#endif

#endif /* MR_API_H */

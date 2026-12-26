#include "minirtos.h"
#include "mr_internal.h"

/*
 * Target-specific 32-bit ABI size sanity checks on ARM Cortex-M:
 *   - mr_list_node_t   : 8 bytes
 *   - mr_waitq_t       : 8 bytes
 *   - mr_ready_queue_t : 4 + 32 * 8 = 260 bytes
 *   - mr_task_t        : 92 bytes (zero implicit padding holes)
 *   - mr_sem_t         : 20 bytes
 *   - mr_mutex_t       : 24 bytes
 *   - mr_mq_t          : 36 bytes
 */
#if defined(__ARM_EABI__) && (UINTPTR_MAX == 0xFFFFFFFFu)
MR_STATIC_ASSERT(sizeof(mr_list_node_t) == 8u, cm4_list_node_8_bytes);
MR_STATIC_ASSERT(sizeof(mr_waitq_t) == 8u, cm4_waitq_8_bytes);
MR_STATIC_ASSERT(sizeof(mr_ready_queue_t) == 260u, cm4_ready_queue_260_bytes);
MR_STATIC_ASSERT(offsetof(mr_task_t, exc_return) == 4u, cm4_tcb_exc_return_offset_4);
MR_STATIC_ASSERT(sizeof(mr_task_t) == 92u, cm4_tcb_exact_92_bytes);
MR_STATIC_ASSERT(sizeof(mr_sem_t) == 20u, cm4_sem_exact_20_bytes);
MR_STATIC_ASSERT(sizeof(mr_mutex_t) == 24u, cm4_mutex_exact_24_bytes);
MR_STATIC_ASSERT(sizeof(mr_mq_t) == 36u, cm4_mq_exact_36_bytes);
#endif

/* ==========================================================================
 * Kernel Global State Instances (~652B total static .bss with Idle in Step 2-B)
 * ========================================================================== */

mr_task_t * volatile        g_mr_curr_tcb        = NULL;
mr_task_t * volatile        g_mr_next_tcb        = NULL;

mr_ready_queue_t            g_mr_readyq;
mr_list_node_t              g_mr_tick_list;
mr_list_node_t              g_mr_all_tasks;

volatile mr_tick_t          g_mr_tick            = 0u;
volatile uint32_t           g_mr_sched_lock_nest = 0u;
volatile bool               g_mr_need_resched    = false;
volatile mr_kernel_state_t  g_mr_kernel_state    = MR_KERNEL_STATE_UNINIT;

mr_panic_hook_t             g_mr_panic_hook      = NULL;
mr_idle_hook_t              g_mr_idle_hook       = NULL;

/* ==========================================================================
 * Diagnostics & Error Strings
 * ========================================================================== */

const char *mr_err_str(mr_err_t err) {
    switch (err) {
    case MR_OK:              return "MR_OK";
    case MR_ERR_INVAL:       return "MR_ERR_INVAL";
    case MR_ERR_ALIGN:       return "MR_ERR_ALIGN";
    case MR_ERR_SIZE:        return "MR_ERR_SIZE";
    case MR_ERR_BUSY:        return "MR_ERR_BUSY";
    case MR_ERR_STATE:       return "MR_ERR_STATE";
    case MR_ERR_TIMEOUT:     return "MR_ERR_TIMEOUT";
    case MR_ERR_WOULD_BLOCK: return "MR_ERR_WOULD_BLOCK";
    case MR_ERR_FULL:        return "MR_ERR_FULL";
    case MR_ERR_EMPTY:       return "MR_ERR_EMPTY";
    case MR_ERR_DEADLOCK:    return "MR_ERR_DEADLOCK";
    case MR_ERR_NOT_OWNER:   return "MR_ERR_NOT_OWNER";
    case MR_ERR_ISR_CTX:     return "MR_ERR_ISR_CTX";
    default:                 return "MR_ERR_UNKNOWN";
    }
}

/* ==========================================================================
 * Kernel Lifecycle State & System Hooks
 * ========================================================================== */

mr_kernel_state_t mr_kernel_get_state(void) {
    return g_mr_kernel_state;
}

void mr_panic_hook_set(mr_panic_hook_t hook) {
    mr_irq_state_t state = mr_port_irq_save();
    g_mr_panic_hook = hook;
    mr_port_irq_restore(state);
}

void mr_idle_hook_set(mr_idle_hook_t hook) {
    mr_irq_state_t state = mr_port_irq_save();
    g_mr_idle_hook = hook;
    mr_port_irq_restore(state);
}

void mr_panic(mr_panic_reason_t reason, const mr_task_t *fault_task) {
    /* Freeze RTOS-managed interrupts immediately to preserve crash state. */
    (void)mr_port_irq_save();
    if (g_mr_panic_hook != NULL) {
        g_mr_panic_hook(reason, fault_task);
    }
    mr_port_halt();
}

/* ==========================================================================
 * Two-Level Concurrency Protection
 * ========================================================================== */

mr_irq_state_t mr_irq_save(void) {
    return mr_port_irq_save();
}

void mr_irq_restore(mr_irq_state_t state) {
    mr_port_irq_restore(state);
}

bool mr_in_isr(void) {
    return mr_port_is_in_isr();
}

mr_err_t mr_sched_lock(void) {
    mr_irq_state_t state;
    if (mr_port_is_in_isr()) 
        return MR_ERR_ISR_CTX;
    state = mr_port_irq_save();
    if ((g_mr_kernel_state != MR_KERNEL_STATE_RUNNING) || (g_mr_sched_lock_nest == UINT32_MAX)) {
        mr_port_irq_restore(state);
        return MR_ERR_STATE;
    }
    g_mr_sched_lock_nest++;
    mr_port_irq_restore(state);

    return MR_OK;
}

mr_err_t mr_sched_unlock(void) {
    mr_irq_state_t state;
    if (mr_port_is_in_isr()) 
        return MR_ERR_ISR_CTX;

    state = mr_port_irq_save();
    if ((g_mr_kernel_state != MR_KERNEL_STATE_RUNNING) || (g_mr_sched_lock_nest == 0u)) {
        mr_port_irq_restore(state);
        return MR_ERR_STATE;
    }

    g_mr_sched_lock_nest--;
    if ((g_mr_sched_lock_nest == 0u) && g_mr_need_resched) {
        g_mr_need_resched = false;
        /* Re-arbitrate from the live ready bitmap so stale debt cancels cleanly
         * if the higher-priority task blocked/exited again before unlock. */
        mr_sched_reschedule();
    }

    mr_port_irq_restore(state);
    return MR_OK;
}

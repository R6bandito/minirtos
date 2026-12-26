#include "minirtos.h"
#include "mr_internal.h"

/* ==========================================================================
 * Built-in Static Idle Task (exclusively occupies lowest priority 31)
 * ========================================================================== */

MR_STATIC_ASSERT((MR_CFG_IDLE_STACK_BYTES >= MR_PORT_MIN_STACK_BYTES),
                 idle_stack_must_meet_min_bytes);
MR_STATIC_ASSERT(((MR_CFG_IDLE_STACK_BYTES % MR_STACK_ALIGN_BYTES) == 0u),
                 idle_stack_must_be_8_byte_aligned);

static mr_task_t       s_idle_tcb;
static mr_stack_elem_t s_idle_stack[MR_STACK_ELEMS(MR_CFG_IDLE_STACK_BYTES)]
                       MR_ALIGNED_8 MR_CFG_ATTR_IDLE_STACK;

static void mr_idle_entry(void *arg) {
    (void)arg;
    for (;;) {
        if (g_mr_idle_hook != NULL) {
            g_mr_idle_hook();
        }
    }
}

void mr_task_exit_trampoline(void) {
    /* Full self-exit (mr_task_exit) replaces this fallback in Step 2-C. */
    mr_panic(MR_PANIC_INTERNAL, g_mr_curr_tcb);
}

const mr_task_t *mr_sched_get_idle_tcb(void) {
    return &s_idle_tcb;
}

/* Check whether `task` is currently registered on `g_mr_all_tasks`. */
static bool task_in_all_list(const mr_task_t *task)
{
    const mr_list_node_t *pos = g_mr_all_tasks.next;
    while (pos != &g_mr_all_tasks) {
        const mr_task_t *cur = MR_CONTAINER_OF(pos, mr_task_t, all_node);
        if (cur == task) {
            return true;
        }
        pos = pos->next;
    }
    return false;
}

/* Check whether `task` is genuinely live (safe against random dirty RAM). */
static bool task_is_live(const mr_task_t *task) {
    if (task->magic != MR_TASK_MAGIC_ALIVE) 
        return false;
    return (task == g_mr_curr_tcb) || task_in_all_list(task);
}

/* ==========================================================================
 * Internal TCB Population Helper (shared by Idle & mr_task_init)
 * ========================================================================== */

static void sched_init_tcb_and_enqueue(mr_task_t       *task,
                                       const char      *name,
                                       mr_task_fn_t     entry,
                                       void            *arg,
                                       uint8_t          prio,
                                       mr_stack_elem_t *stack_buf,
                                       size_t           stack_bytes,
                                       uint32_t         time_slice,
                                       uint8_t          sched_flags)
{
    /* Write bottom-of-stack canary before preparing top-of-stack frame. */
    stack_buf[0] = MR_STACK_CANARY_MAGIC;

    task->sp          = mr_port_stack_init(stack_buf,
                                           stack_bytes,
                                           entry,
                                           arg,
                                           mr_task_exit_trampoline);
    task->exc_return  = 0xFFFFFFFDu; /* Thread Mode, PSP, basic frame (FPU anchor) */
    task->stack_base  = stack_buf;
    task->stack_bytes = stack_bytes;

    task->magic       = MR_TASK_MAGIC_ALIVE;
    task->name        = (name != NULL) ? name : "noname";
    task->state       = (uint8_t)MR_TASK_STATE_READY;
    task->base_prio   = prio;
    task->eff_prio    = prio;
    task->sched_flags = sched_flags;

    task->entry       = entry;
    task->arg         = arg;
    task->time_slice  = time_slice;
    task->slice_rem   = time_slice;
    task->wake_tick   = 0u;
    task->wait_err    = MR_OK;
    task->wait_obj    = NULL;
    task->wait_msg    = NULL;

    mr_list_init(&task->sched_node);
    mr_list_init(&task->timer_node);
    mr_list_init(&task->all_node);
    mr_list_init(&task->held_mutex_list);

    mr_list_insert_tail(&g_mr_all_tasks, &task->all_node);
    mr_readyq_insert_tail(&g_mr_readyq, task);
}

/* ==========================================================================
 * Kernel Initialization & First-Task Launch
 * ========================================================================== */

mr_err_t mr_kernel_init(void) {
    mr_irq_state_t state;
    if (mr_port_is_in_isr()) 
        return MR_ERR_ISR_CTX;
    state = mr_port_irq_save();
    if (g_mr_kernel_state == MR_KERNEL_STATE_RUNNING) {
        mr_port_irq_restore(state);
        return MR_ERR_STATE;
    }

    g_mr_curr_tcb        = NULL;
    g_mr_next_tcb        = NULL;
    g_mr_tick            = 0u;
    g_mr_sched_lock_nest = 0u;
    g_mr_need_resched    = false;

    mr_readyq_init(&g_mr_readyq);
    mr_list_init(&g_mr_tick_list);
    mr_list_init(&g_mr_all_tasks);

    sched_init_tcb_and_enqueue(&s_idle_tcb,
                               "idle",
                               mr_idle_entry,
                               NULL,
                               MR_PRIO_IDLE,
                               s_idle_stack,
                               sizeof(s_idle_stack),
                               MR_CFG_DEFAULT_TIME_SLICE,
                               MR_TF_IDLE);

    g_mr_kernel_state = MR_KERNEL_STATE_INITED;
    mr_port_irq_restore(state);
    return MR_OK;
}

mr_err_t mr_kernel_start(void) {
    mr_irq_state_t state;
    mr_task_t     *first;
    if (mr_port_is_in_isr()) 
        return MR_ERR_ISR_CTX;

    state = mr_port_irq_save();
    if (g_mr_kernel_state != MR_KERNEL_STATE_INITED) {
        mr_port_irq_restore(state);
        return MR_ERR_STATE;
    }

    first = mr_readyq_peek_highest(&g_mr_readyq);
    if (first == NULL) {
        mr_panic(MR_PANIC_INTERNAL, NULL);
        mr_port_irq_restore(state);
        return MR_ERR_STATE;
    }

    first->state      = (uint8_t)MR_TASK_STATE_RUNNING;
    g_mr_curr_tcb     = first;
    g_mr_next_tcb     = first;
    g_mr_kernel_state = MR_KERNEL_STATE_RUNNING;

    /* Does not return on Cortex-M4 (SVC 0 enters Thread PSP with BASEPRI=0).
     * On host_test simulation it returns cleanly so tests can step forward. */
    mr_port_start_first_task();
    mr_port_irq_restore(state);
    return MR_OK;
}

/* ==========================================================================
 * Dual-Pointer Scheduler Arbitration & Context Switch Handover
 * ========================================================================== */

void mr_sched_reschedule(void) {
    mr_task_t *top;
    if (g_mr_kernel_state != MR_KERNEL_STATE_RUNNING) 
        return;
    top = mr_readyq_peek_highest(&g_mr_readyq);
    if (top == NULL) {
        mr_panic(MR_PANIC_INTERNAL, g_mr_curr_tcb);
        return;
    }

    /* Always refresh target pointer; NEVER overwrite g_mr_curr_tcb here. */
    g_mr_next_tcb = top;

    if (g_mr_sched_lock_nest > 0u) {
        g_mr_need_resched = (top != g_mr_curr_tcb);
        return;
    }
    if (top != g_mr_curr_tcb) 
        mr_port_yield();
}

void mr_sched_switch_context(void) {
    mr_task_t *old_tcb = g_mr_curr_tcb;
    mr_task_t *new_tcb = g_mr_next_tcb;

    if (new_tcb == NULL) {
        mr_panic(MR_PANIC_INTERNAL, old_tcb);
        return;
    }

    if (old_tcb != NULL) {
#if (MR_CFG_CHECK_STACK_CANARY != 0)
        if ((old_tcb->stack_base != NULL) && (old_tcb->stack_base[0] != MR_STACK_CANARY_MAGIC)) {
            mr_panic(MR_PANIC_STACK_OVERFLOW, old_tcb);
            return;
        }
#endif
        if (old_tcb->state == (uint8_t)MR_TASK_STATE_DYING) {
            if (old_tcb == new_tcb) {
                mr_panic(MR_PANIC_INTERNAL, old_tcb);
                return;
            }
            /* PSP has already moved off old_tcb's stack on hardware. */
            old_tcb->magic = 0u;
            old_tcb->state = (uint8_t)MR_TASK_STATE_TERMINATED;
        } else if (old_tcb->state == (uint8_t)MR_TASK_STATE_RUNNING) {
            /* Preempted or rotated: intentionally preserve old_tcb->slice_rem. */
            old_tcb->state = (uint8_t)MR_TASK_STATE_READY;
        }
    }

    new_tcb->state = (uint8_t)MR_TASK_STATE_RUNNING;
    g_mr_curr_tcb  = new_tcb;
}

/* ==========================================================================
 * Task Lifecycle Management (Step 2-C)
 * ========================================================================== */

mr_err_t mr_task_init(mr_task_t       *task,
                      const char      *name,
                      mr_task_fn_t     entry,
                      void            *arg,
                      uint8_t          prio,
                      mr_stack_elem_t *stack_buf,
                      size_t           stack_bytes,
                      uint32_t         time_slice)
{
    mr_irq_state_t state;
    uint32_t       slice;

    /* Context & kernel lifecycle validation */
    if (mr_port_is_in_isr()) 
        return MR_ERR_ISR_CTX;

    /* Basic parameter & user priority range check (31 reserved for Idle) */
    if ((task == NULL) || (entry == NULL) || (stack_buf == NULL) || (prio > MR_PRIO_USER_MAX)) 
        return MR_ERR_INVAL;
    slice = (time_slice == 0u) ? MR_CFG_DEFAULT_TIME_SLICE : time_slice;

    state = mr_port_irq_save();
    if (g_mr_kernel_state == MR_KERNEL_STATE_UNINIT) {
        mr_port_irq_restore(state);
        return MR_ERR_STATE;
    }

    /* Prevent overwriting live or DYING tasks (dirty-RAM safe via g_mr_all_tasks) */
    if (task_is_live(task)) {
        mr_port_irq_restore(state);
        return MR_ERR_BUSY;
    }

    /* Strict 8-byte stack alignment & minimum capacity enforcement */
    if ((((uintptr_t)stack_buf & (MR_STACK_ALIGN_BYTES - 1u)) != 0u) || ((stack_bytes & (MR_STACK_ALIGN_BYTES - 1u)) != 0u)) {
        mr_port_irq_restore(state);
        return MR_ERR_ALIGN;
    }

    if (stack_bytes < MR_PORT_MIN_STACK_BYTES) {
        mr_port_irq_restore(state);
        return MR_ERR_SIZE;
    }

    /* Plant canary, build fake frame, link into registries & arbitrate */
    sched_init_tcb_and_enqueue(task, name, entry, arg,
                                prio, stack_buf, stack_bytes, slice, MR_TF_NONE);

    /* Safe no-op before mr_kernel_start(); preempts if RUNNING & higher prio. */
    mr_sched_reschedule();
    mr_port_irq_restore(state);
    return MR_OK;
}

mr_err_t mr_task_delete(mr_task_t *task) {
    mr_irq_state_t state;

    if (mr_port_is_in_isr()) 
        return MR_ERR_ISR_CTX;
    if ((task == NULL) || (task == &s_idle_tcb)) 
        return MR_ERR_INVAL;

    state = mr_port_irq_save();
    if (g_mr_kernel_state == MR_KERNEL_STATE_UNINIT) {
        mr_port_irq_restore(state);
        return MR_ERR_STATE;
    }

    if (!task_is_live(task) || (task->state == (uint8_t)MR_TASK_STATE_DYING)) {
        mr_port_irq_restore(state);
        return MR_ERR_STATE;
    }

    /* Reject self-deletion (caller MUST use mr_task_exit to avoid freeing active PSP). */
    if (task == g_mr_curr_tcb) {
        mr_port_irq_restore(state);
        return MR_ERR_BUSY;
    }

    /* Reject deleting a task that still owns one or more mutexes. */
    if (!mr_list_empty(&task->held_mutex_list)) {
        mr_port_irq_restore(state);
        return MR_ERR_BUSY;
    }

    /* Step 6 hook: if blocked on a mutex, trigger owner PI priority recalculation. */

    /* By Invariant I3 (and `task != g_mr_curr_tcb` above), only READY or BLOCKED
     * can legitimately reach here. Unlink from ready queue (updates bitmap) or
     * wait queue (idempotent). Anything else indicates state corruption. */
    if (task->state == (uint8_t)MR_TASK_STATE_READY) {
        mr_readyq_remove(&g_mr_readyq, task);
    } else if (task->state == (uint8_t)MR_TASK_STATE_BLOCKED) {
        mr_list_remove(&task->sched_node);
    } else {
        mr_panic(MR_PANIC_INTERNAL, task);
        mr_port_irq_restore(state);
        return MR_ERR_STATE;
    }

    mr_list_remove(&task->timer_node);
    mr_list_remove(&task->all_node);

    task->wait_obj = NULL;
    task->wait_msg = NULL;
    task->wait_err = MR_OK;

    /* Ownership returns to caller immediately upon MR_OK return. */
    task->magic    = 0u;
    task->state    = (uint8_t)MR_TASK_STATE_TERMINATED;

    /* Re-arbitrate (also clears stale sched_lock debt if a pending winner was deleted). */
    mr_sched_reschedule();
    mr_port_irq_restore(state);
    return MR_OK;
}

/* --- Step 2-C part 2 framework stubs (to be implemented next) --- */

void mr_task_exit(void)
{
    /* TODO(Step 2-C.2): check held_mutex_list, transition to DYING, reschedule. */
    mr_panic(MR_PANIC_INTERNAL, g_mr_curr_tcb);
}

mr_err_t mr_task_yield(void)
{
    /* TODO(Step 2-C.2): validate context/lock, rotate ready list, reset slice, reschedule. */
    return MR_ERR_STATE;
}

mr_task_t *mr_task_self(void)
{
    /* TODO(Step 2-C.2): finalize self query contract. */
    return g_mr_curr_tcb;
}

mr_task_state_t mr_task_get_state(const mr_task_t *task)
{
    /* TODO(Step 2-C.2): add dirty-RAM safe liveness check before reading state. */
    if (task == NULL) {
        return MR_TASK_STATE_TERMINATED;
    }
    return (mr_task_state_t)task->state;
}

mr_err_t mr_task_check_stack_canary(const mr_task_t *task)
{
    /* TODO(Step 2-C.2): validate liveness & compare stack_base[0] with MR_STACK_CANARY_MAGIC. */
    (void)task;
    return MR_ERR_STATE;
}

#if (MR_CFG_CHECK_LEVEL >= 2)
mr_err_t mr_debug_verify_invariants(void)
{
    /* TODO(Step 2-C.2): audit invariants I1..I5 across readyq, Idle, curr, nodes & canaries. */
    return MR_OK;
}
#endif

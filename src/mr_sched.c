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
    /* Entry point placed in initial LR: returning from task entry triggers self-exit. */
    mr_task_exit();
}

const mr_task_t *mr_sched_get_idle_tcb(void) {
    return &s_idle_tcb;
}

/* Check whether `task` is currently registered on `g_mr_all_tasks`. */
static bool task_in_all_list(const mr_task_t *task) {
    const mr_list_node_t *pos = g_mr_all_tasks.next;
    while (pos != &g_mr_all_tasks) {
        const mr_task_t *cur = MR_CONTAINER_OF(pos, mr_task_t, all_node);
        if (cur == task) 
            return true;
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

void mr_task_exit(void) {
    mr_irq_state_t state;
    mr_task_t     *self;

    if (mr_port_is_in_isr()) {      /* Not Allowed in ISR. */
        mr_panic(MR_PANIC_INTERNAL, g_mr_curr_tcb);
        return;
    }

    state = mr_port_irq_save();
    self  = g_mr_curr_tcb;

    /* Idle task, unstarted kernel, double-exit DYING, or non-RUNNING state are illegal. */
    if ((g_mr_kernel_state != MR_KERNEL_STATE_RUNNING) || (self == NULL) ||
            (self == &s_idle_tcb) || (self->state != (uint8_t)MR_TASK_STATE_RUNNING)) {
        mr_panic(MR_PANIC_INTERNAL, self);
        mr_port_irq_restore(state);
        return;
    }

    /* Exiting with scheduler locked would strand a DYING task off the ready queue. */
    if (g_mr_sched_lock_nest > 0u) {
        mr_panic(MR_PANIC_INTERNAL, self);
        mr_port_irq_restore(state);
        return;
    }

    /* Holding a mutex on self-exit violates data-invariant safety. */
    if (!mr_list_empty(&self->held_mutex_list)) {
        mr_panic(MR_PANIC_EXIT_WITH_MUTEX, self);
        mr_port_irq_restore(state);
        return;
    }

    /* Remove from scheduler & live registry while KEEPING magic alive until
     * PendSV/mr_sched_switch_context() physically moves PSP off this stack. */
    mr_readyq_remove(&g_mr_readyq, self);
    mr_list_remove(&self->timer_node);
    mr_list_remove(&self->all_node);

    self->wait_obj = NULL;
    self->wait_msg = NULL;
    self->wait_err = MR_OK;
    self->state    = (uint8_t)MR_TASK_STATE_DYING;

    /* Latches PendSV while BASEPRI is raised; executes immediately upon restore(0). */
    mr_sched_reschedule();
    mr_port_irq_restore(state);
}

mr_err_t mr_task_yield(void) {
    mr_irq_state_t state;
    mr_task_t     *self;

    if (mr_port_is_in_isr()) 
        return MR_ERR_ISR_CTX;

    state = mr_port_irq_save();
    self  = g_mr_curr_tcb;

    if ((g_mr_kernel_state != MR_KERNEL_STATE_RUNNING) || (self == NULL) ||
            (self->state != (uint8_t)MR_TASK_STATE_RUNNING) || (g_mr_sched_lock_nest > 0u)) {
        mr_port_irq_restore(state);
        return MR_ERR_STATE;
    }

    /* Reset current task quantum and rotate peer list left by 1 (O(1) FIFO). */
    self->slice_rem = self->time_slice;
    mr_readyq_rotate(&g_mr_readyq, self->eff_prio);
    mr_sched_reschedule();

    mr_port_irq_restore(state);
    return MR_OK;
}

mr_task_t *mr_task_self(void) {
    return g_mr_curr_tcb;
}

mr_task_state_t mr_task_get_state(const mr_task_t *task) {
    mr_irq_state_t  state;
    mr_task_state_t task_state = MR_TASK_STATE_TERMINATED;

    if (task == NULL) 
        return MR_TASK_STATE_TERMINATED;

    state = mr_port_irq_save();
    if ((g_mr_kernel_state != MR_KERNEL_STATE_UNINIT) && task_is_live(task)) 
        task_state = (mr_task_state_t)task->state;
    mr_port_irq_restore(state);
    return task_state;
}

mr_err_t mr_task_check_stack_canary(const mr_task_t *task) {
    mr_irq_state_t state;
    bool           ok;
    if (task == NULL) 
        return MR_ERR_INVAL;

    state = mr_port_irq_save();
    if ((g_mr_kernel_state == MR_KERNEL_STATE_UNINIT) || !task_is_live(task) || (task->stack_base == NULL)) {
        mr_port_irq_restore(state);
        return MR_ERR_INVAL;
    }

    ok = (task->stack_base[0] == MR_STACK_CANARY_MAGIC);
    mr_port_irq_restore(state);
    return ok ? MR_OK : MR_ERR_STATE;
}

#if (MR_CFG_CHECK_LEVEL >= 2)
mr_err_t mr_debug_verify_invariants(void) {
    mr_irq_state_t        state;
    uint32_t              p;
    uint32_t              ready_count   = 0u;
    uint32_t              seen_in_ready = 0u;
    uint32_t              running_count = 0u;
    const mr_list_node_t *pos;
    mr_err_t              result        = MR_OK;

    state = mr_port_irq_save();
    if (g_mr_kernel_state == MR_KERNEL_STATE_UNINIT) {
        result = MR_ERR_STATE;
        goto out;
    }

    /* I2: Built-in Idle task permanently occupies prio 31 and stays runnable. */
    if ((s_idle_tcb.magic != MR_TASK_MAGIC_ALIVE) ||
        (s_idle_tcb.base_prio != MR_PRIO_IDLE) ||
        (s_idle_tcb.eff_prio != MR_PRIO_IDLE) ||
        ((s_idle_tcb.sched_flags & MR_TF_IDLE) == 0u) ||
        ((s_idle_tcb.state != (uint8_t)MR_TASK_STATE_READY) &&
         (s_idle_tcb.state != (uint8_t)MR_TASK_STATE_RUNNING)) ||
        mr_list_is_linked(&s_idle_tcb.timer_node) ||
        !mr_list_is_linked(&s_idle_tcb.sched_node) ||
        ((g_mr_readyq.bitmap & ((uint32_t)1u << MR_PRIO_IDLE)) == 0u) ||
        !task_in_all_list(&s_idle_tcb)) {
        result = MR_ERR_STATE;
        goto out;
    }

    /* I1: Ready bitmap bit `p` strictly matches non-emptiness of lists[p]. */
    for (p = 0u; p < MR_PRIO_MAX; p++) {
        const mr_list_node_t *head    = &g_mr_readyq.lists[p];
        bool                  bit_set = ((g_mr_readyq.bitmap & ((uint32_t)1u << p)) != 0u);
        bool                  empty   = mr_list_empty(head);

        if (bit_set == empty) {
            result = MR_ERR_STATE;
            goto out;
        }

        if ((head->prev->next != head) || (head->next->prev != head)) {
            result = MR_ERR_STATE;
            goto out;
        }

        pos = head->next;
        while (pos != head) {
            const mr_task_t *t;
            if ((pos->prev->next != pos) || (pos->next->prev != pos)) {
                result = MR_ERR_STATE;
                goto out;
            }
            t = MR_CONTAINER_OF(pos, mr_task_t, sched_node);
            if ((t->magic != MR_TASK_MAGIC_ALIVE) ||
                (t->eff_prio != p) ||
                ((t->state != (uint8_t)MR_TASK_STATE_READY) &&
                 (t->state != (uint8_t)MR_TASK_STATE_RUNNING)) ||
                !task_in_all_list(t)) {
                result = MR_ERR_STATE;
                goto out;
            }
            ready_count++;
            pos = pos->next;
        }
    }

    /* I3, I4, I5: Walk global live task registry g_mr_all_tasks. */
    if ((g_mr_all_tasks.prev->next != &g_mr_all_tasks) ||
        (g_mr_all_tasks.next->prev != &g_mr_all_tasks)) {
        result = MR_ERR_STATE;
        goto out;
    }

    pos = g_mr_all_tasks.next;
    while (pos != &g_mr_all_tasks) {
        const mr_task_t *t;
        if ((pos->prev->next != pos) || (pos->next->prev != pos)) {
            result = MR_ERR_STATE;
            goto out;
        }
        t = MR_CONTAINER_OF(pos, mr_task_t, all_node);

        /* I5: Live magic & intact bottom-of-stack canary. */
        if ((t->magic != MR_TASK_MAGIC_ALIVE) ||
            (t->stack_base == NULL) ||
            (t->stack_base[0] != MR_STACK_CANARY_MAGIC)) {
            result = MR_ERR_STATE;
            goto out;
        }

        /* I4: State vs intrusive node orthogonality. */
        if (t->state == (uint8_t)MR_TASK_STATE_READY) {
            if (!mr_list_is_linked(&t->sched_node) ||
                mr_list_is_linked(&t->timer_node) ||
                (t->wait_obj != NULL)) {
                result = MR_ERR_STATE;
                goto out;
            }
            seen_in_ready++;
        } else if (t->state == (uint8_t)MR_TASK_STATE_RUNNING) {
            running_count++;
            if ((t != g_mr_curr_tcb) ||
                !mr_list_is_linked(&t->sched_node) ||
                mr_list_is_linked(&t->timer_node) ||
                (t->wait_obj != NULL)) {
                result = MR_ERR_STATE;
                goto out;
            }
            seen_in_ready++;
        } else if (t->state == (uint8_t)MR_TASK_STATE_BLOCKED) {
            if ((t == &s_idle_tcb) ||
                (!mr_list_is_linked(&t->timer_node) && (t->wait_obj == NULL))) {
                result = MR_ERR_STATE;
                goto out;
            }
        } else {
            result = MR_ERR_STATE;
            goto out;
        }

        pos = pos->next;
    }

    if (seen_in_ready != ready_count) {
        result = MR_ERR_STATE;
        goto out;
    }

    /* I3: Exact uniqueness of RUNNING task (including DYING transition window). */
    if (g_mr_kernel_state == MR_KERNEL_STATE_INITED) {
        if ((g_mr_curr_tcb != NULL) || (running_count != 0u)) {
            result = MR_ERR_STATE;
        }
    } else if (g_mr_kernel_state == MR_KERNEL_STATE_RUNNING) {
        if (g_mr_curr_tcb == NULL) {
            result = MR_ERR_STATE;
        } else if (g_mr_curr_tcb->state == (uint8_t)MR_TASK_STATE_DYING) {
            if ((running_count != 0u) ||
                (g_mr_curr_tcb->magic != MR_TASK_MAGIC_ALIVE) ||
                mr_list_is_linked(&g_mr_curr_tcb->sched_node) ||
                mr_list_is_linked(&g_mr_curr_tcb->all_node)) {
                result = MR_ERR_STATE;
            }
        } else if ((running_count != 1u) ||
                   (g_mr_curr_tcb->state != (uint8_t)MR_TASK_STATE_RUNNING)) {
            result = MR_ERR_STATE;
            goto out;
        }
    } else {
        result = MR_ERR_STATE;
        goto out;
    }

    /* I7: Global sorted tick list integrity & modulo-2^32 monotonic ordering. */
    if ((g_mr_tick_list.prev->next != &g_mr_tick_list) ||
        (g_mr_tick_list.next->prev != &g_mr_tick_list)) {
        result = MR_ERR_STATE;
        goto out;
    }
    {
        const mr_task_t *prev_t = NULL;
        pos = g_mr_tick_list.next;
        while (pos != &g_mr_tick_list) {
            const mr_task_t *t;
            if ((pos->prev->next != pos) || (pos->next->prev != pos)) {
                result = MR_ERR_STATE;
                goto out;
            }
            t = MR_CONTAINER_OF(pos, mr_task_t, timer_node);
            if ((t->magic != MR_TASK_MAGIC_ALIVE) ||
                (t->state != (uint8_t)MR_TASK_STATE_BLOCKED) ||
                (t == &s_idle_tcb) ||
                !task_in_all_list(t)) {
                result = MR_ERR_STATE;
                goto out;
            }
            if ((prev_t != NULL) && mr_tick_before(t->wake_tick, prev_t->wake_tick)) {
                result = MR_ERR_STATE;
                goto out;
            }
            prev_t = t;
            pos = pos->next;
        }
    }

out:
    mr_port_irq_restore(state);
    return result;
}
#endif

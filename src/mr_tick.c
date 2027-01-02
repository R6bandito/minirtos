#include "minirtos.h"
#include "mr_internal.h"

/*
 * Decoupled system tick engine, round-robin slicing & wrap-safe task delay.
 *
 * Board startup code calls `mr_tick_isr()` from whichever timer source it
 * chooses (SysTick coexisting with HAL_IncTick, TIMx, LPTIM, or host_test).
 *
 * Architectural note:
 *   Because `g_mr_tick_list` stores ABSOLUTE `wake_tick` timestamps (not delta
 *   offsets), `tick_wake_expired(now)` works unchanged for both normal +1 tick
 *   progression and future Phase 2 `mr_tick_advance(delta)` (Tickless Idle /
 *   missed-tick catch-up).
 */

/* Pop and wake all tasks whose absolute `wake_tick` has been reached by `now`.
 * Caller MUST hold the hard critical section. */
static void tick_wake_expired(mr_tick_t now, bool *woke_any) {
    while (!mr_list_empty(&g_mr_tick_list)) {
        mr_list_node_t *head = mr_list_first(&g_mr_tick_list);
        mr_task_t      *task = MR_CONTAINER_OF(head, mr_task_t, timer_node);

        if (!mr_tick_reached(now, task->wake_tick)) 
            break;
        mr_list_remove(&task->timer_node);

        /* If task was performing a timed IPC wait, unlink it from object waitq. */
        if (task->wait_obj != NULL) {
            mr_list_remove(&task->sched_node);
            task->wait_obj     = NULL;
            task->wait_msg     = NULL;
            task->wait_err     = MR_ERR_TIMEOUT;
            task->sched_flags &= (uint8_t)(~MR_TF_MQ_URGENT);
        }

        /* Waking from sleep/timeout grants a fresh time slice. */
        task->slice_rem = task->time_slice;
        task->state     = (uint8_t)MR_TASK_STATE_READY;
        mr_readyq_insert_tail(&g_mr_readyq, task);
        *woke_any = true;
    }
}

void mr_tick_isr(void) {
    mr_irq_state_t state;
    mr_tick_t      now;
    mr_task_t     *curr;
    bool           need_resched = false;

    state = mr_port_irq_save();
    if (g_mr_kernel_state != MR_KERNEL_STATE_RUNNING) {
        mr_port_irq_restore(state);
        return;
    }

    now = (mr_tick_t)(g_mr_tick + 1u);
    g_mr_tick = now;

    /* Wake all expired timers first so newly ready peers join rotation check. */
    tick_wake_expired(now, &need_resched);

    /*   Round-robin quantum accounting for current non-Idle RUNNING task.
     *    NOTE: Higher-priority preemption MUST NOT reset `curr->slice_rem`;
     *    reset happens strictly here when `curr` exhausts its own quantum. */
    curr = g_mr_curr_tcb;
    if ((curr != NULL) && (curr != mr_sched_get_idle_tcb()) 
            &&  (curr->state == (uint8_t)MR_TASK_STATE_RUNNING)) {
        if (curr->slice_rem > 0u) 
            curr->slice_rem--;
        if (curr->slice_rem == 0u) {
            const mr_list_node_t *prio_head = &g_mr_readyq.lists[curr->eff_prio];
            curr->slice_rem = curr->time_slice;
            if ((prio_head->next != prio_head) && (prio_head->next->next != prio_head)) {
                mr_readyq_rotate(&g_mr_readyq, curr->eff_prio);
                need_resched = true;
            }
        }
    }

    if (need_resched) 
        mr_sched_reschedule();

    mr_port_irq_restore(state);
}

mr_tick_t mr_tick_get(void) {
    return g_mr_tick;
}

mr_err_t mr_task_delay(mr_tick_t ticks) {
    mr_irq_state_t state;
    mr_task_t     *curr;

    if (mr_port_is_in_isr()) 
        return MR_ERR_ISR_CTX;
    if (ticks > MR_TICK_MAX_DELAY) 
        return MR_ERR_INVAL;
    if (ticks == 0u) 
        return mr_task_yield();

    state = mr_port_irq_save();
    if ((g_mr_kernel_state != MR_KERNEL_STATE_RUNNING) || (g_mr_sched_lock_nest > 0u)) {
        mr_port_irq_restore(state);
        return MR_ERR_STATE;
    }

    curr = g_mr_curr_tcb;
    if ((curr == NULL) || (curr == mr_sched_get_idle_tcb()) ||
            (curr->state != (uint8_t)MR_TASK_STATE_RUNNING)) {
        mr_port_irq_restore(state);
        return MR_ERR_STATE;
    }

    curr->wake_tick = (mr_tick_t)(g_mr_tick + ticks);
    curr->wait_err  = MR_OK;
    curr->wait_obj  = NULL;

    mr_readyq_remove(&g_mr_readyq, curr);
    curr->state = (uint8_t)MR_TASK_STATE_BLOCKED;
    mr_tick_list_insert(&g_mr_tick_list, curr);

    mr_sched_reschedule();
    mr_port_irq_restore(state);

    return curr->wait_err;
}

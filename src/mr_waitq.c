#include "minirtos.h"
#include "mr_internal.h"

/*
 * Shared blocking/wakeup engine for all minirtos IPC primitives
 * (mr_sem, mr_mutex, and mr_mq).
 *
 * Every function in this file expects the caller to hold the Level-1 hard
 * critical section (`mr_port_irq_save()`) so resource check + waitq mutation
 * remain strictly atomic.
 */

mr_err_t mr_waitq_prepare_block(mr_tick_t timeout) {
    const mr_task_t *curr;
    if ((g_mr_kernel_state != MR_KERNEL_STATE_RUNNING) || (g_mr_sched_lock_nest > 0u)) 
        return MR_ERR_STATE;

    curr = g_mr_curr_tcb;
    if ((curr == NULL) || (curr == mr_sched_get_idle_tcb()) ||
            (curr->state != (uint8_t)MR_TASK_STATE_RUNNING)) 
        return MR_ERR_STATE;

    if ((timeout != MR_WAIT_FOREVER) && (timeout > MR_TICK_MAX_DELAY)) 
        return MR_ERR_INVAL;

    return MR_OK;
}

void mr_waitq_block_current(mr_waitq_t *wq, void *wait_obj, mr_tick_t timeout) {
    mr_task_t *curr = g_mr_curr_tcb;
    if ((wq == NULL) || (wait_obj == NULL)) {
        mr_panic(MR_PANIC_INTERNAL, curr);
        return;
    }

    curr->wait_obj = wait_obj;
    curr->wait_err = MR_OK;

    mr_readyq_remove(&g_mr_readyq, curr);
    curr->state = (uint8_t)MR_TASK_STATE_BLOCKED;
    mr_waitq_insert(wq, curr);

    if (timeout != MR_WAIT_FOREVER) {
        curr->wake_tick = (mr_tick_t)(g_mr_tick + timeout);
        mr_tick_list_insert(&g_mr_tick_list, curr);
    }

    mr_sched_reschedule();
}

mr_task_t *mr_waitq_wake_one(mr_waitq_t *wq, mr_err_t wake_err) {
    mr_task_t *task = mr_waitq_peek(wq);
    if (task == NULL) 
        return NULL;
    mr_list_remove(&task->sched_node);
    if (mr_list_is_linked(&task->timer_node)) 
        mr_list_remove(&task->timer_node);

    task->wait_obj  = NULL;
    task->wait_err  = wake_err;
    task->slice_rem = task->time_slice;
    task->state     = (uint8_t)MR_TASK_STATE_READY;
    mr_readyq_insert_tail(&g_mr_readyq, task);

    return task;
}

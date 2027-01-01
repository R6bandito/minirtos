#include "minirtos.h"
#include "mr_internal.h"

/*
 * Counting & Binary Semaphore implementation (Step 5-B).
 *
 * Key invariants:
 *   - 32-bit magic `MR_SEM_MAGIC_INIT` ("MRSM") guards against uninitialized
 *     use and double-init (`MR_ERR_BUSY`).
 *   - Direct token handoff: when waiters exist on `sem->waitq`, `give()` wakes
 *     the highest-priority waiter directly without incrementing `sem->count`,
 *     preventing token stealing by a late-arriving task.
 *   - Conservative `deinit()`: refuses destruction with `MR_ERR_BUSY` while any
 *     task remains blocked on `sem->waitq`.
 */

static mr_err_t sem_give_core(mr_sem_t *sem) {
    mr_irq_state_t state;
    state = mr_port_irq_save();
    if (sem->magic != MR_SEM_MAGIC_INIT) {
        mr_port_irq_restore(state);
        return MR_ERR_STATE;
    }

    if (!mr_waitq_empty(&sem->waitq)) {
        (void)mr_waitq_wake_one(&sem->waitq, MR_OK);
        mr_sched_reschedule();
        mr_port_irq_restore(state);
        return MR_OK;
    }

    if (sem->count >= sem->max_count) {
        mr_port_irq_restore(state);
        return MR_ERR_FULL;
    }

    sem->count++;
    mr_port_irq_restore(state);
    return MR_OK;
}

mr_err_t mr_sem_init(mr_sem_t *sem, uint32_t init_count, uint32_t max_count) {
    mr_irq_state_t state;
    if (mr_port_is_in_isr()) 
        return MR_ERR_ISR_CTX;
    if ((sem == NULL) || (max_count == 0u) || (init_count > max_count)) 
        return MR_ERR_INVAL;

    state = mr_port_irq_save();
    if (sem->magic == MR_SEM_MAGIC_INIT) {
        mr_port_irq_restore(state);
        return MR_ERR_BUSY;
    }

    sem->magic     = MR_SEM_MAGIC_INIT;
    sem->count     = init_count;
    sem->max_count = max_count;
    mr_waitq_init(&sem->waitq);
    mr_port_irq_restore(state);

    return MR_OK;
}

mr_err_t mr_sem_deinit(mr_sem_t *sem)
{
    mr_irq_state_t state;

    if (mr_port_is_in_isr()) {
        return MR_ERR_ISR_CTX;
    }
    if (sem == NULL) {
        return MR_ERR_INVAL;
    }

    state = mr_port_irq_save();
    if (sem->magic != MR_SEM_MAGIC_INIT) {
        mr_port_irq_restore(state);
        return MR_ERR_STATE;
    }
    if (!mr_waitq_empty(&sem->waitq)) {
        mr_port_irq_restore(state);
        return MR_ERR_BUSY;
    }

    sem->magic     = 0u;
    sem->count     = 0u;
    sem->max_count = 0u;
    mr_waitq_init(&sem->waitq);
    mr_port_irq_restore(state);

    return MR_OK;
}

mr_err_t mr_sem_take(mr_sem_t *sem, mr_tick_t timeout)
{
    mr_irq_state_t state;
    mr_task_t     *curr;
    mr_err_t       chk;

    if (mr_port_is_in_isr()) {
        return MR_ERR_ISR_CTX;
    }
    if (sem == NULL) {
        return MR_ERR_INVAL;
    }

    state = mr_port_irq_save();
    if (sem->magic != MR_SEM_MAGIC_INIT) {
        mr_port_irq_restore(state);
        return MR_ERR_STATE;
    }

    if (sem->count > 0u) {
        sem->count--;
        mr_port_irq_restore(state);
        return MR_OK;
    }

    if (timeout == MR_NO_WAIT) {
        mr_port_irq_restore(state);
        return MR_ERR_EMPTY;
    }

    chk = mr_waitq_prepare_block(timeout);
    if (chk != MR_OK) {
        mr_port_irq_restore(state);
        return chk;
    }

    curr = g_mr_curr_tcb;
    mr_waitq_block_current(&sem->waitq, sem, timeout);
    mr_port_irq_restore(state);

    return curr->wait_err;
}

mr_err_t mr_sem_give(mr_sem_t *sem)
{
    if (mr_port_is_in_isr()) {
        return MR_ERR_ISR_CTX;
    }
    if (sem == NULL) {
        return MR_ERR_INVAL;
    }
    return sem_give_core(sem);
}

mr_err_t mr_sem_give_from_isr(mr_sem_t *sem)
{
    if (sem == NULL) {
        return MR_ERR_INVAL;
    }
    return sem_give_core(sem);
}

mr_err_t mr_sem_get_count(const mr_sem_t *sem, uint32_t *out_count)
{
    mr_irq_state_t state;

    if ((sem == NULL) || (out_count == NULL)) {
        return MR_ERR_INVAL;
    }

    state = mr_port_irq_save();
    if (sem->magic != MR_SEM_MAGIC_INIT) {
        mr_port_irq_restore(state);
        return MR_ERR_STATE;
    }

    *out_count = sem->count;
    mr_port_irq_restore(state);

    return MR_OK;
}

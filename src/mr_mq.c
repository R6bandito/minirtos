#include <string.h>

#include "minirtos.h"
#include "mr_internal.h"

/*
 * Fixed-slot ring-buffer Message Queue (Step 5-C).
 *
 * Pure value-copy ring storage (caller owns `msg_buf`). Also serves directly
 * as a zero-copy pointer Mailbox when initialized with `msg_size = sizeof(void *)`
 * (e.g. passing minibuf `mb_buf_t *` descriptor pointers).
 *
 * Ring invariant (I10), preserved across normal FIFO AND urgent head-retreat:
 *   0 <= count <= capacity, head < capacity, tail < capacity,
 *   ((uint32_t)head + (uint32_t)count) % (uint32_t)capacity == tail,
 *   (count > 0  => recv_waitq empty),
 *   (count < capacity => send_waitq empty).
 */

static uint8_t *mq_slot_ptr(const mr_mq_t *mq, uint16_t idx) {
    return mq->buf + ((size_t)idx * (size_t)mq->msg_size);
}

static void mq_push_tail(mr_mq_t *mq, const void *msg) {
    (void)memcpy(mq_slot_ptr(mq, mq->tail), msg, (size_t)mq->msg_size);
    mq->tail = (uint16_t)(((uint32_t)mq->tail + 1u) % (uint32_t)mq->capacity);
    mq->count++;
}

static void mq_push_head(mr_mq_t *mq, const void *msg) {
    mq->head = (mq->head == 0u)
             ? (uint16_t)(mq->capacity - 1u)
             : (uint16_t)(mq->head - 1u);
    (void)memcpy(mq_slot_ptr(mq, mq->head), msg, (size_t)mq->msg_size);
    mq->count++;
}

static void mq_pop_head(mr_mq_t *mq, void *out_msg) {
    (void)memcpy(out_msg, mq_slot_ptr(mq, mq->head), (size_t)mq->msg_size);
    mq->head = (uint16_t)(((uint32_t)mq->head + 1u) % (uint32_t)mq->capacity);
    mq->count--;
}

static mr_err_t mq_send_core(mr_mq_t    *mq,
                             const void *msg,
                             mr_tick_t   timeout,
                             bool        urgent,
                             bool        from_isr) 
{
    mr_irq_state_t state;
    mr_task_t     *curr;
    mr_err_t       chk;

    if (!from_isr && mr_port_is_in_isr()) 
        return MR_ERR_ISR_CTX;
    if ((mq == NULL) || (msg == NULL)) 
        return MR_ERR_INVAL;

    state = mr_port_irq_save();
    if (mq->magic != MR_MQ_MAGIC_INIT) {
        mr_port_irq_restore(state);
        return MR_ERR_STATE;
    }

    /* direct zero-staging copy into highest-priority receiver. */
    if (!mr_waitq_empty(&mq->recv_waitq)) {
        mr_task_t *rx = mr_waitq_wake_one(&mq->recv_waitq, MR_OK);
        (void)memcpy(rx->wait_msg, msg, (size_t)mq->msg_size);
        rx->wait_msg = NULL;
        mr_sched_reschedule();
        mr_port_irq_restore(state);
        return MR_OK;
    }

    /* buffer has a free slot. */
    if (mq->count < mq->capacity) {
        if (urgent) {
            mq_push_head(mq, msg);
        } else {
            mq_push_tail(mq, msg);
        }
        mr_port_irq_restore(state);
        return MR_OK;
    }

    /* Slow path: queue is full. */
    if (from_isr || (timeout == MR_NO_WAIT)) {
        mr_port_irq_restore(state);
        return MR_ERR_FULL;
    }

    chk = mr_waitq_prepare_block(timeout);
    if (chk != MR_OK) {
        mr_port_irq_restore(state);
        return chk;
    }

    curr           = g_mr_curr_tcb;
    curr->wait_msg = (void *)(uintptr_t)msg;
    if (urgent) {
        curr->sched_flags |= MR_TF_MQ_URGENT;
    } else {
        curr->sched_flags &= (uint8_t)(~MR_TF_MQ_URGENT);
    }

    mr_waitq_block_current(&mq->send_waitq, mq, timeout);
    mr_port_irq_restore(state);

    return curr->wait_err;
}

static mr_err_t mq_recv_core(mr_mq_t  *mq,
                             void     *out_msg,
                             mr_tick_t timeout,
                             bool      from_isr)
{
    mr_irq_state_t state;
    mr_task_t     *curr;
    mr_err_t       chk;

    if (!from_isr && mr_port_is_in_isr()) 
        return MR_ERR_ISR_CTX;
    if ((mq == NULL) || (out_msg == NULL)) 
        return MR_ERR_INVAL;

    state = mr_port_irq_save();
    if (mq->magic != MR_MQ_MAGIC_INIT) {
        mr_port_irq_restore(state);
        return MR_ERR_STATE;
    }

    /* Fast path: pop head message and immediately admit one blocked producer. */
    if (mq->count > 0u) {
        mq_pop_head(mq, out_msg);

        if (!mr_waitq_empty(&mq->send_waitq)) {
            mr_task_t *tx        = mr_waitq_wake_one(&mq->send_waitq, MR_OK);
            bool       tx_urgent = ((tx->sched_flags & MR_TF_MQ_URGENT) != 0u);
            tx->sched_flags &= (uint8_t)(~MR_TF_MQ_URGENT);

            if (tx_urgent) {
                mq_push_head(mq, tx->wait_msg);
            } else {
                mq_push_tail(mq, tx->wait_msg);
            }
            tx->wait_msg = NULL;
            mr_sched_reschedule();
        }

        mr_port_irq_restore(state);
        return MR_OK;
    }

    /* Slow path: queue is empty. */
    if (from_isr || (timeout == MR_NO_WAIT)) {
        mr_port_irq_restore(state);
        return MR_ERR_EMPTY;
    }

    chk = mr_waitq_prepare_block(timeout);
    if (chk != MR_OK) {
        mr_port_irq_restore(state);
        return chk;
    }

    curr           = g_mr_curr_tcb;
    curr->wait_msg = out_msg;
    mr_waitq_block_current(&mq->recv_waitq, mq, timeout);
    mr_port_irq_restore(state);

    return curr->wait_err;
}

mr_err_t mr_mq_init(mr_mq_t *mq, void *msg_buf, uint32_t msg_size, uint16_t capacity) {
    mr_irq_state_t state;

    if (mr_port_is_in_isr()) 
        return MR_ERR_ISR_CTX;
    if ((mq == NULL) || (msg_buf == NULL)) 
        return MR_ERR_INVAL;
    if ((msg_size == 0u) || (capacity == 0u) ||
        ((size_t)msg_size > (SIZE_MAX / (size_t)capacity))) 
        return MR_ERR_SIZE;

    state = mr_port_irq_save();
    if (mq->magic == MR_MQ_MAGIC_INIT) {
        mr_port_irq_restore(state);
        return MR_ERR_BUSY;
    }

    mq->magic    = MR_MQ_MAGIC_INIT;
    mq->buf      = (uint8_t *)msg_buf;
    mq->msg_size = msg_size;
    mq->capacity = capacity;
    mq->head     = 0u;
    mq->tail     = 0u;
    mq->count    = 0u;
    mr_waitq_init(&mq->recv_waitq);
    mr_waitq_init(&mq->send_waitq);
    mr_port_irq_restore(state);

    return MR_OK;
}

mr_err_t mr_mq_deinit(mr_mq_t *mq) {
    mr_irq_state_t state;
    if (mr_port_is_in_isr()) 
        return MR_ERR_ISR_CTX;
    if (mq == NULL) 
        return MR_ERR_INVAL;

    state = mr_port_irq_save();
    if (mq->magic != MR_MQ_MAGIC_INIT) {
        mr_port_irq_restore(state);
        return MR_ERR_STATE;
    }
    if (!mr_waitq_empty(&mq->recv_waitq) || !mr_waitq_empty(&mq->send_waitq)) {
        mr_port_irq_restore(state);
        return MR_ERR_BUSY;
    }

    mq->magic    = 0u;
    mq->buf      = NULL;
    mq->msg_size = 0u;
    mq->capacity = 0u;
    mq->head     = 0u;
    mq->tail     = 0u;
    mq->count    = 0u;
    mr_waitq_init(&mq->recv_waitq);
    mr_waitq_init(&mq->send_waitq);
    mr_port_irq_restore(state);

    return MR_OK;
}

mr_err_t mr_mq_send(mr_mq_t *mq, const void *msg, mr_tick_t timeout) {
    return mq_send_core(mq, msg, timeout, false, false);
}

mr_err_t mr_mq_send_urgent(mr_mq_t *mq, const void *msg, mr_tick_t timeout) {
    return mq_send_core(mq, msg, timeout, true, false);
}

mr_err_t mr_mq_recv(mr_mq_t *mq, void *out_msg, mr_tick_t timeout) {
    return mq_recv_core(mq, out_msg, timeout, false);
}

mr_err_t mr_mq_send_from_isr(mr_mq_t *mq, const void *msg) {
    return mq_send_core(mq, msg, MR_NO_WAIT, false, true);
}

mr_err_t mr_mq_send_urgent_from_isr(mr_mq_t *mq, const void *msg) {
    return mq_send_core(mq, msg, MR_NO_WAIT, true, true);
}

mr_err_t mr_mq_recv_from_isr(mr_mq_t *mq, void *out_msg) {
    return mq_recv_core(mq, out_msg, MR_NO_WAIT, true);
}

mr_err_t mr_mq_get_count(const mr_mq_t *mq, uint16_t *out_count) {
    mr_irq_state_t state;
    if ((mq == NULL) || (out_count == NULL)) 
        return MR_ERR_INVAL;

    state = mr_port_irq_save();
    if (mq->magic != MR_MQ_MAGIC_INIT) {
        mr_port_irq_restore(state);
        return MR_ERR_STATE;
    }

    *out_count = mq->count;
    mr_port_irq_restore(state);

    return MR_OK;
}

#if (MR_CFG_CHECK_LEVEL >= 2)
mr_err_t mr_debug_verify_mq(const mr_mq_t *mq)
{
    mr_irq_state_t state;
    uint32_t       expected_tail;
    mr_err_t       res = MR_OK;

    if (mq == NULL) {
        return MR_ERR_INVAL;
    }

    state = mr_port_irq_save();
    if ((mq->magic != MR_MQ_MAGIC_INIT) ||
        (mq->buf == NULL) ||
        (mq->msg_size == 0u) ||
        (mq->capacity == 0u) ||
        (mq->count > mq->capacity) ||
        (mq->head >= mq->capacity) ||
        (mq->tail >= mq->capacity)) {
        res = MR_ERR_STATE;
        goto out;
    }

    expected_tail = ((uint32_t)mq->head + (uint32_t)mq->count) % (uint32_t)mq->capacity;
    if (expected_tail != (uint32_t)mq->tail) {
        res = MR_ERR_STATE;
        goto out;
    }

    /* Orthogonality: cannot have blocked receivers while data exists, nor
     * blocked senders while free slots exist. */
    if ((mq->count > 0u) && !mr_waitq_empty(&mq->recv_waitq)) {
        res = MR_ERR_STATE;
        goto out;
    }
    if ((mq->count < mq->capacity) && !mr_waitq_empty(&mq->send_waitq)) {
        res = MR_ERR_STATE;
        goto out;
    }

out:
    mr_port_irq_restore(state);
    return res;
}
#endif

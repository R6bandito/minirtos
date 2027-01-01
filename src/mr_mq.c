#include "minirtos.h"
#include "mr_internal.h"

/*
 * Fixed-slot ring-buffer Message Queue (Step 5-C skeleton).
 * Also serves as zero-copy Mailbox when initialized with `msg_size = sizeof(void *)`
 * (e.g. passing minibuf descriptor pointers without duplicating a separate control block).
 * Full implementation (bidirectional blocking, direct wait_msg copy, head-retreat
 * send_urgent + MR_TF_MQ_URGENT ordering, and I10 audit) lands in Step 5-C.
 */

mr_err_t mr_mq_init(mr_mq_t *mq, void *msg_buf, uint32_t msg_size, uint16_t capacity)
{
    (void)mq;
    (void)msg_buf;
    (void)msg_size;
    (void)capacity;
    return MR_ERR_STATE;
}

mr_err_t mr_mq_deinit(mr_mq_t *mq)
{
    (void)mq;
    return MR_ERR_STATE;
}

mr_err_t mr_mq_send(mr_mq_t *mq, const void *msg, mr_tick_t timeout)
{
    (void)mq;
    (void)msg;
    (void)timeout;
    return MR_ERR_STATE;
}

mr_err_t mr_mq_send_urgent(mr_mq_t *mq, const void *msg, mr_tick_t timeout)
{
    (void)mq;
    (void)msg;
    (void)timeout;
    return MR_ERR_STATE;
}

mr_err_t mr_mq_recv(mr_mq_t *mq, void *out_msg, mr_tick_t timeout)
{
    (void)mq;
    (void)out_msg;
    (void)timeout;
    return MR_ERR_STATE;
}

mr_err_t mr_mq_send_from_isr(mr_mq_t *mq, const void *msg)
{
    (void)mq;
    (void)msg;
    return MR_ERR_STATE;
}

mr_err_t mr_mq_send_urgent_from_isr(mr_mq_t *mq, const void *msg)
{
    (void)mq;
    (void)msg;
    return MR_ERR_STATE;
}

mr_err_t mr_mq_recv_from_isr(mr_mq_t *mq, void *out_msg)
{
    (void)mq;
    (void)out_msg;
    return MR_ERR_STATE;
}

mr_err_t mr_mq_get_count(const mr_mq_t *mq, uint16_t *out_count)
{
    (void)mq;
    (void)out_count;
    return MR_ERR_STATE;
}

#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "minirtos.h"
#include "mr_internal.h"
#include "mr_port_host.h"

/*
 * Step 5-C host unit tests for fixed-slot Message Queue (`src/mr_mq.c`):
 *   - Init/deinit contracts, magic double-init guard, overflow check, busy deinit
 *   - Pure value-copy safety (source mutation after send has zero effect)
 *   - Normal FIFO + urgent `head - 1` wrap-around (`head == 0 -> cap - 1`)
 *   - Direct zero-staging handoff via `tcb->wait_msg`
 *   - Bidirectional full-queue blocking backpressure + `MR_TF_MQ_URGENT` ordering
 *   - Timeout ghost-tag regression (MR_TF_MQ_URGENT & wait_msg cleared)
 *   - Zero-copy pointer Mailbox mode (`msg_size = sizeof(void *)`) & user SBO
 *   - ISR split APIs (`*_from_isr`) + deferred PendSV on ISR exit
 *   - Level-2 I10 ring invariant verification & fault injection
 */

static uint32_t g_pass = 0u;
static uint32_t g_fail = 0u;

#define CHECK(cond) do {                                                \
    if (cond) {                                                         \
        g_pass++;                                                       \
    } else {                                                            \
        g_fail++;                                                       \
        printf("FAIL line %d: %s\n", __LINE__, #cond);                  \
    }                                                                   \
} while (0)

typedef struct {
    uint32_t id;
    uint32_t val;
} cmd_msg_t;

typedef struct {
    uint8_t is_ptr;
    uint8_t len;
    union {
        uint8_t inline_bytes[16];
        void   *ptr;
    } data;
} sbo_msg_t;

static mr_task_t t_hi, t_mid, t_lo;
MR_STACK_DEFINE(s_hi, 256);
MR_STACK_DEFINE(s_mid, 256);
MR_STACK_DEFINE(s_lo, 256);

static void dummy_task(void *arg) {
    (void)arg;
    for (;;) {
    }
}

static void reset_env(void) {
    mr_host_reset();
    g_mr_kernel_state    = MR_KERNEL_STATE_UNINIT;
    g_mr_curr_tcb        = NULL;
    g_mr_next_tcb        = NULL;
    g_mr_tick            = 0u;
    g_mr_sched_lock_nest = 0u;
    g_mr_need_resched    = false;
    g_mr_panic_hook      = NULL;
    g_mr_idle_hook       = NULL;
    memset(&t_hi, 0, sizeof(t_hi));
    memset(&t_mid, 0, sizeof(t_mid));
    memset(&t_lo, 0, sizeof(t_lo));
}

static void fire_tick(void) {
    mr_host_set_in_isr(true);
    mr_tick_isr();
    mr_host_set_in_isr(false);
}

static void test_init_deinit_and_contracts(void) {
    mr_mq_t  mq;
    uint32_t buf[4];
    uint32_t x = 0u;
    uint16_t cnt = 99u;

    reset_env();
    memset(&mq, 0xA5, sizeof(mq));

    /* Uninitialized object rejected across all operations. */
    CHECK(mr_mq_deinit(&mq) == MR_ERR_STATE);
    CHECK(mr_mq_send(&mq, &x, MR_NO_WAIT) == MR_ERR_STATE);
    CHECK(mr_mq_send_urgent(&mq, &x, MR_NO_WAIT) == MR_ERR_STATE);
    CHECK(mr_mq_recv(&mq, &x, MR_NO_WAIT) == MR_ERR_STATE);
    CHECK(mr_mq_send_from_isr(&mq, &x) == MR_ERR_STATE);
    CHECK(mr_mq_send_urgent_from_isr(&mq, &x) == MR_ERR_STATE);
    CHECK(mr_mq_recv_from_isr(&mq, &x) == MR_ERR_STATE);
    CHECK(mr_mq_get_count(&mq, &cnt) == MR_ERR_STATE);

    /* NULL & invalid sizes / overflow. */
    CHECK(mr_mq_init(NULL, buf, 4u, 4u) == MR_ERR_INVAL);
    CHECK(mr_mq_init(&mq, NULL, 4u, 4u) == MR_ERR_INVAL);
    CHECK(mr_mq_init(&mq, buf, 0u, 4u) == MR_ERR_SIZE);
    CHECK(mr_mq_init(&mq, buf, 4u, 0u) == MR_ERR_SIZE);
#if (SIZE_MAX == 0xFFFFFFFFu)
    CHECK(mr_mq_init(&mq, buf, 0xFFFFFFFFu, 2u) == MR_ERR_SIZE);
#endif
    CHECK(mr_mq_deinit(NULL) == MR_ERR_INVAL);
    CHECK(mr_mq_send(NULL, &x, 0u) == MR_ERR_INVAL);
    CHECK(mr_mq_send(&mq, NULL, 0u) == MR_ERR_INVAL);
    CHECK(mr_mq_recv(NULL, &x, 0u) == MR_ERR_INVAL);
    CHECK(mr_mq_recv(&mq, NULL, 0u) == MR_ERR_INVAL);
    CHECK(mr_mq_get_count(NULL, &cnt) == MR_ERR_INVAL);
    CHECK(mr_mq_get_count(&mq, NULL) == MR_ERR_INVAL);

    /* ISR context rejection on thread-only APIs. */
    mr_host_set_in_isr(true);
    CHECK(mr_mq_init(&mq, buf, 4u, 4u) == MR_ERR_ISR_CTX);
    CHECK(mr_mq_deinit(&mq) == MR_ERR_ISR_CTX);
    CHECK(mr_mq_send(&mq, &x, 0u) == MR_ERR_ISR_CTX);
    CHECK(mr_mq_send_urgent(&mq, &x, 0u) == MR_ERR_ISR_CTX);
    CHECK(mr_mq_recv(&mq, &x, 0u) == MR_ERR_ISR_CTX);
    mr_host_set_in_isr(false);

    /* Valid init, double-init guard, deinit allowed with unread data (no waiters). */
    CHECK(mr_mq_init(&mq, buf, sizeof(uint32_t), 4u) == MR_OK);
    CHECK(mr_mq_init(&mq, buf, sizeof(uint32_t), 4u) == MR_ERR_BUSY);
    x = 0x12345678u;
    CHECK(mr_mq_send(&mq, &x, MR_NO_WAIT) == MR_OK);
    CHECK(mr_mq_get_count(&mq, &cnt) == MR_OK);
    CHECK(cnt == 1u);
    CHECK(mr_debug_verify_mq(&mq) == MR_OK);
    CHECK(mr_mq_deinit(&mq) == MR_OK);
    CHECK(mr_mq_deinit(&mq) == MR_ERR_STATE);
}

static void test_value_copy_fifo_and_urgent_wrap(void) {
    mr_mq_t mq;
    MR_MQ_BUF_DEFINE(buf, cmd_msg_t, 3);
    cmd_msg_t tx, rx;
    uint16_t  cnt = 0u;

    reset_env();
    CHECK(mr_mq_init(&mq, buf, sizeof(cmd_msg_t), 3u) == MR_OK);
    CHECK(mr_mq_recv(&mq, &rx, MR_NO_WAIT) == MR_ERR_EMPTY);

    /* Value-copy safety: mutate tx right after send(). */
    tx.id = 1u; tx.val = 100u;
    CHECK(mr_mq_send(&mq, &tx, MR_NO_WAIT) == MR_OK);
    tx.id = 999u; tx.val = 999u;

    /* Normal FIFO push. */
    tx.id = 2u; tx.val = 200u;
    CHECK(mr_mq_send(&mq, &tx, MR_NO_WAIT) == MR_OK);
    CHECK(mr_debug_verify_mq(&mq) == MR_OK);

    /* Urgent push when head == 0 MUST retreat head to capacity-1 (2)! */
    CHECK(mq.head == 0u);
    tx.id = 99u; tx.val = 9900u;
    CHECK(mr_mq_send_urgent(&mq, &tx, MR_NO_WAIT) == MR_OK);
    CHECK(mq.head == 2u);
    CHECK(mr_mq_get_count(&mq, &cnt) == MR_OK);
    CHECK(cnt == 3u);
    CHECK(mr_debug_verify_mq(&mq) == MR_OK);

    /* Full queue rejects non-blocking normal & urgent sends. */
    tx.id = 3u; tx.val = 300u;
    CHECK(mr_mq_send(&mq, &tx, MR_NO_WAIT) == MR_ERR_FULL);
    CHECK(mr_mq_send_urgent(&mq, &tx, MR_NO_WAIT) == MR_ERR_FULL);

    /* Pop order MUST be: 99 -> 1 (intact original value!) -> 2. */
    CHECK(mr_mq_recv(&mq, &rx, MR_NO_WAIT) == MR_OK);
    CHECK((rx.id == 99u) && (rx.val == 9900u));
    CHECK(mr_debug_verify_mq(&mq) == MR_OK);

    CHECK(mr_mq_recv(&mq, &rx, MR_NO_WAIT) == MR_OK);
    CHECK((rx.id == 1u) && (rx.val == 100u));
    CHECK(mr_debug_verify_mq(&mq) == MR_OK);

    CHECK(mr_mq_recv(&mq, &rx, MR_NO_WAIT) == MR_OK);
    CHECK((rx.id == 2u) && (rx.val == 200u));
    CHECK(mr_mq_recv(&mq, &rx, MR_NO_WAIT) == MR_ERR_EMPTY);
    CHECK(mr_debug_verify_mq(&mq) == MR_OK);

    /* Urgent send from ISR into empty queue, then recv from ISR. */
    tx.id = 77u; tx.val = 7700u;
    mr_host_set_in_isr(true);
    CHECK(mr_mq_send_urgent_from_isr(&mq, &tx) == MR_OK);
    CHECK(mr_mq_recv_from_isr(&mq, &rx) == MR_OK);
    CHECK(mr_mq_recv_from_isr(&mq, &rx) == MR_ERR_EMPTY);
    mr_host_set_in_isr(false);
    CHECK((rx.id == 77u) && (rx.val == 7700u));
    CHECK(mr_mq_deinit(&mq) == MR_OK);
}

static void test_direct_handoff_and_isr_wake(void) {
    mr_mq_t  mq;
    uint32_t buf[2];
    uint32_t rx_hi = 0u, tx_val = 0xCAFEBABEu;
    uint16_t cnt = 99u;

    reset_env();
    CHECK(mr_kernel_init() == MR_OK);
    CHECK(mr_mq_init(&mq, buf, sizeof(uint32_t), 2u) == MR_OK);
    CHECK(mr_task_init(&t_hi, "hi", dummy_task, NULL, 4u,  s_hi, sizeof(s_hi), 8u) == MR_OK);
    CHECK(mr_task_init(&t_lo, "lo", dummy_task, NULL, 15u, s_lo, sizeof(s_lo), 8u) == MR_OK);
    CHECK(mr_kernel_start() == MR_OK);

    /* t_hi blocks receiving on empty queue -> t_lo runs. */
    CHECK(mr_mq_recv(&mq, &rx_hi, MR_WAIT_FOREVER) == MR_OK);
    CHECK(mr_task_self() == &t_lo);
    CHECK(mr_mq_deinit(&mq) == MR_ERR_BUSY); /* blocked receiver prevents deinit */

    /* sched_lock blocks blocking recv synchronously. */
    CHECK(mr_sched_lock() == MR_OK);
    CHECK(mr_mq_recv(&mq, &rx_hi, 5u) == MR_ERR_STATE);
    CHECK(mr_sched_unlock() == MR_OK);

    /* Send from ISR copies straight into rx_hi (count stays 0!) and wakes t_hi. */
    mr_host_set_in_isr(true);
    CHECK(mr_mq_send_from_isr(&mq, &tx_val) == MR_OK);
    CHECK(mr_task_self() == &t_lo); /* deferred in ISR */
    mr_host_set_in_isr(false);
    CHECK(mr_task_self() == &t_hi);
    CHECK(rx_hi == 0xCAFEBABEu);
    CHECK(mr_mq_get_count(&mq, &cnt) == MR_OK);
    CHECK(cnt == 0u);
    CHECK(t_hi.wait_err == MR_OK);
    CHECK(mr_debug_verify_mq(&mq) == MR_OK);
    CHECK(mr_debug_verify_invariants() == MR_OK);
    CHECK(mr_mq_deinit(&mq) == MR_OK);
}

static void test_bidirectional_full_blocking_and_urgent_ordering(void) {
    mr_mq_t  mq;
    uint32_t buf[3];
    uint32_t v1 = 10u, v2 = 20u, v3 = 30u, v_norm = 40u, v_urg = 99u, out = 0u;

    reset_env();
    CHECK(mr_kernel_init() == MR_OK);
    CHECK(mr_mq_init(&mq, buf, sizeof(uint32_t), 3u) == MR_OK);
    CHECK(mr_task_init(&t_hi,  "hi",  dummy_task, NULL, 4u,  s_hi,  sizeof(s_hi),  8u) == MR_OK);
    CHECK(mr_task_init(&t_mid, "mid", dummy_task, NULL, 10u, s_mid, sizeof(s_mid), 8u) == MR_OK);
    CHECK(mr_task_init(&t_lo,  "lo",  dummy_task, NULL, 20u, s_lo,  sizeof(s_lo),  8u) == MR_OK);
    CHECK(mr_kernel_start() == MR_OK);

    /* Fill queue completely: [10, 20, 30]. */
    CHECK(mr_mq_send(&mq, &v1, MR_NO_WAIT) == MR_OK);
    CHECK(mr_mq_send(&mq, &v2, MR_NO_WAIT) == MR_OK);
    CHECK(mr_mq_send(&mq, &v3, MR_NO_WAIT) == MR_OK);

    /* t_hi blocks with URGENT send (99) on full queue. */
    CHECK(mr_mq_send_urgent(&mq, &v_urg, MR_WAIT_FOREVER) == MR_OK);
    CHECK(mr_task_self() == &t_mid);
    CHECK((t_hi.sched_flags & MR_TF_MQ_URGENT) != 0u);

    /* t_mid blocks with NORMAL send (40) on full queue. */
    CHECK(mr_mq_send(&mq, &v_norm, MR_WAIT_FOREVER) == MR_OK);
    CHECK(mr_task_self() == &t_lo);
    CHECK((t_mid.sched_flags & MR_TF_MQ_URGENT) == 0u);
    CHECK(mr_mq_deinit(&mq) == MR_ERR_BUSY);
    CHECK(mr_debug_verify_mq(&mq) == MR_OK);

    /* t_lo pops 10 -> wakes t_hi (urgent!) -> 99 jumps to HEAD: [99, 20, 30]! */
    CHECK(mr_mq_recv(&mq, &out, MR_NO_WAIT) == MR_OK);
    CHECK(out == 10u);
    CHECK(mr_task_self() == &t_hi);
    CHECK((t_hi.sched_flags & MR_TF_MQ_URGENT) == 0u); /* one-shot tag torn off! */
    CHECK(t_hi.wait_msg == NULL);
    CHECK(mr_debug_verify_mq(&mq) == MR_OK);

    /* t_hi pops 99 -> wakes t_mid (normal!) -> 40 appends at TAIL: [20, 30, 40]! */
    CHECK(mr_mq_recv(&mq, &out, MR_NO_WAIT) == MR_OK);
    CHECK(out == 99u);
    CHECK(mr_task_get_state(&t_mid) == MR_TASK_STATE_READY);
    CHECK(t_mid.wait_msg == NULL);
    CHECK(mr_debug_verify_mq(&mq) == MR_OK);

    /* Drain remaining MUST be exact order: 20 -> 30 -> 40. */
    CHECK(mr_mq_recv(&mq, &out, MR_NO_WAIT) == MR_OK); CHECK(out == 20u);
    CHECK(mr_mq_recv(&mq, &out, MR_NO_WAIT) == MR_OK); CHECK(out == 30u);
    CHECK(mr_mq_recv(&mq, &out, MR_NO_WAIT) == MR_OK); CHECK(out == 40u);
    CHECK(mr_mq_recv(&mq, &out, MR_NO_WAIT) == MR_ERR_EMPTY);
    CHECK(mr_debug_verify_mq(&mq) == MR_OK);
    CHECK(mr_mq_deinit(&mq) == MR_OK);
}

static void test_timeout_clears_ghost_urgent_tag(void) {
    mr_mq_t  mq;
    uint32_t buf[2];
    uint32_t a = 1u, b = 2u, u = 99u, n = 42u, out = 0u;

    reset_env();
    CHECK(mr_kernel_init() == MR_OK);
    CHECK(mr_mq_init(&mq, buf, sizeof(uint32_t), 2u) == MR_OK);
    CHECK(mr_task_init(&t_hi, "hi", dummy_task, NULL, 5u,  s_hi, sizeof(s_hi), 8u) == MR_OK);
    CHECK(mr_task_init(&t_lo, "lo", dummy_task, NULL, 15u, s_lo, sizeof(s_lo), 8u) == MR_OK);
    CHECK(mr_kernel_start() == MR_OK);

    /* Fill queue: [1, 2]. */
    CHECK(mr_mq_send(&mq, &a, MR_NO_WAIT) == MR_OK);
    CHECK(mr_mq_send(&mq, &b, MR_NO_WAIT) == MR_OK);

    /* t_hi tries URGENT send with 2-tick timeout -> blocks with MR_TF_MQ_URGENT. */
    CHECK(mr_mq_send_urgent(&mq, &u, 2u) == MR_OK);
    CHECK(mr_task_self() == &t_lo);
    CHECK((t_hi.sched_flags & MR_TF_MQ_URGENT) != 0u);

    /* Expire timeout -> ghost tag AND wait_msg MUST be cleared! */
    fire_tick();
    fire_tick();
    CHECK(mr_task_self() == &t_hi);
    CHECK(t_hi.wait_err == MR_ERR_TIMEOUT);
    CHECK((t_hi.sched_flags & MR_TF_MQ_URGENT) == 0u);
    CHECK(t_hi.wait_msg == NULL);

    /* Now t_hi performs a NORMAL blocking send (42) -> must NOT jump to head! */
    CHECK(mr_mq_send(&mq, &n, MR_WAIT_FOREVER) == MR_OK);
    CHECK(mr_task_self() == &t_lo);
    CHECK((t_hi.sched_flags & MR_TF_MQ_URGENT) == 0u);

    CHECK(mr_mq_recv(&mq, &out, MR_NO_WAIT) == MR_OK); CHECK(out == 1u);
    CHECK(mr_mq_recv(&mq, &out, MR_NO_WAIT) == MR_OK); CHECK(out == 2u);
    CHECK(mr_mq_recv(&mq, &out, MR_NO_WAIT) == MR_OK); CHECK(out == 42u);
    CHECK(mr_debug_verify_mq(&mq) == MR_OK);
    CHECK(mr_mq_deinit(&mq) == MR_OK);
}

static void test_mailbox_sbo_and_i10_fault_injection(void) {
    mr_mq_t   mb, sbo_q;
    void     *mb_buf[2];
    sbo_msg_t sbo_buf[2];
    uint8_t   payload_a[8] = {1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u};
    uint8_t   large_pkt[64];
    void     *tx_ptr, *rx_ptr = NULL;
    sbo_msg_t sm, rm;

    reset_env();
    memset(large_pkt, 0x5Au, sizeof(large_pkt));

    /* Zero-copy Mailbox mode (msg_size = sizeof(void *)). */
    CHECK(mr_mq_init(&mb, mb_buf, sizeof(void *), 2u) == MR_OK);
    tx_ptr = payload_a;
    CHECK(mr_mq_send(&mb, &tx_ptr, MR_NO_WAIT) == MR_OK);
    CHECK(mr_mq_recv(&mb, &rx_ptr, MR_NO_WAIT) == MR_OK);
    CHECK(rx_ptr == payload_a);

    /* User-space SBO (inline small copy + large zero-copy pointer). */
    CHECK(mr_mq_init(&sbo_q, sbo_buf, sizeof(sbo_msg_t), 2u) == MR_OK);
    sm.is_ptr = 0u; sm.len = 4u; sm.data.inline_bytes[0] = 0xABu;
    CHECK(mr_mq_send(&sbo_q, &sm, MR_NO_WAIT) == MR_OK);
    sm.is_ptr = 1u; sm.len = 64u; sm.data.ptr = large_pkt;
    CHECK(mr_mq_send(&sbo_q, &sm, MR_NO_WAIT) == MR_OK);
    CHECK(mr_mq_recv(&sbo_q, &rm, MR_NO_WAIT) == MR_OK);
    CHECK((rm.is_ptr == 0u) && (rm.data.inline_bytes[0] == 0xABu));
    CHECK(mr_mq_recv(&sbo_q, &rm, MR_NO_WAIT) == MR_OK);
    CHECK((rm.is_ptr == 1u) && (rm.data.ptr == large_pkt));

    /* I10 fault injection: corrupt tail vs (head+count)%capacity. */
    CHECK(mr_debug_verify_mq(&mb) == MR_OK);
    {
        uint16_t saved_tail = mb.tail;
        mb.tail = (uint16_t)((saved_tail + 1u) % mb.capacity);
        CHECK(mr_debug_verify_mq(&mb) == MR_ERR_STATE);
        mb.tail = saved_tail;
    }
    CHECK(mr_debug_verify_mq(&mb) == MR_OK);

    CHECK(mr_mq_deinit(&mb) == MR_OK);
    CHECK(mr_mq_deinit(&sbo_q) == MR_OK);
}

int main(void) {
    test_init_deinit_and_contracts();
    test_value_copy_fifo_and_urgent_wrap();
    test_direct_handoff_and_isr_wake();
    test_bidirectional_full_blocking_and_urgent_ordering();
    test_timeout_clears_ghost_urgent_tag();
    test_mailbox_sbo_and_i10_fault_injection();

    printf("test_s5c_mq: %u passed, %u failed\n", g_pass, g_fail);
    return (g_fail == 0u) ? 0 : 1;
}

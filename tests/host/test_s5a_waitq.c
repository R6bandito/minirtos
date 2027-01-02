#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "minirtos.h"
#include "mr_internal.h"
#include "mr_port_host.h"

/*
 * Step 5-A host unit tests:
 *   - Shared IPC blocking/wakeup engine (`src/mr_waitq.c`)
 *   - Priority-ordered wakeup with FIFO tie-break
 *   - Finite timeout linking into `g_mr_tick_list` + early wake unlinking
 *   - Timeout expiry via `mr_tick_isr()`
 *   - Validation gates (`sched_lock`, `Idle`, non-RUNNING, invalid timeout)
 *   - Skeleton linkability smoke test for `mr_sem_*` and `mr_mq_*`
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

static mr_task_t t_hi, t_mid1, t_mid2, t_lo;
MR_STACK_DEFINE(s_hi, 256);
MR_STACK_DEFINE(s_mid1, 256);
MR_STACK_DEFINE(s_mid2, 256);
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
    memset(&t_mid1, 0, sizeof(t_mid1));
    memset(&t_mid2, 0, sizeof(t_mid2));
    memset(&t_lo, 0, sizeof(t_lo));
}

static void fire_tick(void) {
    mr_host_set_in_isr(true);
    mr_tick_isr();
    mr_host_set_in_isr(false);
}

static void block_self_helper(mr_waitq_t *wq, void *obj, mr_tick_t timeout) {
    mr_irq_state_t s = mr_port_irq_save();
    CHECK(mr_waitq_prepare_block(timeout) == MR_OK);
    mr_waitq_block_current(wq, obj, timeout);
    mr_port_irq_restore(s);
}

static void test_prepare_block_gates(void) {
    mr_irq_state_t s;
    reset_env();

    s = mr_port_irq_save();
    CHECK(mr_waitq_prepare_block(10u) == MR_ERR_STATE);
    mr_port_irq_restore(s);

    CHECK(mr_kernel_init() == MR_OK);
    s = mr_port_irq_save();
    CHECK(mr_waitq_prepare_block(10u) == MR_ERR_STATE);
    mr_port_irq_restore(s);

    CHECK(mr_kernel_start() == MR_OK);
    /* Idle task must not block. */
    s = mr_port_irq_save();
    CHECK(mr_waitq_prepare_block(10u) == MR_ERR_STATE);
    CHECK(mr_waitq_prepare_block(MR_WAIT_FOREVER) == MR_ERR_STATE);
    mr_port_irq_restore(s);

    /* Normal user task. */
    CHECK(mr_task_init(&t_hi, "hi", dummy_task, NULL, 5u, s_hi, sizeof(s_hi), 10u) == MR_OK);
    CHECK(mr_task_self() == &t_hi);

    s = mr_port_irq_save();
    CHECK(mr_waitq_prepare_block(MR_WAIT_FOREVER) == MR_OK);
    CHECK(mr_waitq_prepare_block(1u) == MR_OK);
    CHECK(mr_waitq_prepare_block(MR_TICK_MAX_DELAY) == MR_OK);
    CHECK(mr_waitq_prepare_block((mr_tick_t)(MR_TICK_MAX_DELAY + 1u)) == MR_ERR_INVAL);
    mr_port_irq_restore(s);

    /* Under sched_lock: blocking refused. */
    CHECK(mr_sched_lock() == MR_OK);
    s = mr_port_irq_save();
    CHECK(mr_waitq_prepare_block(10u) == MR_ERR_STATE);
    CHECK(mr_waitq_prepare_block(MR_WAIT_FOREVER) == MR_ERR_STATE);
    mr_port_irq_restore(s);
    CHECK(mr_sched_unlock() == MR_OK);
}

static void test_priority_and_fifo_wake_order(void) {
    mr_waitq_t     wq;
    mr_irq_state_t s;
    mr_task_t     *w;
    int            obj = 0x1234;

    reset_env();
    mr_waitq_init(&wq);

    CHECK(mr_kernel_init() == MR_OK);
    CHECK(mr_task_init(&t_hi,   "hi",   dummy_task, NULL, 4u,  s_hi,   sizeof(s_hi),   6u) == MR_OK);
    CHECK(mr_task_init(&t_mid1, "mid1", dummy_task, NULL, 10u, s_mid1, sizeof(s_mid1), 6u) == MR_OK);
    CHECK(mr_task_init(&t_mid2, "mid2", dummy_task, NULL, 10u, s_mid2, sizeof(s_mid2), 6u) == MR_OK);
    CHECK(mr_task_init(&t_lo,   "lo",   dummy_task, NULL, 20u, s_lo,   sizeof(s_lo),   6u) == MR_OK);
    CHECK(mr_kernel_start() == MR_OK);

    /* All 4 block on wq: t_hi(4), t_mid1(10), t_mid2(10), t_lo(20). */
    t_mid1.slice_rem = 2u;
    block_self_helper(&wq, &obj, MR_WAIT_FOREVER); /* t_hi */
    block_self_helper(&wq, &obj, MR_WAIT_FOREVER); /* t_mid1 */
    block_self_helper(&wq, &obj, MR_WAIT_FOREVER); /* t_mid2 */
    block_self_helper(&wq, &obj, MR_WAIT_FOREVER); /* t_lo */
    CHECK(mr_task_self() == mr_sched_get_idle_tcb());
    CHECK(mr_list_empty(&g_mr_tick_list));
    CHECK(mr_debug_verify_invariants() == MR_OK);

    /* Wake order MUST be: t_hi -> t_mid1 -> t_mid2 -> t_lo -> NULL. */
    s = mr_port_irq_save();
    w = mr_waitq_wake_one(&wq, MR_OK);
    CHECK(w == &t_hi);
    CHECK(w->wait_err == MR_OK);
    CHECK(w->wait_obj == NULL);
    CHECK(w->state == (uint8_t)MR_TASK_STATE_READY);

    w = mr_waitq_wake_one(&wq, MR_OK);
    CHECK(w == &t_mid1);
    CHECK(w->slice_rem == w->time_slice); /* fresh quantum granted */

    w = mr_waitq_wake_one(&wq, MR_OK);
    CHECK(w == &t_mid2);

    w = mr_waitq_wake_one(&wq, MR_OK);
    CHECK(w == &t_lo);

    CHECK(mr_waitq_wake_one(&wq, MR_OK) == NULL);
    CHECK(mr_waitq_empty(&wq));
    mr_sched_reschedule();
    mr_port_irq_restore(s);

    CHECK(mr_task_self() == &t_hi);
    CHECK(mr_debug_verify_invariants() == MR_OK);
}

static void test_finite_wait_early_wake_and_timeout(void) {
    mr_waitq_t     wq;
    mr_irq_state_t s;
    mr_task_t     *w;
    int            obj = 0x5678;

    reset_env();
    mr_waitq_init(&wq);

    CHECK(mr_kernel_init() == MR_OK);
    CHECK(mr_task_init(&t_hi, "hi", dummy_task, NULL, 5u,  s_hi,   sizeof(s_hi),   8u) == MR_OK);
    CHECK(mr_task_init(&t_lo, "lo", dummy_task, NULL, 15u, s_lo,   sizeof(s_lo),   8u) == MR_OK);
    CHECK(mr_kernel_start() == MR_OK);

    /* Both block with finite timeout: t_hi(5 ticks), t_lo(3 ticks). */
    block_self_helper(&wq, &obj, 5u);
    block_self_helper(&wq, &obj, 3u);
    CHECK(mr_task_self() == mr_sched_get_idle_tcb());
    CHECK(!mr_list_empty(&g_mr_tick_list));
    CHECK(mr_debug_verify_invariants() == MR_OK);

    /* Early wake t_hi before timeout -> MUST unlink timer_node cleanly! */
    s = mr_port_irq_save();
    w = mr_waitq_wake_one(&wq, MR_OK);
    CHECK(w == &t_hi);
    CHECK(!mr_list_is_linked(&t_hi.timer_node));
    CHECK(t_hi.wait_err == MR_OK);
    mr_sched_reschedule();
    mr_port_irq_restore(s);
    CHECK(mr_task_self() == &t_hi);
    CHECK(mr_debug_verify_invariants() == MR_OK);

    /* Advance 3 ticks -> t_lo times out via mr_tick_isr()! */
    fire_tick();
    fire_tick();
    CHECK(mr_task_get_state(&t_lo) == MR_TASK_STATE_BLOCKED);
    fire_tick();
    CHECK(mr_task_get_state(&t_lo) == MR_TASK_STATE_READY);
    CHECK(t_lo.wait_err == MR_ERR_TIMEOUT);
    CHECK(t_lo.wait_obj == NULL);
    CHECK(mr_waitq_empty(&wq));
    CHECK(mr_list_empty(&g_mr_tick_list));
    CHECK(mr_debug_verify_invariants() == MR_OK);
}

static void test_skeleton_symbols_link(void) {
    mr_sem_t sem;
    mr_mq_t  mq;
    uint32_t cnt32 = 0u;
    uint16_t cnt16 = 0u;
    uint32_t buf[4];

    memset(&sem, 0, sizeof(sem));
    memset(&mq, 0, sizeof(mq));
    /* Both mr_sem (5-B) and mr_mq (5-C) are now live implementations. */
    CHECK(mr_sem_init(&sem, 0u, 1u) == MR_OK);
    CHECK(mr_sem_get_count(&sem, &cnt32) == MR_OK);
    CHECK(cnt32 == 0u);
    CHECK(mr_sem_deinit(&sem) == MR_OK);
    CHECK(mr_mq_init(&mq, buf, sizeof(uint32_t), 4u) == MR_OK);
    CHECK(mr_mq_get_count(&mq, &cnt16) == MR_OK);
    CHECK(cnt16 == 0u);
    CHECK(mr_mq_deinit(&mq) == MR_OK);
}

static mr_panic_reason_t g_last_panic = MR_PANIC_NONE;

static void panic_capture(mr_panic_reason_t reason, const mr_task_t *fault_task) {
    (void)fault_task;
    g_last_panic = reason;
}

static void test_block_current_null_guard(void) {
    mr_waitq_t     wq;
    mr_irq_state_t s;
    int            obj = 1;

    reset_env();
    mr_waitq_init(&wq);
    mr_panic_hook_set(panic_capture);
    CHECK(mr_kernel_init() == MR_OK);
    CHECK(mr_task_init(&t_hi, "hi", dummy_task, NULL, 5u, s_hi, sizeof(s_hi), 8u) == MR_OK);
    CHECK(mr_kernel_start() == MR_OK);

    /* NULL wait_obj must panic immediately instead of corrupting readyq/waitq. */
    g_last_panic = MR_PANIC_NONE;
    s = mr_port_irq_save();
    mr_waitq_block_current(&wq, NULL, 5u);
    mr_port_irq_restore(s);
    CHECK(g_last_panic == MR_PANIC_INTERNAL);

    /* NULL wq must also panic immediately. */
    g_last_panic = MR_PANIC_NONE;
    s = mr_port_irq_save();
    mr_waitq_block_current(NULL, &obj, 5u);
    mr_port_irq_restore(s);
    CHECK(g_last_panic == MR_PANIC_INTERNAL);
}

int main(void) {
    test_prepare_block_gates();
    test_priority_and_fifo_wake_order();
    test_finite_wait_early_wake_and_timeout();
    test_skeleton_symbols_link();
    test_block_current_null_guard();

    printf("test_s5a_waitq: %u passed, %u failed\n", g_pass, g_fail);
    return (g_fail == 0u) ? 0 : 1;
}

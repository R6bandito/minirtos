#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "minirtos.h"
#include "mr_internal.h"
#include "mr_port_host.h"

/*
 * Step 4 host unit tests:
 *   - Decoupled mr_tick_isr() early-return before RUNNING
 *   - mr_task_delay() error contracts & delay(0) == yield
 *   - Multi-task staggered & same-tick FIFO wakeup ordering
 *   - Modulo-2^32 rollover wrap-around (0xFFFFFFF0 -> 0x00000010)
 *   - Round-robin time-slice decrement, single-task no-op, Idle skip
 *   - Anti-starvation: higher-priority preemption MUST preserve slice_rem
 *   - Co-tick wakeup + slice expiry rotation order
 *   - Tick progression & deferred switch under mr_sched_lock()
 *   - Timed IPC wait simulation (MR_ERR_TIMEOUT + waitq unlink)
 *   - MR_MS_TO_TICKS_AT_LEAST(ms) guard-tick rounding
 *   - Level-2 invariant I7 (ordering + BLOCKED-only state) fault injection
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

static mr_task_t t1, t2, t3, t_hi;
MR_STACK_DEFINE(s1, 256);
MR_STACK_DEFINE(s2, 256);
MR_STACK_DEFINE(s3, 256);
MR_STACK_DEFINE(s_hi, 256);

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
    memset(&t1, 0, sizeof(t1));
    memset(&t2, 0, sizeof(t2));
    memset(&t3, 0, sizeof(t3));
    memset(&t_hi, 0, sizeof(t_hi));
}

static void fire_tick(void) {
    mr_host_set_in_isr(true);
    mr_tick_isr();
    mr_host_set_in_isr(false);
}

static void test_early_return_and_ms_macro(void) {
    reset_env();

    /* UNINIT: mr_tick_isr must be a safe no-op. */
    mr_tick_isr();
    CHECK(mr_tick_get() == 0u);
    CHECK(mr_host_get_yield_count() == 0u);

    /* INITED (not RUNNING yet): still early-returns safely. */
    CHECK(mr_kernel_init() == MR_OK);
    mr_tick_isr();
    CHECK(mr_tick_get() == 0u);
    CHECK(mr_debug_verify_invariants() == MR_OK);

    /* Verify MR_MS_TO_TICKS_AT_LEAST(ms) @ default 1000 Hz. */
    CHECK(MR_MS_TO_TICKS_AT_LEAST(1u) == 2u);
    CHECK(MR_MS_TO_TICKS_AT_LEAST(10u) == 11u);
    CHECK(MR_MS_TO_TICKS_AT_LEAST(100u) == 101u);
}

static void test_delay_error_contracts_and_zero(void) {
    reset_env();

    /* Before init: MR_ERR_STATE. */
    CHECK(mr_task_delay(5u) == MR_ERR_STATE);

    CHECK(mr_kernel_init() == MR_OK);
    CHECK(mr_task_delay(5u) == MR_ERR_STATE);

    /* ISR context rejected first. */
    mr_host_set_in_isr(true);
    CHECK(mr_task_delay(5u) == MR_ERR_ISR_CTX);
    CHECK(mr_task_delay(0u) == MR_ERR_ISR_CTX);
    CHECK(mr_task_delay(MR_WAIT_FOREVER) == MR_ERR_ISR_CTX);
    mr_host_set_in_isr(false);

    /* Create two equal-priority tasks + start. */
    CHECK(mr_task_init(&t1, "t1", dummy_task, NULL, 10u, s1, sizeof(s1), 4u) == MR_OK);
    CHECK(mr_task_init(&t2, "t2", dummy_task, NULL, 10u, s2, sizeof(s2), 4u) == MR_OK);
    CHECK(mr_kernel_start() == MR_OK);
    CHECK(mr_task_self() == &t1);

    /* Out-of-range finite delays rejected with MR_ERR_INVAL. */
    CHECK(mr_task_delay((mr_tick_t)(MR_TICK_MAX_DELAY + 1u)) == MR_ERR_INVAL);
    CHECK(mr_task_delay(MR_WAIT_FOREVER) == MR_ERR_INVAL);

    /* Under sched_lock: blocking delay rejected synchronously. */
    CHECK(mr_sched_lock() == MR_OK);
    CHECK(mr_task_delay(5u) == MR_ERR_STATE);
    CHECK(mr_task_delay(0u) == MR_ERR_STATE);
    CHECK(mr_sched_unlock() == MR_OK);

    /* delay(0) delegates to yield: rotates t1 -> t2 and resets t1->slice_rem. */
    t1.slice_rem = 1u;
    CHECK(mr_task_delay(0u) == MR_OK);
    CHECK(mr_task_self() == &t2);
    CHECK(t1.slice_rem == t1.time_slice);
    CHECK(mr_debug_verify_invariants() == MR_OK);

    /* Idle task itself must not block in mr_task_delay(). */
    CHECK(mr_task_delay(10u) == MR_OK); /* t2 sleeps */
    CHECK(mr_task_self() == &t1);
    CHECK(mr_task_delay(10u) == MR_OK); /* t1 sleeps -> Idle runs */
    CHECK(mr_task_self() == mr_sched_get_idle_tcb());
    CHECK(mr_task_delay(1u) == MR_ERR_STATE);
    CHECK(mr_debug_verify_invariants() == MR_OK);
}

static void test_staggered_and_same_tick_fifo_wake(void) {
    uint32_t i;
    reset_env();

    CHECK(mr_kernel_init() == MR_OK);
    CHECK(mr_task_init(&t1, "t1", dummy_task, NULL, 10u, s1, sizeof(s1), 10u) == MR_OK);
    CHECK(mr_task_init(&t2, "t2", dummy_task, NULL, 10u, s2, sizeof(s2), 10u) == MR_OK);
    CHECK(mr_task_init(&t3, "t3", dummy_task, NULL, 10u, s3, sizeof(s3), 10u) == MR_OK);
    CHECK(mr_kernel_start() == MR_OK);

    /* t1 & t2 both wake at tick 3 (FIFO: t1 before t2); t3 wakes at tick 5. */
    CHECK(mr_task_delay(3u) == MR_OK);
    CHECK(mr_task_self() == &t2);
    CHECK(mr_task_delay(3u) == MR_OK);
    CHECK(mr_task_self() == &t3);
    CHECK(mr_task_delay(5u) == MR_OK);
    CHECK(mr_task_self() == mr_sched_get_idle_tcb());
    CHECK(mr_debug_verify_invariants() == MR_OK);

    /* Ticks 1, 2: nobody wakes. */
    fire_tick();
    CHECK(mr_tick_get() == 1u);
    CHECK(mr_task_self() == mr_sched_get_idle_tcb());
    fire_tick();
    CHECK(mr_tick_get() == 2u);
    CHECK(mr_task_self() == mr_sched_get_idle_tcb());

    /* Tick 3: t1 and t2 wake in exact FIFO order; t1 takes CPU. */
    fire_tick();
    CHECK(mr_tick_get() == 3u);
    CHECK(mr_task_self() == &t1);
    CHECK(mr_task_get_state(&t2) == MR_TASK_STATE_READY);
    CHECK(mr_task_get_state(&t3) == MR_TASK_STATE_BLOCKED);
    CHECK(mr_debug_verify_invariants() == MR_OK);

    /* Tick 4, 5: t3 wakes at tick 5; tick_list becomes empty. */
    for (i = 0u; i < 2u; i++) {
        fire_tick();
    }
    CHECK(mr_tick_get() == 5u);
    CHECK(mr_task_get_state(&t3) == MR_TASK_STATE_READY);
    CHECK(mr_list_empty(&g_mr_tick_list));
    CHECK(mr_debug_verify_invariants() == MR_OK);
}

static void test_32bit_tick_rollover(void) {
    uint32_t i;
    reset_env();

    CHECK(mr_kernel_init() == MR_OK);
    CHECK(mr_task_init(&t1, "t1", dummy_task, NULL, 8u,  s1, sizeof(s1), 20u) == MR_OK);
    CHECK(mr_task_init(&t2, "t2", dummy_task, NULL, 10u, s2, sizeof(s2), 20u) == MR_OK);
    CHECK(mr_task_init(&t3, "t3", dummy_task, NULL, 12u, s3, sizeof(s3), 20u) == MR_OK);
    CHECK(mr_kernel_start() == MR_OK);

    /* Jump right before 32-bit rollover. */
    g_mr_tick = 0xFFFFFFF0u;

    /* t1 wakes at 0x00000000 (+16), t2 at 0x00000005 (+21), t3 at 0x00000010 (+32). */
    CHECK(mr_task_delay(16u) == MR_OK);
    CHECK(mr_task_self() == &t2);
    CHECK(mr_task_delay(21u) == MR_OK);
    CHECK(mr_task_self() == &t3);
    CHECK(mr_task_delay(32u) == MR_OK);
    CHECK(mr_task_self() == mr_sched_get_idle_tcb());

    CHECK(t1.wake_tick == 0x00000000u);
    CHECK(t2.wake_tick == 0x00000005u);
    CHECK(t3.wake_tick == 0x00000010u);
    CHECK(mr_debug_verify_invariants() == MR_OK);

    /* Advance 15 ticks -> 0xFFFFFFFF (nobody wakes yet). */
    for (i = 0u; i < 15u; i++) {
        fire_tick();
    }
    CHECK(mr_tick_get() == 0xFFFFFFFFu);
    CHECK(mr_task_self() == mr_sched_get_idle_tcb());
    CHECK(mr_debug_verify_invariants() == MR_OK);

    /* Tick 16 -> rolls to 0x00000000: t1 wakes! */
    fire_tick();
    CHECK(mr_tick_get() == 0x00000000u);
    CHECK(mr_task_self() == &t1);
    CHECK(mr_task_get_state(&t2) == MR_TASK_STATE_BLOCKED);

    /* Advance 5 more -> 0x00000005: t2 wakes! */
    for (i = 0u; i < 5u; i++) {
        fire_tick();
    }
    CHECK(mr_tick_get() == 0x00000005u);
    CHECK(mr_task_get_state(&t2) == MR_TASK_STATE_READY);
    CHECK(mr_task_get_state(&t3) == MR_TASK_STATE_BLOCKED);

    /* Advance 11 more -> 0x00000010: t3 wakes, tick list empty! */
    for (i = 0u; i < 11u; i++) {
        fire_tick();
    }
    CHECK(mr_tick_get() == 0x00000010u);
    CHECK(mr_task_get_state(&t3) == MR_TASK_STATE_READY);
    CHECK(mr_list_empty(&g_mr_tick_list));
    CHECK(mr_debug_verify_invariants() == MR_OK);
}

static void test_round_robin_and_anti_starvation(void) {
    uint32_t switches_before;
    reset_env();

    CHECK(mr_kernel_init() == MR_OK);
    CHECK(mr_task_init(&t1, "t1", dummy_task, NULL, 10u, s1, sizeof(s1), 3u) == MR_OK);
    CHECK(mr_kernel_start() == MR_OK);

    /* Single task at prio 10: slice decrements & resets with ZERO wasted switches. */
    switches_before = mr_host_get_switch_count();
    fire_tick();
    CHECK(t1.slice_rem == 2u);
    fire_tick();
    CHECK(t1.slice_rem == 1u);
    fire_tick();
    CHECK(t1.slice_rem == 3u);
    CHECK(mr_host_get_switch_count() == switches_before);

    /* Add equal-prio peer t2 -> rotates cleanly every 3 ticks. */
    CHECK(mr_task_init(&t2, "t2", dummy_task, NULL, 10u, s2, sizeof(s2), 3u) == MR_OK);
    CHECK(mr_task_self() == &t1);
    fire_tick();
    CHECK(t1.slice_rem == 2u);
    CHECK(mr_task_self() == &t1);
    fire_tick();
    CHECK(t1.slice_rem == 1u);
    fire_tick();
    CHECK(mr_task_self() == &t2);
    CHECK(t1.slice_rem == 3u);
    CHECK(t2.slice_rem == 3u);

    /* Anti-starvation: t2 runs 1 tick (slice_rem 3->2), then high-prio t_hi wakes
     * and preempts t2. t2 MUST keep slice_rem == 2 (NOT reset to 3)! */
    CHECK(mr_task_init(&t_hi, "hi", dummy_task, NULL, 4u, s_hi, sizeof(s_hi), 5u) == MR_OK);
    CHECK(mr_task_self() == &t_hi);
    CHECK(mr_task_delay(1u) == MR_OK); /* t_hi sleeps 1 tick -> t2 runs */
    CHECK(mr_task_self() == &t2);
    CHECK(t2.slice_rem == 3u);

    fire_tick(); /* t_hi wakes on this exact tick; t2 slice_rem goes 3->2 */
    CHECK(mr_task_self() == &t_hi);
    CHECK(t2.slice_rem == 2u);
    CHECK(mr_debug_verify_invariants() == MR_OK);

    /* When t_hi sleeps again, t2 resumes with its preserved slice_rem == 2. */
    CHECK(mr_task_delay(10u) == MR_OK);
    CHECK(mr_task_self() == &t2);
    CHECK(t2.slice_rem == 2u);
}

static void test_cotick_wake_and_slice_expiry(void) {
    reset_env();

    CHECK(mr_kernel_init() == MR_OK);
    CHECK(mr_task_init(&t1, "t1", dummy_task, NULL, 10u, s1, sizeof(s1), 2u) == MR_OK);
    CHECK(mr_task_init(&t2, "t2", dummy_task, NULL, 10u, s2, sizeof(s2), 2u) == MR_OK);
    CHECK(mr_kernel_start() == MR_OK);

    /* t2 sleeps for 2 ticks; t1 runs alone with slice_rem = 2. */
    CHECK(mr_task_delay(2u) == MR_OK); /* wait: t1 sleeps! swap roles cleanly: */
    CHECK(mr_task_self() == &t2);

    /* Now t2 runs with slice_rem == 2 and t1 wakes at tick 2. */
    fire_tick(); /* tick 1: t2 slice_rem 2->1 */
    CHECK(mr_task_self() == &t2);
    CHECK(t2.slice_rem == 1u);

    /* tick 2: t1 wakes AND joins lists[10], THEN t2 slice_rem hits 0 -> rotates to t1! */
    fire_tick();
    CHECK(mr_tick_get() == 2u);
    CHECK(mr_task_self() == &t1);
    CHECK(t1.slice_rem == t1.time_slice);
    CHECK(t2.slice_rem == t2.time_slice);
    CHECK(mr_debug_verify_invariants() == MR_OK);
}

static void test_tick_under_sched_lock_and_timed_wait(void) {
    mr_waitq_t fake_wq;
    reset_env();
    mr_waitq_init(&fake_wq);

    CHECK(mr_kernel_init() == MR_OK);
    CHECK(mr_task_init(&t1, "t1", dummy_task, NULL, 10u, s1, sizeof(s1), 10u) == MR_OK);
    CHECK(mr_task_init(&t_hi, "hi", dummy_task, NULL, 4u, s_hi, sizeof(s_hi), 10u) == MR_OK);
    CHECK(mr_kernel_start() == MR_OK);

    /* t_hi sleeps 2 ticks -> t1 runs. */
    CHECK(mr_task_delay(2u) == MR_OK);
    CHECK(mr_task_self() == &t1);

    /* Lock scheduler: tick STILL increments and wakes t_hi to READY, defers switch! */
    CHECK(mr_sched_lock() == MR_OK);
    fire_tick();
    fire_tick();
    CHECK(mr_tick_get() == 2u);
    CHECK(mr_task_self() == &t1);
    CHECK(mr_task_get_state(&t_hi) == MR_TASK_STATE_READY);
    CHECK(g_mr_need_resched);

    /* Outermost unlock immediately fires deferred switch to t_hi! */
    CHECK(mr_sched_unlock() == MR_OK);
    CHECK(mr_task_self() == &t_hi);

    /* Simulate timed IPC wait on t1 (waitq + tick_list simultaneously). */
    mr_readyq_remove(&g_mr_readyq, &t1);
    t1.state     = (uint8_t)MR_TASK_STATE_BLOCKED;
    t1.wait_obj  = &fake_wq;
    t1.wait_err  = MR_OK;
    t1.wake_tick = (mr_tick_t)(g_mr_tick + 3u);
    t1.sched_flags |= MR_TF_MQ_URGENT;
    mr_waitq_insert(&fake_wq, &t1);
    mr_tick_list_insert(&g_mr_tick_list, &t1);
    CHECK(mr_debug_verify_invariants() == MR_OK);

    fire_tick();
    fire_tick();
    fire_tick();
    CHECK(t1.wait_err == MR_ERR_TIMEOUT);
    CHECK(t1.wait_obj == NULL);
    CHECK((t1.sched_flags & MR_TF_MQ_URGENT) == 0u);
    CHECK(mr_waitq_empty(&fake_wq));
    CHECK(mr_task_get_state(&t1) == MR_TASK_STATE_READY);
    CHECK(mr_debug_verify_invariants() == MR_OK);
}

static void test_i7_audit_fault_injection(void) {
    reset_env();

    CHECK(mr_kernel_init() == MR_OK);
    CHECK(mr_task_init(&t1, "t1", dummy_task, NULL, 10u, s1, sizeof(s1), 10u) == MR_OK);
    CHECK(mr_task_init(&t2, "t2", dummy_task, NULL, 12u, s2, sizeof(s2), 10u) == MR_OK);
    CHECK(mr_kernel_start() == MR_OK);

    CHECK(mr_task_delay(5u) == MR_OK);
    CHECK(mr_task_delay(10u) == MR_OK);
    CHECK(mr_debug_verify_invariants() == MR_OK);

    /* Fault 1: break monotonic wake_tick ordering (even across rollover). */
    t1.wake_tick = 20u;
    t2.wake_tick = 10u;
    CHECK(mr_debug_verify_invariants() == MR_ERR_STATE);

    /* Restore valid order. */
    t1.wake_tick = 5u;
    t2.wake_tick = 10u;
    CHECK(mr_debug_verify_invariants() == MR_OK);

    /* Fault 2: wrongly mark a tick_list member READY. */
    t1.state = (uint8_t)MR_TASK_STATE_READY;
    CHECK(mr_debug_verify_invariants() == MR_ERR_STATE);
}

int main(void) {
    test_early_return_and_ms_macro();
    test_delay_error_contracts_and_zero();
    test_staggered_and_same_tick_fifo_wake();
    test_32bit_tick_rollover();
    test_round_robin_and_anti_starvation();
    test_cotick_wake_and_slice_expiry();
    test_tick_under_sched_lock_and_timed_wait();
    test_i7_audit_fault_injection();

    printf("test_s4_tick_delay: %u passed, %u failed\n", g_pass, g_fail);
    return (g_fail == 0u) ? 0 : 1;
}

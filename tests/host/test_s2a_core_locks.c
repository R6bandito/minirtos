#include <stdio.h>
#include <string.h>

#include "minirtos.h"
#include "mr_internal.h"
#include "mr_port_host.h"

/*
 * minirtos Step 2-A Host Unit Test Suite:
 *   1. Kernel state defaults, panic/idle hooks, and panic masking behavior
 *   2. Local-variable nested hard critical section (mr_irq_save / restore)
 *   3. Scheduler lock context guards (before RUNNING, inside ISR, underflow)
 *   4. Nested scheduler lock deferring PendSV until outermost unlock
 *   5. Simulated nested ISR + PendSV tail-chaining coalescing
 *   6. Yield inside hard critical section deferred until outer irq_restore(0)
 *
 * Output is strictly ASCII to avoid Windows PowerShell mojibake.
 */

static int g_pass = 0;
static int g_fail = 0;

static void record_check(int cond, const char *expr, const char *file, int line)
{
    if (cond) {
        g_pass++;
    } else {
        g_fail++;
        printf("  [FAIL] %s:%d: %s\n", file, line, expr);
    }
}

#define CHECK(cond) record_check((cond) ? 1 : 0, #cond, __FILE__, __LINE__)

/* Test spies for system hooks */
static uint32_t          g_panic_calls = 0u;
static mr_panic_reason_t g_last_panic_reason = MR_PANIC_NONE;
static const mr_task_t  *g_last_panic_task = NULL;
static bool              g_irq_masked_in_panic = false;
static uint32_t          g_idle_hook_calls = 0u;

static void spy_panic_hook(mr_panic_reason_t reason, const mr_task_t *fault_task)
{
    g_panic_calls++;
    g_last_panic_reason = reason;
    g_last_panic_task = fault_task;
    g_irq_masked_in_panic = mr_host_is_irq_masked();
}

static void spy_idle_hook(void)
{
    g_idle_hook_calls++;
}

static void reset_test_env(void)
{
    mr_host_reset();
    g_mr_curr_tcb        = NULL;
    g_mr_next_tcb        = NULL;
    g_mr_tick            = 0u;
    g_mr_sched_lock_nest = 0u;
    g_mr_need_resched    = false;
    g_mr_kernel_state    = MR_KERNEL_STATE_UNINIT;
    g_mr_panic_hook      = NULL;
    g_mr_idle_hook       = NULL;

    g_panic_calls         = 0u;
    g_last_panic_reason   = MR_PANIC_NONE;
    g_last_panic_task     = NULL;
    g_irq_masked_in_panic = false;
    g_idle_hook_calls     = 0u;
}

/* 1. Defaults, hooks, and panic masking */
static void test_hooks_and_panic(void)
{
    mr_task_t dummy_tcb;

    printf(" [Step 2-A.1] test_hooks_and_panic\n");
    reset_test_env();
    memset(&dummy_tcb, 0, sizeof(dummy_tcb));

    CHECK(mr_kernel_get_state() == MR_KERNEL_STATE_UNINIT);
    CHECK(MR_PORT_MIN_STACK_BYTES == 128u);
    CHECK(MR_CFG_BASEPRI_MASK == 0x50u);

    /* Default panic without user hook still masks IRQs and halts */
    mr_panic(MR_PANIC_INTERNAL, NULL);
    CHECK(mr_host_get_halt_count() == 1u);
    CHECK(mr_host_get_irq_mask() == MR_CFG_BASEPRI_MASK);

    /* Install panic & idle hooks */
    reset_test_env();
    mr_panic_hook_set(spy_panic_hook);
    mr_idle_hook_set(spy_idle_hook);
    CHECK(g_mr_panic_hook == spy_panic_hook);
    CHECK(g_mr_idle_hook == spy_idle_hook);
    g_mr_idle_hook();
    CHECK(g_idle_hook_calls == 1u);

    mr_panic(MR_PANIC_STACK_OVERFLOW, &dummy_tcb);
    CHECK(g_panic_calls == 1u);
    CHECK(g_last_panic_reason == MR_PANIC_STACK_OVERFLOW);
    CHECK(g_last_panic_task == &dummy_tcb);
    CHECK(g_irq_masked_in_panic == true);
    CHECK(mr_host_get_halt_count() == 1u);

    /* Clearing hook restores default */
    mr_panic_hook_set(NULL);
    CHECK(g_mr_panic_hook == NULL);
}

/* 2. Nested hard critical section via caller-local BASEPRI state */
static void test_nested_irq_save_restore(void)
{
    mr_irq_state_t s1, s2, s3;

    printf(" [Step 2-A.2] test_nested_irq_save_restore\n");
    reset_test_env();

    CHECK(!mr_host_is_irq_masked());
    CHECK(mr_host_get_irq_mask() == 0u);

    s1 = mr_irq_save();
    CHECK(s1 == 0u);
    CHECK(mr_host_get_irq_mask() == MR_CFG_BASEPRI_MASK);

    s2 = mr_irq_save();
    CHECK(s2 == MR_CFG_BASEPRI_MASK);
    CHECK(mr_host_get_irq_mask() == MR_CFG_BASEPRI_MASK);

    s3 = mr_irq_save();
    CHECK(s3 == MR_CFG_BASEPRI_MASK);

    mr_irq_restore(s3);
    CHECK(mr_host_get_irq_mask() == MR_CFG_BASEPRI_MASK);

    mr_irq_restore(s2);
    CHECK(mr_host_get_irq_mask() == MR_CFG_BASEPRI_MASK);

    mr_irq_restore(s1);
    CHECK(mr_host_get_irq_mask() == 0u);
    CHECK(!mr_host_is_irq_masked());
}

/* 3. Scheduler lock context guards */
static void test_sched_lock_guards(void)
{
    printf(" [Step 2-A.3] test_sched_lock_guards\n");
    reset_test_env();

    /* Rejected when UNINIT */
    CHECK(mr_sched_lock() == MR_ERR_STATE);
    CHECK(mr_sched_unlock() == MR_ERR_STATE);

    /* Rejected when INITED (not yet RUNNING) */
    g_mr_kernel_state = MR_KERNEL_STATE_INITED;
    CHECK(mr_sched_lock() == MR_ERR_STATE);
    CHECK(mr_sched_unlock() == MR_ERR_STATE);

    /* Rejected inside ISR even when RUNNING */
    g_mr_kernel_state = MR_KERNEL_STATE_RUNNING;
    CHECK(!mr_in_isr());
    mr_host_set_in_isr(true);
    CHECK(mr_in_isr());
    CHECK(mr_sched_lock() == MR_ERR_ISR_CTX);
    CHECK(mr_sched_unlock() == MR_ERR_ISR_CTX);
    mr_host_set_in_isr(false);
    CHECK(!mr_in_isr());

    /* Unlock underflow rejected in RUNNING thread mode */
    CHECK(mr_sched_unlock() == MR_ERR_STATE);
    CHECK(g_mr_sched_lock_nest == 0u);
}

/* 4. Nested scheduler lock & deferred resched on outermost unlock */
static void test_sched_lock_nesting_and_deferred_switch(void)
{
    mr_task_t t_low, t_high;

    printf(" [Step 2-A.4] test_sched_lock_nesting_and_deferred_switch\n");
    reset_test_env();
    memset(&t_low, 0, sizeof(t_low));
    memset(&t_high, 0, sizeof(t_high));

    t_low.eff_prio  = 20u;
    t_low.state     = (uint8_t)MR_TASK_STATE_RUNNING;
    t_high.eff_prio = 5u;
    t_high.state    = (uint8_t)MR_TASK_STATE_READY;
    mr_list_init(&t_low.sched_node);
    mr_list_init(&t_high.sched_node);
    mr_readyq_init(&g_mr_readyq);
    mr_readyq_insert_tail(&g_mr_readyq, &t_low);

    g_mr_kernel_state = MR_KERNEL_STATE_RUNNING;
    g_mr_curr_tcb     = &t_low;
    g_mr_next_tcb     = &t_low;

    CHECK(mr_sched_lock() == MR_OK);
    CHECK(g_mr_sched_lock_nest == 1u);
    CHECK(!mr_host_is_irq_masked()); /* Scheduler lock MUST keep interrupts enabled */

    CHECK(mr_sched_lock() == MR_OK);
    CHECK(g_mr_sched_lock_nest == 2u);

    /* Simulate a higher-priority task becoming ready while locked */
    mr_readyq_insert_tail(&g_mr_readyq, &t_high);
    mr_sched_reschedule();
    CHECK(g_mr_next_tcb == &t_high);
    CHECK(g_mr_need_resched == true);

    /* Inner unlock MUST NOT trigger switch */
    CHECK(mr_sched_unlock() == MR_OK);
    CHECK(g_mr_sched_lock_nest == 1u);
    CHECK(g_mr_need_resched == true);
    CHECK(mr_host_get_switch_count() == 0u);
    CHECK(g_mr_curr_tcb == &t_low);

    /* Outermost unlock fires deferred switch immediately */
    CHECK(mr_sched_unlock() == MR_OK);
    CHECK(g_mr_sched_lock_nest == 0u);
    CHECK(g_mr_need_resched == false);
    CHECK(mr_host_get_yield_count() == 1u);
    CHECK(mr_host_get_switch_count() == 1u);
    CHECK(g_mr_curr_tcb == &t_high);
    CHECK(t_high.state == (uint8_t)MR_TASK_STATE_RUNNING);
    CHECK(t_low.state == (uint8_t)MR_TASK_STATE_READY);

    /* Extra unlock still caught as underflow */
    CHECK(mr_sched_unlock() == MR_ERR_STATE);
}

/* 5. Nested ISR + PendSV tail-chaining coalescing */
static void test_isr_pendsv_coalescing(void)
{
    mr_task_t t_low, t_mid, t_high;

    printf(" [Step 2-A.5] test_isr_pendsv_coalescing\n");
    reset_test_env();
    memset(&t_low, 0, sizeof(t_low));
    memset(&t_mid, 0, sizeof(t_mid));
    memset(&t_high, 0, sizeof(t_high));

    g_mr_kernel_state = MR_KERNEL_STATE_RUNNING;
    g_mr_curr_tcb     = &t_low;
    g_mr_next_tcb     = &t_low;

    /* Outer UART ISR wakes t_mid */
    mr_host_set_in_isr(true);
    g_mr_next_tcb = &t_mid;
    mr_port_yield();
    CHECK(mr_host_is_pendsv_pending());
    CHECK(mr_host_get_switch_count() == 0u);
    CHECK(g_mr_curr_tcb == &t_low);

    /* Nested DMA ISR refreshes g_mr_next_tcb to t_high */
    g_mr_next_tcb = &t_high;
    mr_port_yield();
    CHECK(mr_host_is_pendsv_pending());
    CHECK(mr_host_get_yield_count() == 2u);
    CHECK(mr_host_get_switch_count() == 0u);
    CHECK(g_mr_curr_tcb == &t_low);

    /* Outermost ISR exits -> PendSV tail-chains ONCE straight to t_high */
    mr_host_set_in_isr(false);
    CHECK(!mr_host_is_pendsv_pending());
    CHECK(mr_host_get_switch_count() == 1u);
    CHECK(g_mr_curr_tcb == &t_high);
}

/* 6. Yield inside hard critical section waits for outer irq_restore(0) */
static void test_irq_masked_deferred_yield(void)
{
    mr_task_t t_a, t_b;
    mr_irq_state_t s1, s2;

    printf(" [Step 2-A.6] test_irq_masked_deferred_yield\n");
    reset_test_env();
    memset(&t_a, 0, sizeof(t_a));
    memset(&t_b, 0, sizeof(t_b));

    g_mr_kernel_state = MR_KERNEL_STATE_RUNNING;
    g_mr_curr_tcb     = &t_a;
    g_mr_next_tcb     = &t_a;

    s1 = mr_irq_save();
    s2 = mr_irq_save();

    g_mr_next_tcb = &t_b;
    mr_port_yield();
    CHECK(mr_host_is_pendsv_pending());
    CHECK(mr_host_get_switch_count() == 0u);
    CHECK(g_mr_curr_tcb == &t_a);

    /* Inner restore leaves BASEPRI raised -> still pending */
    mr_irq_restore(s2);
    CHECK(mr_host_is_pendsv_pending());
    CHECK(mr_host_get_switch_count() == 0u);
    CHECK(g_mr_curr_tcb == &t_a);

    /* Outer restore lowers BASEPRI to 0 -> PendSV fires immediately */
    mr_irq_restore(s1);
    CHECK(!mr_host_is_pendsv_pending());
    CHECK(mr_host_get_switch_count() == 1u);
    CHECK(g_mr_curr_tcb == &t_b);
}

int main(void)
{
    printf("=== minirtos Step 2-A Unit Tests ===\n");
    test_hooks_and_panic();
    test_nested_irq_save_restore();
    test_sched_lock_guards();
    test_sched_lock_nesting_and_deferred_switch();
    test_isr_pendsv_coalescing();
    test_irq_masked_deferred_yield();

    printf("=== Summary: %d passed, %d failed ===\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}

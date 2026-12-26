#include <stdio.h>
#include <string.h>

#include "minirtos.h"
#include "mr_internal.h"
#include "mr_port_host.h"

/*
 * minirtos Step 2-B Host Unit Test Suite:
 *   1. mr_kernel_init() lifecycle guards & built-in prio-31 Idle task invariants
 *   2. mr_kernel_start() guards & launching Idle when no user task exists
 *   3. mr_kernel_start() selecting highest-priority ready user task
 *   4. Dual-pointer mr_sched_reschedule(), slice_rem preservation & ISR coalescing
 *   5. Scheduler lock stale-debt cancellation when high-prio task leaves before unlock
 *   6. mr_sched_switch_context() DYING -> TERMINATED cleanup & stack canary panic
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

static uint32_t          g_panic_calls = 0u;
static mr_panic_reason_t g_last_panic_reason = MR_PANIC_NONE;
static const mr_task_t  *g_last_panic_task = NULL;

static void spy_panic_hook(mr_panic_reason_t reason, const mr_task_t *fault_task)
{
    g_panic_calls++;
    g_last_panic_reason = reason;
    g_last_panic_task   = fault_task;
}

static void reset_env(void)
{
    mr_host_reset();
    g_mr_kernel_state = MR_KERNEL_STATE_UNINIT;
    g_mr_panic_hook   = NULL;
    g_mr_idle_hook    = NULL;
    g_panic_calls     = 0u;
    g_last_panic_reason = MR_PANIC_NONE;
    g_last_panic_task   = NULL;
}

static void prep_fake_task(mr_task_t *tcb, mr_stack_elem_t *stack, size_t stack_bytes,
                           const char *name, uint8_t prio, uint32_t slice)
{
    memset(tcb, 0, sizeof(*tcb));
    stack[0]         = MR_STACK_CANARY_MAGIC;
    tcb->stack_base  = stack;
    tcb->stack_bytes = stack_bytes;
    tcb->magic       = MR_TASK_MAGIC_ALIVE;
    tcb->name        = name;
    tcb->state       = (uint8_t)MR_TASK_STATE_READY;
    tcb->base_prio   = prio;
    tcb->eff_prio    = prio;
    tcb->time_slice  = slice;
    tcb->slice_rem   = slice;
    mr_list_init(&tcb->sched_node);
    mr_list_init(&tcb->timer_node);
    mr_list_init(&tcb->all_node);
    mr_list_init(&tcb->held_mutex_list);
}

/* 1. mr_kernel_init() guards & built-in Idle task */
static void test_kernel_init_and_idle(void)
{
    const mr_task_t *idle;

    printf(" [Step 2-B.1] test_kernel_init_and_idle\n");
    reset_env();

    /* ISR rejected */
    mr_host_set_in_isr(true);
    CHECK(mr_kernel_init() == MR_ERR_ISR_CTX);
    CHECK(mr_kernel_get_state() == MR_KERNEL_STATE_UNINIT);
    mr_host_set_in_isr(false);

    /* Normal init mounts built-in Idle at prio 31 */
    CHECK(mr_kernel_init() == MR_OK);
    CHECK(mr_kernel_get_state() == MR_KERNEL_STATE_INITED);
    CHECK(g_mr_readyq.bitmap == ((uint32_t)1u << MR_PRIO_IDLE));
    CHECK(g_mr_curr_tcb == NULL);
    CHECK(g_mr_next_tcb == NULL);

    idle = mr_sched_get_idle_tcb();
    CHECK(idle != NULL);
    CHECK(idle->magic == MR_TASK_MAGIC_ALIVE);
    CHECK(idle->base_prio == MR_PRIO_IDLE);
    CHECK(idle->eff_prio == MR_PRIO_IDLE);
    CHECK(idle->sched_flags == MR_TF_IDLE);
    CHECK(idle->state == (uint8_t)MR_TASK_STATE_READY);
    CHECK(idle->exc_return == 0xFFFFFFFDu);
    CHECK(idle->stack_base[0] == MR_STACK_CANARY_MAGIC);
    CHECK(mr_readyq_peek_highest(&g_mr_readyq) == idle);

    /* Re-init before start safely resets state */
    CHECK(mr_kernel_init() == MR_OK);
    CHECK(g_mr_readyq.bitmap == ((uint32_t)1u << MR_PRIO_IDLE));
    CHECK(mr_list_is_linked(&idle->all_node));

    /* Ensure no spurious PendSV while INITED */
    mr_sched_reschedule();
    CHECK(mr_host_get_yield_count() == 0u);
}

/* 2. mr_kernel_start() guards & Idle-only start */
static void test_kernel_start_idle_only(void)
{
    const mr_task_t *idle;

    printf(" [Step 2-B.2] test_kernel_start_idle_only\n");
    reset_env();

    /* Rejected before init */
    CHECK(mr_kernel_start() == MR_ERR_STATE);

    CHECK(mr_kernel_init() == MR_OK);

    /* Rejected in ISR */
    mr_host_set_in_isr(true);
    CHECK(mr_kernel_start() == MR_ERR_ISR_CTX);
    mr_host_set_in_isr(false);

    /* Starts built-in Idle when no user task exists */
    CHECK(mr_kernel_start() == MR_OK);
    idle = mr_sched_get_idle_tcb();
    CHECK(mr_kernel_get_state() == MR_KERNEL_STATE_RUNNING);
    CHECK(mr_host_get_start_count() == 1u);
    CHECK(g_mr_curr_tcb == idle);
    CHECK(g_mr_next_tcb == idle);
    CHECK(idle->state == (uint8_t)MR_TASK_STATE_RUNNING);

    /* Re-init and double-start both rejected once RUNNING */
    CHECK(mr_kernel_init() == MR_ERR_STATE);
    CHECK(mr_kernel_start() == MR_ERR_STATE);
}

/* 3. mr_kernel_start() picks highest-priority user task */
static void test_kernel_start_picks_highest(void)
{
    mr_task_t t_low, t_high;
    MR_STACK_DEFINE(st_low, 128u);
    MR_STACK_DEFINE(st_high, 128u);
    const mr_task_t *idle;

    printf(" [Step 2-B.3] test_kernel_start_picks_highest\n");
    reset_env();
    CHECK(mr_kernel_init() == MR_OK);

    prep_fake_task(&t_low,  st_low,  sizeof(st_low),  "low",  20u, 10u);
    prep_fake_task(&t_high, st_high, sizeof(st_high), "high", 3u,  5u);
    mr_readyq_insert_tail(&g_mr_readyq, &t_low);
    mr_readyq_insert_tail(&g_mr_readyq, &t_high);

    CHECK(mr_kernel_start() == MR_OK);
    idle = mr_sched_get_idle_tcb();
    CHECK(g_mr_curr_tcb == &t_high);
    CHECK(g_mr_next_tcb == &t_high);
    CHECK(t_high.state == (uint8_t)MR_TASK_STATE_RUNNING);
    CHECK(t_low.state  == (uint8_t)MR_TASK_STATE_READY);
    CHECK(idle->state  == (uint8_t)MR_TASK_STATE_READY);
}

/* 4. Dual-pointer reschedule, anti-starvation slice_rem & ISR coalescing */
static void test_reschedule_slice_and_coalesce(void)
{
    mr_task_t t_low, t_mid, t_high;
    MR_STACK_DEFINE(st_low, 128u);
    MR_STACK_DEFINE(st_mid, 128u);
    MR_STACK_DEFINE(st_high, 128u);

    printf(" [Step 2-B.4] test_reschedule_slice_and_coalesce\n");
    reset_env();
    CHECK(mr_kernel_init() == MR_OK);

    prep_fake_task(&t_low,  st_low,  sizeof(st_low),  "low",  20u, 10u);
    prep_fake_task(&t_mid,  st_mid,  sizeof(st_mid),  "mid",  10u, 8u);
    prep_fake_task(&t_high, st_high, sizeof(st_high), "high", 2u,  5u);
    mr_readyq_insert_tail(&g_mr_readyq, &t_low);
    CHECK(mr_kernel_start() == MR_OK);

    /* Simulate t_low having already consumed 3 ticks of its 10-tick slice */
    t_low.slice_rem = 7u;

    /* Nested ISR wakes t_mid, then t_high -> only 1 PendSV switch executes */
    mr_host_set_in_isr(true);
    mr_readyq_insert_tail(&g_mr_readyq, &t_mid);
    mr_sched_reschedule();
    CHECK(g_mr_next_tcb == &t_mid);
    CHECK(g_mr_curr_tcb == &t_low);

    mr_readyq_insert_tail(&g_mr_readyq, &t_high);
    mr_sched_reschedule();
    CHECK(g_mr_next_tcb == &t_high);
    CHECK(g_mr_curr_tcb == &t_low);
    CHECK(mr_host_get_switch_count() == 0u);

    /* Outermost ISR exits -> switches straight from t_low to t_high */
    mr_host_set_in_isr(false);
    CHECK(mr_host_get_switch_count() == 1u);
    CHECK(g_mr_curr_tcb == &t_high);
    CHECK(t_high.state == (uint8_t)MR_TASK_STATE_RUNNING);
    CHECK(t_low.state  == (uint8_t)MR_TASK_STATE_READY);
    CHECK(t_low.slice_rem == 7u); /* Anti-starvation rule: MUST NOT reset! */
    CHECK(t_mid.state  == (uint8_t)MR_TASK_STATE_READY);
}

/* 5. Stale sched_lock debt cancels cleanly when high-prio task exits lock window */
static void test_sched_lock_stale_debt_cancel(void)
{
    mr_task_t t_low, t_high;
    MR_STACK_DEFINE(st_low, 128u);
    MR_STACK_DEFINE(st_high, 128u);

    printf(" [Step 2-B.5] test_sched_lock_stale_debt_cancel\n");
    reset_env();
    CHECK(mr_kernel_init() == MR_OK);

    prep_fake_task(&t_low,  st_low,  sizeof(st_low),  "low",  20u, 10u);
    prep_fake_task(&t_high, st_high, sizeof(st_high), "high", 2u,  5u);
    mr_readyq_insert_tail(&g_mr_readyq, &t_low);
    CHECK(mr_kernel_start() == MR_OK);

    CHECK(mr_sched_lock() == MR_OK);
    mr_readyq_insert_tail(&g_mr_readyq, &t_high);
    mr_sched_reschedule();
    CHECK(g_mr_need_resched == true);

    /* High-priority task leaves again before unlock */
    mr_readyq_remove(&g_mr_readyq, &t_high);
    mr_sched_reschedule();
    CHECK(g_mr_need_resched == false);

    CHECK(mr_sched_unlock() == MR_OK);
    CHECK(mr_host_get_yield_count() == 0u);
    CHECK(mr_host_get_switch_count() == 0u);
    CHECK(g_mr_curr_tcb == &t_low);
}

/* 6. DYING -> TERMINATED cleanup timing & stack canary overflow panic */
static void test_dying_cleanup_and_canary_panic(void)
{
    mr_task_t t_self, t_next;
    MR_STACK_DEFINE(st_self, 128u);
    MR_STACK_DEFINE(st_next, 128u);

    printf(" [Step 2-B.6] test_dying_cleanup_and_canary_panic\n");
    reset_env();
    mr_panic_hook_set(spy_panic_hook);
    CHECK(mr_kernel_init() == MR_OK);

    prep_fake_task(&t_self, st_self, sizeof(st_self), "self", 5u, 10u);
    prep_fake_task(&t_next, st_next, sizeof(st_next), "next", 10u, 10u);
    mr_readyq_insert_tail(&g_mr_readyq, &t_self);
    mr_readyq_insert_tail(&g_mr_readyq, &t_next);
    CHECK(mr_kernel_start() == MR_OK);
    CHECK(g_mr_curr_tcb == &t_self);

    /* Defer PendSV to inspect intermediate DYING window before switch */
    mr_host_set_defer_pendsv(true);
    mr_readyq_remove(&g_mr_readyq, &t_self);
    t_self.state = (uint8_t)MR_TASK_STATE_DYING;
    mr_sched_reschedule();

    /* Before PSP moves off t_self's stack, magic MUST remain alive */
    CHECK(mr_host_is_pendsv_pending());
    CHECK(t_self.state == (uint8_t)MR_TASK_STATE_DYING);
    CHECK(t_self.magic == MR_TASK_MAGIC_ALIVE);

    /* Flush PendSV -> magic cleared and memory returned immediately */
    mr_host_flush_pendsv();
    CHECK(g_mr_curr_tcb == &t_next);
    CHECK(t_next.state == (uint8_t)MR_TASK_STATE_RUNNING);
    CHECK(t_self.state == (uint8_t)MR_TASK_STATE_TERMINATED);
    CHECK(t_self.magic == 0u);
    CHECK(g_panic_calls == 0u);

    /* Corrupt t_next's bottom-of-stack canary -> panic on switch */
    mr_host_set_defer_pendsv(false);
    t_next.stack_base[0] = 0x123456789ABCDEF0ULL;
    mr_readyq_remove(&g_mr_readyq, &t_next);
    mr_sched_reschedule();

    CHECK(g_panic_calls == 1u);
    CHECK(g_last_panic_reason == MR_PANIC_STACK_OVERFLOW);
    CHECK(g_last_panic_task == &t_next);
    CHECK(mr_host_get_halt_count() == 1u);
}

int main(void)
{
    printf("=== minirtos Step 2-B Unit Tests ===\n");
    test_kernel_init_and_idle();
    test_kernel_start_idle_only();
    test_kernel_start_picks_highest();
    test_reschedule_slice_and_coalesce();
    test_sched_lock_stale_debt_cancel();
    test_dying_cleanup_and_canary_panic();

    printf("=== Summary: %d passed, %d failed ===\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}

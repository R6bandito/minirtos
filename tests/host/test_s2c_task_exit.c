#include <stdio.h>
#include <string.h>

#include "minirtos.h"
#include "mr_internal.h"
#include "mr_port_host.h"

/*
 * minirtos Step 2-C (mr_task_exit) Host Unit Test Suite:
 *   1. Illegal contexts (UNINIT, INITED, ISR, Idle, sched_lock > 0) panic
 *   2. Self-exit while holding a mutex triggers MR_PANIC_EXIT_WITH_MUTEX
 *   3. Deferred PendSV DYING window: unlinked from readyq/all_tasks, magic kept
 *      alive, re-init rejected (MR_ERR_BUSY), double-exit panics
 *   4. Post-PendSV handover clears magic & sets TERMINATED for instant reuse
 *   5. Sole user task self-exit falls back cleanly to built-in Idle (prio 31)
 *   6. mr_task_exit_trampoline() (task return path) performs identical exit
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

static void reset_panic_spy(void)
{
    g_panic_calls       = 0u;
    g_last_panic_reason = MR_PANIC_NONE;
    g_last_panic_task   = NULL;
}

static void reset_env(void)
{
    mr_host_reset();
    g_mr_kernel_state = MR_KERNEL_STATE_UNINIT;
    g_mr_panic_hook   = NULL;
    g_mr_idle_hook    = NULL;
    reset_panic_spy();
    mr_panic_hook_set(spy_panic_hook);
}

static void dummy_entry(void *arg)
{
    (void)arg;
}

/* 1. Illegal call guards */
static void test_exit_guards(void)
{
    mr_task_t t_a;
    MR_STACK_DEFINE(st_a, 128u);
    const mr_task_t *idle;

    printf(" [Exit.1] test_exit_guards\n");
    reset_env();

    /* UNINIT */
    mr_task_exit();
    CHECK(g_panic_calls == 1u);
    CHECK(g_last_panic_reason == MR_PANIC_INTERNAL);

    /* INITED (not started) */
    reset_env();
    CHECK(mr_kernel_init() == MR_OK);
    mr_task_exit();
    CHECK(g_panic_calls == 1u);
    CHECK(g_last_panic_reason == MR_PANIC_INTERNAL);

    /* Idle task attempting self-exit */
    CHECK(mr_kernel_start() == MR_OK);
    idle = mr_sched_get_idle_tcb();
    CHECK(g_mr_curr_tcb == idle);
    reset_panic_spy();
    mr_task_exit();
    CHECK(g_panic_calls == 1u);
    CHECK(g_last_panic_reason == MR_PANIC_INTERNAL);
    CHECK(g_last_panic_task == idle);
    CHECK(idle->state == (uint8_t)MR_TASK_STATE_RUNNING);

    /* ISR context */
    reset_env();
    CHECK(mr_kernel_init() == MR_OK);
    CHECK(mr_task_init(&t_a, "a", dummy_entry, NULL, 5u, st_a, sizeof(st_a), 10u) == MR_OK);
    CHECK(mr_kernel_start() == MR_OK);
    mr_host_set_in_isr(true);
    mr_task_exit();
    CHECK(g_panic_calls == 1u);
    CHECK(g_last_panic_reason == MR_PANIC_INTERNAL);
    mr_host_set_in_isr(false);
    CHECK(t_a.state == (uint8_t)MR_TASK_STATE_RUNNING);

    /* Exit while scheduler is locked */
    reset_env();
    CHECK(mr_kernel_init() == MR_OK);
    CHECK(mr_task_init(&t_a, "a", dummy_entry, NULL, 5u, st_a, sizeof(st_a), 10u) == MR_OK);
    CHECK(mr_kernel_start() == MR_OK);
    CHECK(mr_sched_lock() == MR_OK);
    mr_task_exit();
    CHECK(g_panic_calls == 1u);
    CHECK(g_last_panic_reason == MR_PANIC_INTERNAL);
    CHECK(t_a.state == (uint8_t)MR_TASK_STATE_RUNNING);
    CHECK(mr_sched_unlock() == MR_OK);
}

/* 2. Mutex owner self-exit triggers MR_PANIC_EXIT_WITH_MUTEX */
static void test_exit_holding_mutex_panics(void)
{
    mr_task_t t_a;
    mr_mutex_t fake_mx;
    MR_STACK_DEFINE(st_a, 128u);

    printf(" [Exit.2] test_exit_holding_mutex_panics\n");
    reset_env();
    memset(&fake_mx, 0, sizeof(fake_mx));
    mr_list_init(&fake_mx.held_node);

    CHECK(mr_kernel_init() == MR_OK);
    CHECK(mr_task_init(&t_a, "holder", dummy_entry, NULL, 5u, st_a, sizeof(st_a), 10u) == MR_OK);
    CHECK(mr_kernel_start() == MR_OK);

    mr_list_insert_tail(&t_a.held_mutex_list, &fake_mx.held_node);
    mr_task_exit();

    CHECK(g_panic_calls == 1u);
    CHECK(g_last_panic_reason == MR_PANIC_EXIT_WITH_MUTEX);
    CHECK(g_last_panic_task == &t_a);
    CHECK(t_a.magic == MR_TASK_MAGIC_ALIVE);
    CHECK(t_a.state == (uint8_t)MR_TASK_STATE_RUNNING);
    CHECK((g_mr_readyq.bitmap & ((uint32_t)1u << 5u)) != 0u);
}

/* 3. Deferred DYING window, premature re-init block, post-PendSV cleanup & reuse */
static void test_exit_dying_window_and_reuse(void)
{
    mr_task_t t_high, t_low;
    MR_STACK_DEFINE(st_high, 128u);
    MR_STACK_DEFINE(st_low, 128u);

    printf(" [Exit.3] test_exit_dying_window_and_reuse\n");
    reset_env();
    CHECK(mr_kernel_init() == MR_OK);
    CHECK(mr_task_init(&t_high, "high", dummy_entry, NULL, 4u,  st_high, sizeof(st_high), 10u) == MR_OK);
    CHECK(mr_task_init(&t_low,  "low",  dummy_entry, NULL, 12u, st_low,  sizeof(st_low),  10u) == MR_OK);
    CHECK(mr_kernel_start() == MR_OK);
    CHECK(g_mr_curr_tcb == &t_high);

    /* Hold PendSV so we can inspect the exact window before PSP leaves t_high */
    mr_host_set_defer_pendsv(true);
    mr_task_exit();

    CHECK(g_panic_calls == 0u);
    CHECK(mr_host_is_pendsv_pending());
    CHECK(t_high.state == (uint8_t)MR_TASK_STATE_DYING);
    CHECK(t_high.magic == MR_TASK_MAGIC_ALIVE);
    CHECK((g_mr_readyq.bitmap & ((uint32_t)1u << 4u)) == 0u);
    CHECK(!mr_list_is_linked(&t_high.sched_node));
    CHECK(!mr_list_is_linked(&t_high.all_node));
    CHECK(g_mr_curr_tcb == &t_high);
    CHECK(g_mr_next_tcb == &t_low);

    /* Premature re-init during DYING MUST be rejected */
    CHECK(mr_task_init(&t_high, "reused", dummy_entry, NULL, 4u, st_high, sizeof(st_high), 10u) == MR_ERR_BUSY);
    /* Double exit while DYING panics */
    mr_task_exit();
    CHECK(g_panic_calls == 1u);
    CHECK(g_last_panic_reason == MR_PANIC_INTERNAL);
    reset_panic_spy();

    /* Flush PendSV -> PSP moves to t_low, t_high magic cleared & memory returned */
    mr_host_flush_pendsv();
    CHECK(!mr_host_is_pendsv_pending());
    CHECK(g_mr_curr_tcb == &t_low);
    CHECK(t_low.state == (uint8_t)MR_TASK_STATE_RUNNING);
    CHECK(t_high.state == (uint8_t)MR_TASK_STATE_TERMINATED);
    CHECK(t_high.magic == 0u);
    CHECK(g_panic_calls == 0u);

    /* Instant in-place reuse now succeeds and preempts t_low */
    mr_host_set_defer_pendsv(false);
    CHECK(mr_task_init(&t_high, "reborn", dummy_entry, NULL, 4u, st_high, sizeof(st_high), 10u) == MR_OK);
    CHECK(g_mr_curr_tcb == &t_high);
    CHECK(strcmp(t_high.name, "reborn") == 0);
}

/* 4. Sole user task self-exit via trampoline falls back to Idle */
static void test_trampoline_fallback_to_idle(void)
{
    mr_task_t t_only;
    MR_STACK_DEFINE(st_only, 128u);
    const mr_task_t *idle;

    printf(" [Exit.4] test_trampoline_fallback_to_idle\n");
    reset_env();
    CHECK(mr_kernel_init() == MR_OK);
    idle = mr_sched_get_idle_tcb();

    CHECK(mr_task_init(&t_only, "only", dummy_entry, NULL, 8u, st_only, sizeof(st_only), 10u) == MR_OK);
    CHECK(mr_kernel_start() == MR_OK);
    CHECK(g_mr_curr_tcb == &t_only);

    /* Immediate mode: simulating task entry returning into LR trampoline */
    mr_task_exit_trampoline();

    CHECK(g_panic_calls == 0u);
    CHECK(g_mr_curr_tcb == idle);
    CHECK(idle->state == (uint8_t)MR_TASK_STATE_RUNNING);
    CHECK(t_only.state == (uint8_t)MR_TASK_STATE_TERMINATED);
    CHECK(t_only.magic == 0u);
    CHECK(g_mr_readyq.bitmap == ((uint32_t)1u << MR_PRIO_IDLE));
}

int main(void)
{
    printf("=== minirtos Step 2-C (mr_task_exit) Unit Tests ===\n");
    test_exit_guards();
    test_exit_holding_mutex_panics();
    test_exit_dying_window_and_reuse();
    test_trampoline_fallback_to_idle();

    printf("=== Summary: %d passed, %d failed ===\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}

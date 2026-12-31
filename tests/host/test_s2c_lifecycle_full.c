#include <stdio.h>
#include <string.h>

#include "minirtos.h"
#include "mr_internal.h"
#include "mr_port_host.h"

/*
 * minirtos Step 2-C (Part 2 — Level-2 Invariant Audit) Host Unit Test Suite:
 *   1. mr_task_yield() guards, 3-peer round-robin rotation & single-peer no-op
 *   2. mr_task_self() & dirty-RAM safe mr_task_get_state() (including DYING)
 *   3. mr_task_check_stack_canary() guards & corruption detection
 *   4. mr_debug_verify_invariants() (I1..I5) passes cleanly across full lifecycle
 *      and catches deliberate corruption of I1 (bitmap), I3 (dual RUNNING),
 *      I4 (node orthogonality), and I5 (canary corruption)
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

static void dummy_entry(void *arg)
{
    (void)arg;
}

static void reset_env(void)
{
    mr_host_reset();
    g_mr_curr_tcb     = NULL;
    g_mr_next_tcb     = NULL;
    g_mr_kernel_state = MR_KERNEL_STATE_UNINIT;
    g_mr_panic_hook   = NULL;
    g_mr_idle_hook    = NULL;
}

/* 1. mr_task_yield() guards, 3-peer rotation & sole-task no-op */
static void test_task_yield(void)
{
    mr_task_t t1, t2, t3;
    MR_STACK_DEFINE(st1, 128u);
    MR_STACK_DEFINE(st2, 128u);
    MR_STACK_DEFINE(st3, 128u);

    printf(" [Step 2-C2.1] test_task_yield\n");
    reset_env();

    /* Rejected before kernel RUNNING */
    CHECK(mr_task_yield() == MR_ERR_STATE);
    CHECK(mr_kernel_init() == MR_OK);
    CHECK(mr_task_yield() == MR_ERR_STATE);

    CHECK(mr_task_init(&t1, "t1", dummy_entry, NULL, 10u, st1, sizeof(st1), 8u) == MR_OK);
    CHECK(mr_kernel_start() == MR_OK);
    CHECK(mr_debug_verify_invariants() == MR_OK);

    /* Rejected in ISR & under scheduler lock */
    mr_host_set_in_isr(true);
    CHECK(mr_task_yield() == MR_ERR_ISR_CTX);
    mr_host_set_in_isr(false);

    CHECK(mr_sched_lock() == MR_OK);
    CHECK(mr_task_yield() == MR_ERR_STATE);
    CHECK(mr_sched_unlock() == MR_OK);

    /* Sole task at prio 10: resets slice_rem, triggers 0 context switches */
    t1.slice_rem = 2u;
    CHECK(mr_task_yield() == MR_OK);
    CHECK(t1.slice_rem == 8u);
    CHECK(mr_task_self() == &t1);
    CHECK(mr_host_get_switch_count() == 0u);
    CHECK(mr_debug_verify_invariants() == MR_OK);

    /* 3 peers sharing prio 10: rotate t1 -> t2 -> t3 -> t1 */
    CHECK(mr_task_init(&t2, "t2", dummy_entry, NULL, 10u, st2, sizeof(st2), 8u) == MR_OK);
    CHECK(mr_task_init(&t3, "t3", dummy_entry, NULL, 10u, st3, sizeof(st3), 8u) == MR_OK);
    CHECK(mr_task_self() == &t1);

    t1.slice_rem = 3u;
    CHECK(mr_task_yield() == MR_OK);
    CHECK(t1.slice_rem == 8u);
    CHECK(mr_task_self() == &t2);
    CHECK(mr_debug_verify_invariants() == MR_OK);

    CHECK(mr_task_yield() == MR_OK);
    CHECK(mr_task_self() == &t3);
    CHECK(mr_debug_verify_invariants() == MR_OK);

    CHECK(mr_task_yield() == MR_OK);
    CHECK(mr_task_self() == &t1);
    CHECK(mr_host_get_switch_count() == 3u);
    CHECK(mr_debug_verify_invariants() == MR_OK);
}

/* 2. mr_task_self() & dirty-RAM safe mr_task_get_state() */
static void test_self_and_get_state(void)
{
    mr_task_t t_dirty, t_collide, t_a, t_b;
    MR_STACK_DEFINE(st_a, 128u);
    MR_STACK_DEFINE(st_b, 128u);

    printf(" [Step 2-C2.2] test_self_and_get_state\n");
    reset_env();

    CHECK(mr_task_self() == NULL);
    CHECK(mr_task_get_state(NULL) == MR_TASK_STATE_TERMINATED);

    /* Garbage RAM before & after kernel init MUST safely report TERMINATED */
    memset(&t_dirty, 0xA5, sizeof(t_dirty));
    memset(&t_collide, 0x5A, sizeof(t_collide));
    t_collide.magic = MR_TASK_MAGIC_ALIVE;
    t_collide.state = (uint8_t)MR_TASK_STATE_RUNNING;

    CHECK(mr_task_get_state(&t_dirty) == MR_TASK_STATE_TERMINATED);
    CHECK(mr_task_get_state(&t_collide) == MR_TASK_STATE_TERMINATED);

    CHECK(mr_kernel_init() == MR_OK);
    CHECK(mr_task_get_state(&t_dirty) == MR_TASK_STATE_TERMINATED);
    CHECK(mr_task_get_state(&t_collide) == MR_TASK_STATE_TERMINATED);

    CHECK(mr_task_init(&t_a, "a", dummy_entry, NULL, 5u,  st_a, sizeof(st_a), 10u) == MR_OK);
    CHECK(mr_task_init(&t_b, "b", dummy_entry, NULL, 12u, st_b, sizeof(st_b), 10u) == MR_OK);
    CHECK(mr_task_get_state(&t_a) == MR_TASK_STATE_READY);
    CHECK(mr_task_get_state(&t_b) == MR_TASK_STATE_READY);
    CHECK(mr_task_self() == NULL);

    CHECK(mr_kernel_start() == MR_OK);
    CHECK(mr_task_self() == &t_a);
    CHECK(mr_task_get_state(&t_a) == MR_TASK_STATE_RUNNING);
    CHECK(mr_task_get_state(&t_b) == MR_TASK_STATE_READY);

    /* Observe DYING transition window accurately via mr_task_get_state() */
    mr_host_set_defer_pendsv(true);
    mr_task_exit();
    CHECK(mr_task_get_state(&t_a) == MR_TASK_STATE_DYING);
    CHECK(mr_debug_verify_invariants() == MR_OK);

    mr_host_flush_pendsv();
    CHECK(mr_task_get_state(&t_a) == MR_TASK_STATE_TERMINATED);
    CHECK(mr_task_get_state(&t_b) == MR_TASK_STATE_RUNNING);
    CHECK(mr_debug_verify_invariants() == MR_OK);
}

/* 3. mr_task_check_stack_canary() guards & corruption detection */
static void test_check_stack_canary(void)
{
    mr_task_t t_a, t_dead;
    MR_STACK_DEFINE(st_a, 128u);

    printf(" [Step 2-C2.3] test_check_stack_canary\n");
    reset_env();
    memset(&t_dead, 0xCC, sizeof(t_dead));

    CHECK(mr_task_check_stack_canary(NULL) == MR_ERR_INVAL);
    CHECK(mr_task_check_stack_canary(&t_dead) == MR_ERR_INVAL);

    CHECK(mr_kernel_init() == MR_OK);
    CHECK(mr_task_check_stack_canary(&t_dead) == MR_ERR_INVAL);

    CHECK(mr_task_init(&t_a, "a", dummy_entry, NULL, 6u, st_a, sizeof(st_a), 10u) == MR_OK);
    CHECK(mr_task_check_stack_canary(&t_a) == MR_OK);
    CHECK(mr_debug_verify_invariants() == MR_OK);

    /* Simulate bottom-of-stack overflow corrupting canary */
    t_a.stack_base[0] ^= 0x01ULL;
    CHECK(mr_task_check_stack_canary(&t_a) == MR_ERR_STATE);
    CHECK(mr_debug_verify_invariants() == MR_ERR_STATE); /* I5 catches it! */

    /* Restore canary -> invariants clean again */
    t_a.stack_base[0] = MR_STACK_CANARY_MAGIC;
    CHECK(mr_task_check_stack_canary(&t_a) == MR_OK);
    CHECK(mr_debug_verify_invariants() == MR_OK);
}

/* 4. Audit engine catches deliberate corruption of I1, I3, I4 */
static void test_invariant_audit_fault_injection(void)
{
    mr_task_t t_a, t_b;
    MR_STACK_DEFINE(st_a, 128u);
    MR_STACK_DEFINE(st_b, 128u);

    printf(" [Step 2-C2.4] test_invariant_audit_fault_injection\n");
    reset_env();
    CHECK(mr_debug_verify_invariants() == MR_ERR_STATE); /* UNINIT */

    CHECK(mr_kernel_init() == MR_OK);
    CHECK(mr_debug_verify_invariants() == MR_OK);

    CHECK(mr_task_init(&t_a, "a", dummy_entry, NULL, 5u,  st_a, sizeof(st_a), 10u) == MR_OK);
    CHECK(mr_task_init(&t_b, "b", dummy_entry, NULL, 12u, st_b, sizeof(st_b), 10u) == MR_OK);
    CHECK(mr_kernel_start() == MR_OK);
    CHECK(mr_debug_verify_invariants() == MR_OK);

    /* Fault I1: Desync ready bitmap bit 12 */
    g_mr_readyq.bitmap &= ~((uint32_t)1u << 12u);
    CHECK(mr_debug_verify_invariants() == MR_ERR_STATE);
    g_mr_readyq.bitmap |= ((uint32_t)1u << 12u);
    CHECK(mr_debug_verify_invariants() == MR_OK);

    /* Fault I3: Illegal second RUNNING task */
    t_b.state = (uint8_t)MR_TASK_STATE_RUNNING;
    CHECK(mr_debug_verify_invariants() == MR_ERR_STATE);
    t_b.state = (uint8_t)MR_TASK_STATE_READY;
    CHECK(mr_debug_verify_invariants() == MR_OK);

    /* Fault I4: READY task with dangling wait_obj */
    t_b.wait_obj = (void *)0xDEADu;
    CHECK(mr_debug_verify_invariants() == MR_ERR_STATE);
    t_b.wait_obj = NULL;
    CHECK(mr_debug_verify_invariants() == MR_OK);

    /* Clean delete preserves all invariants */
    CHECK(mr_task_delete(&t_b) == MR_OK);
    CHECK(mr_debug_verify_invariants() == MR_OK);
}

int main(void)
{
    printf("=== minirtos Step 2-C (Full Lifecycle & Level-2 Audit) Tests ===\n");
    test_task_yield();
    test_self_and_get_state();
    test_check_stack_canary();
    test_invariant_audit_fault_injection();

    printf("=== Summary: %d passed, %d failed ===\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}

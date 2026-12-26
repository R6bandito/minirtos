#include <stdio.h>
#include <string.h>

#include "minirtos.h"
#include "mr_internal.h"
#include "mr_port_host.h"

/*
 * minirtos Step 2-C (part 1) Host Unit Test Suite:
 *   1. mr_task_init() parameter, state, ISR, alignment & size guards
 *   2. Dirty-RAM safe live-task overwrite protection (0xA5 & colliding magic)
 *   3. Pre-start task init vs runtime dynamic preemption & sched_lock batching
 *   4. mr_task_delete() guards (ISR, NULL, Idle, uninit, self, mutex-owner)
 *   5. Synchronous other-delete immediate reuse + bitmap cleanup + blocked unlink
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
    g_mr_kernel_state = MR_KERNEL_STATE_UNINIT;
    g_mr_panic_hook   = NULL;
    g_mr_idle_hook    = NULL;
}

/* 1. mr_task_init() validation gates */
static void test_task_init_guards(void)
{
    mr_task_t t;
    MR_STACK_DEFINE(st, 256u);
    uint8_t raw_misaligned[264u];
    mr_stack_elem_t *bad_ptr;

    printf(" [Step 2-C.1] test_task_init_guards\n");
    reset_env();

    /* Rejected before mr_kernel_init() */
    CHECK(mr_task_init(&t, "t", dummy_entry, NULL, 5u, st, sizeof(st), 10u) == MR_ERR_STATE);

    CHECK(mr_kernel_init() == MR_OK);

    /* Rejected in ISR */
    mr_host_set_in_isr(true);
    CHECK(mr_task_init(&t, "t", dummy_entry, NULL, 5u, st, sizeof(st), 10u) == MR_ERR_ISR_CTX);
    mr_host_set_in_isr(false);

    /* NULL & priority range checks (prio 31 reserved for Idle) */
    CHECK(mr_task_init(NULL, "t", dummy_entry, NULL, 5u, st, sizeof(st), 10u) == MR_ERR_INVAL);
    CHECK(mr_task_init(&t, "t", NULL, NULL, 5u, st, sizeof(st), 10u) == MR_ERR_INVAL);
    CHECK(mr_task_init(&t, "t", dummy_entry, NULL, 5u, NULL, sizeof(st), 10u) == MR_ERR_INVAL);
    CHECK(mr_task_init(&t, "t", dummy_entry, NULL, MR_PRIO_IDLE, st, sizeof(st), 10u) == MR_ERR_INVAL);
    CHECK(mr_task_init(&t, "t", dummy_entry, NULL, 255u, st, sizeof(st), 10u) == MR_ERR_INVAL);

    /* Non-8B aligned stack base address & non-8B multiple stack_bytes */
    bad_ptr = (mr_stack_elem_t *)(void *)(&raw_misaligned[0] +
              ((((uintptr_t)&raw_misaligned[0]) & 7u) == 0u ? 4u : 0u));
    CHECK(mr_task_init(&t, "t", dummy_entry, NULL, 5u, bad_ptr, 256u, 10u) == MR_ERR_ALIGN);
    CHECK(mr_task_init(&t, "t", dummy_entry, NULL, 5u, st, 252u, 10u) == MR_ERR_ALIGN);

    /* Below MR_PORT_MIN_STACK_BYTES (128B in soft-float mode) */
    CHECK(mr_task_init(&t, "t", dummy_entry, NULL, 5u, st, 120u, 10u) == MR_ERR_SIZE);
    CHECK(mr_task_init(&t, "t", dummy_entry, NULL, 5u, st, 0u, 10u) == MR_ERR_SIZE);

    /* Valid init with NULL name and 0 time_slice applies defaults */
    CHECK(mr_task_init(&t, NULL, dummy_entry, (void *)0x1234u, 5u, st, 128u, 0u) == MR_OK);
    CHECK(strcmp(t.name, "noname") == 0);
    CHECK(t.time_slice == MR_CFG_DEFAULT_TIME_SLICE);
    CHECK(t.slice_rem == MR_CFG_DEFAULT_TIME_SLICE);
    CHECK(t.arg == (void *)0x1234u);
    CHECK(t.stack_base[0] == MR_STACK_CANARY_MAGIC);
    CHECK(t.exc_return == 0xFFFFFFFDu);
    CHECK(t.magic == MR_TASK_MAGIC_ALIVE);
}

/* 2. Dirty-RAM compatibility & live/DYING overwrite rejection */
static void test_dirty_ram_and_live_overwrite(void)
{
    mr_task_t t_dirty, t_colliding, t_live;
    MR_STACK_DEFINE(st_a, 128u);
    MR_STACK_DEFINE(st_b, 128u);
    MR_STACK_DEFINE(st_c, 128u);

    printf(" [Step 2-C.2] test_dirty_ram_and_live_overwrite\n");
    reset_env();
    CHECK(mr_kernel_init() == MR_OK);

    /* Uninitialized heap/SDRAM filled with 0xA5 garbage MUST succeed */
    memset(&t_dirty, 0xA5, sizeof(t_dirty));
    CHECK(mr_task_init(&t_dirty, "dirty", dummy_entry, NULL, 12u, st_a, sizeof(st_a), 5u) == MR_OK);
    CHECK(t_dirty.magic == MR_TASK_MAGIC_ALIVE);

    /* 1-in-2^32 colliding magic in unlinked garbage RAM MUST still succeed */
    memset(&t_colliding, 0x5A, sizeof(t_colliding));
    t_colliding.magic = MR_TASK_MAGIC_ALIVE;
    CHECK(mr_task_init(&t_colliding, "collide", dummy_entry, NULL, 12u, st_b, sizeof(st_b), 5u) == MR_OK);
    CHECK(t_colliding.magic == MR_TASK_MAGIC_ALIVE);

    /* Double-init of a genuinely live task MUST fail with MR_ERR_BUSY */
    CHECK(mr_task_init(&t_live, "live", dummy_entry, NULL, 8u, st_c, sizeof(st_c), 5u) == MR_OK);
    CHECK(mr_task_init(&t_live, "dup", dummy_entry, NULL, 4u, st_c, sizeof(st_c), 5u) == MR_ERR_BUSY);
    CHECK(t_live.base_prio == 8u);
    CHECK(strcmp(t_live.name, "live") == 0);

    /* Simulate DYING curr_tcb removed from g_mr_all_tasks -> re-init still blocked */
    CHECK(mr_kernel_start() == MR_OK);
    CHECK(g_mr_curr_tcb == &t_live);
    mr_list_remove(&t_live.all_node);
    mr_readyq_remove(&g_mr_readyq, &t_live);
    t_live.state = (uint8_t)MR_TASK_STATE_DYING;
    CHECK(mr_task_init(&t_live, "reinit_dying", dummy_entry, NULL, 4u, st_c, sizeof(st_c), 5u) == MR_ERR_BUSY);
}

/* 3. Pre-start vs runtime preemption & sched_lock batching */
static void test_init_preemption_timing(void)
{
    mr_task_t t_low, t_mid, t_high, t_peer;
    MR_STACK_DEFINE(st_low, 128u);
    MR_STACK_DEFINE(st_mid, 128u);
    MR_STACK_DEFINE(st_high, 128u);
    MR_STACK_DEFINE(st_peer, 128u);

    printf(" [Step 2-C.3] test_init_preemption_timing\n");
    reset_env();
    CHECK(mr_kernel_init() == MR_OK);

    /* Before mr_kernel_start(): no context switch triggered */
    CHECK(mr_task_init(&t_low, "low", dummy_entry, NULL, 20u, st_low, sizeof(st_low), 10u) == MR_OK);
    CHECK(mr_host_get_yield_count() == 0u);
    CHECK(mr_kernel_start() == MR_OK);
    CHECK(g_mr_curr_tcb == &t_low);

    /* Same-priority init appends at tail and MUST NOT preempt running task */
    CHECK(mr_task_init(&t_peer, "peer", dummy_entry, NULL, 20u, st_peer, sizeof(st_peer), 10u) == MR_OK);
    CHECK(g_mr_curr_tcb == &t_low);
    CHECK(mr_host_get_switch_count() == 0u);

    /* Runtime init of higher-priority task preempts immediately */
    CHECK(mr_task_init(&t_mid, "mid", dummy_entry, NULL, 10u, st_mid, sizeof(st_mid), 10u) == MR_OK);
    CHECK(g_mr_curr_tcb == &t_mid);
    CHECK(t_mid.state == (uint8_t)MR_TASK_STATE_RUNNING);
    CHECK(t_low.state == (uint8_t)MR_TASK_STATE_READY);
    CHECK(mr_host_get_switch_count() == 1u);

    /* Batched init inside sched_lock defers preemption until outermost unlock */
    CHECK(mr_sched_lock() == MR_OK);
    CHECK(mr_task_init(&t_high, "high", dummy_entry, NULL, 2u, st_high, sizeof(st_high), 5u) == MR_OK);
    CHECK(g_mr_curr_tcb == &t_mid);
    CHECK(g_mr_need_resched == true);
    CHECK(mr_host_get_switch_count() == 1u);

    CHECK(mr_sched_unlock() == MR_OK);
    CHECK(g_mr_curr_tcb == &t_high);
    CHECK(mr_host_get_switch_count() == 2u);
}

/* 4. mr_task_delete() safety guards */
static void test_task_delete_guards(void)
{
    mr_task_t t_self, t_other, t_dead;
    mr_mutex_t fake_mutex;
    MR_STACK_DEFINE(st_self, 128u);
    MR_STACK_DEFINE(st_other, 128u);
    const mr_task_t *idle;

    printf(" [Step 2-C.4] test_task_delete_guards\n");
    reset_env();
    memset(&t_dead, 0, sizeof(t_dead));
    memset(&fake_mutex, 0, sizeof(fake_mutex));
    mr_list_init(&fake_mutex.held_node);

    /* Rejected before mr_kernel_init() */
    CHECK(mr_task_delete(&t_dead) == MR_ERR_STATE);

    CHECK(mr_kernel_init() == MR_OK);
    idle = mr_sched_get_idle_tcb();

    /* Basic rejects */
    CHECK(mr_task_delete(NULL) == MR_ERR_INVAL);
    CHECK(mr_task_delete((mr_task_t *)idle) == MR_ERR_INVAL);
    CHECK(mr_task_delete(&t_dead) == MR_ERR_STATE);

    /* Create two tasks and launch highest */
    CHECK(mr_task_init(&t_self,  "self",  dummy_entry, NULL, 5u,  st_self,  sizeof(st_self),  10u) == MR_OK);
    CHECK(mr_task_init(&t_other, "other", dummy_entry, NULL, 15u, st_other, sizeof(st_other), 10u) == MR_OK);
    CHECK(mr_kernel_start() == MR_OK);

    /* Rejected in ISR */
    mr_host_set_in_isr(true);
    CHECK(mr_task_delete(&t_other) == MR_ERR_ISR_CTX);
    mr_host_set_in_isr(false);

    /* Reject deleting currently running self */
    CHECK(mr_task_delete(&t_self) == MR_ERR_BUSY);
    CHECK(t_self.magic == MR_TASK_MAGIC_ALIVE);

    /* Reject deleting a task that currently owns a mutex */
    mr_list_insert_tail(&t_other.held_mutex_list, &fake_mutex.held_node);
    CHECK(mr_task_delete(&t_other) == MR_ERR_BUSY);
    CHECK(t_other.magic == MR_TASK_MAGIC_ALIVE);
    mr_list_remove(&fake_mutex.held_node);

    /* After releasing mutex, deleting t_other succeeds immediately */
    CHECK(mr_task_delete(&t_other) == MR_OK);
    CHECK(t_other.magic == 0u);
    CHECK(t_other.state == (uint8_t)MR_TASK_STATE_TERMINATED);

    /* Double-delete rejected cleanly */
    CHECK(mr_task_delete(&t_other) == MR_ERR_STATE);
}

/* 5. Synchronous delete: immediate reuse, bitmap clearing & blocked dual-list unlink */
static void test_task_delete_reuse_and_blocked(void)
{
    mr_task_t t_runner, t_worker;
    mr_waitq_t wq;
    MR_STACK_DEFINE(st_runner, 128u);
    MR_STACK_DEFINE(st_worker, 128u);

    printf(" [Step 2-C.5] test_task_delete_reuse_and_blocked\n");
    reset_env();
    mr_waitq_init(&wq);
    CHECK(mr_kernel_init() == MR_OK);

    CHECK(mr_task_init(&t_runner, "runner", dummy_entry, NULL, 10u, st_runner, sizeof(st_runner), 10u) == MR_OK);
    CHECK(mr_task_init(&t_worker, "worker", dummy_entry, NULL, 15u, st_worker, sizeof(st_worker), 10u) == MR_OK);
    CHECK(mr_kernel_start() == MR_OK);
    CHECK((g_mr_readyq.bitmap & ((uint32_t)1u << 15u)) != 0u);

    /* Delete READY task -> clears bit 15 and allows instant in-place reuse */
    CHECK(mr_task_delete(&t_worker) == MR_OK);
    CHECK((g_mr_readyq.bitmap & ((uint32_t)1u << 15u)) == 0u);
    CHECK(!mr_list_is_linked(&t_worker.sched_node));
    CHECK(!mr_list_is_linked(&t_worker.timer_node));
    CHECK(!mr_list_is_linked(&t_worker.all_node));

    CHECK(mr_task_init(&t_worker, "reused", dummy_entry, NULL, 16u, st_worker, sizeof(st_worker), 10u) == MR_OK);
    CHECK(strcmp(t_worker.name, "reused") == 0);
    CHECK((g_mr_readyq.bitmap & ((uint32_t)1u << 16u)) != 0u);

    /* Simulate BLOCKED task linked simultaneously in waitq and tick_list */
    mr_readyq_remove(&g_mr_readyq, &t_worker);
    t_worker.state     = (uint8_t)MR_TASK_STATE_BLOCKED;
    t_worker.wake_tick = 100u;
    t_worker.wait_obj  = &wq;
    mr_waitq_insert(&wq, &t_worker);
    mr_tick_list_insert(&g_mr_tick_list, &t_worker);

    CHECK(mr_task_delete(&t_worker) == MR_OK);
    CHECK(mr_waitq_empty(&wq));
    CHECK(mr_list_empty(&g_mr_tick_list));
    CHECK(t_worker.wait_obj == NULL);
    CHECK(t_worker.magic == 0u);
    CHECK(t_worker.state == (uint8_t)MR_TASK_STATE_TERMINATED);
}

int main(void)
{
    printf("=== minirtos Step 2-C (init/delete) Unit Tests ===\n");
    test_task_init_guards();
    test_dirty_ram_and_live_overwrite();
    test_init_preemption_timing();
    test_task_delete_guards();
    test_task_delete_reuse_and_blocked();

    printf("=== Summary: %d passed, %d failed ===\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}

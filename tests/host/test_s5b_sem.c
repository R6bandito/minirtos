#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "minirtos.h"
#include "mr_internal.h"
#include "mr_port_host.h"

/*
 * Step 5-B host unit tests for counting & binary semaphore (`src/mr_sem.c`):
 *   - Init/deinit validation, magic double-init guard, conservative busy deinit
 *   - Binary & counting ceiling behavior (`MR_ERR_FULL` / `MR_ERR_EMPTY`)
 *   - Blocking take + priority/FIFO wakeup order + direct token handoff
 *   - Finite timeout expiry via `mr_tick_isr()`
 *   - `mr_sem_give_from_isr()` wakeup + deferred PendSV on ISR exit
 *   - ISR context & `sched_lock` rejection contracts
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
    mr_sem_t sem;
    uint32_t cnt = 99u;

    reset_env();
    memset(&sem, 0xA5, sizeof(sem));

    /* Uninitialized object rejected across all operations. */
    CHECK(mr_sem_deinit(&sem) == MR_ERR_STATE);
    CHECK(mr_sem_take(&sem, MR_NO_WAIT) == MR_ERR_STATE);
    CHECK(mr_sem_give(&sem) == MR_ERR_STATE);
    CHECK(mr_sem_give_from_isr(&sem) == MR_ERR_STATE);
    CHECK(mr_sem_get_count(&sem, &cnt) == MR_ERR_STATE);

    /* NULL & invalid count bounds. */
    CHECK(mr_sem_init(NULL, 0u, 1u) == MR_ERR_INVAL);
    CHECK(mr_sem_init(&sem, 0u, 0u) == MR_ERR_INVAL);
    CHECK(mr_sem_init(&sem, 2u, 1u) == MR_ERR_INVAL);
    CHECK(mr_sem_deinit(NULL) == MR_ERR_INVAL);
    CHECK(mr_sem_take(NULL, 0u) == MR_ERR_INVAL);
    CHECK(mr_sem_give(NULL) == MR_ERR_INVAL);
    CHECK(mr_sem_give_from_isr(NULL) == MR_ERR_INVAL);
    CHECK(mr_sem_get_count(NULL, &cnt) == MR_ERR_INVAL);
    CHECK(mr_sem_get_count(&sem, NULL) == MR_ERR_INVAL);

    /* ISR context rejection on thread-only APIs. */
    mr_host_set_in_isr(true);
    CHECK(mr_sem_init(&sem, 0u, 1u) == MR_ERR_ISR_CTX);
    CHECK(mr_sem_deinit(&sem) == MR_ERR_ISR_CTX);
    CHECK(mr_sem_take(&sem, MR_NO_WAIT) == MR_ERR_ISR_CTX);
    CHECK(mr_sem_give(&sem) == MR_ERR_ISR_CTX);
    mr_host_set_in_isr(false);

    /* Valid init + double-init guard + deinit + re-init reuse. */
    CHECK(mr_sem_init(&sem, 1u, 3u) == MR_OK);
    CHECK(mr_sem_init(&sem, 0u, 1u) == MR_ERR_BUSY);
    CHECK(mr_sem_get_count(&sem, &cnt) == MR_OK);
    CHECK(cnt == 1u);

    CHECK(mr_sem_deinit(&sem) == MR_OK);
    CHECK(mr_sem_deinit(&sem) == MR_ERR_STATE);
    CHECK(mr_sem_init(&sem, 0u, 1u) == MR_OK);
    CHECK(mr_sem_get_count(&sem, &cnt) == MR_OK);
    CHECK(cnt == 0u);
    CHECK(mr_sem_deinit(&sem) == MR_OK);
}

static void test_binary_and_counting_bounds(void) {
    mr_sem_t sem;
    uint32_t cnt = 0u;

    reset_env();
    CHECK(mr_sem_init(&sem, 0u, 1u) == MR_OK);
    CHECK(mr_sem_take(&sem, MR_NO_WAIT) == MR_ERR_EMPTY);
    CHECK(mr_sem_give(&sem) == MR_OK);
    CHECK(mr_sem_give(&sem) == MR_ERR_FULL); /* binary ceiling = 1 */
    CHECK(mr_sem_get_count(&sem, &cnt) == MR_OK);
    CHECK(cnt == 1u);
    CHECK(mr_sem_take(&sem, MR_NO_WAIT) == MR_OK);
    CHECK(mr_sem_take(&sem, MR_NO_WAIT) == MR_ERR_EMPTY);
    CHECK(mr_sem_deinit(&sem) == MR_OK);

    /* Counting semaphore 0..3. */
    CHECK(mr_sem_init(&sem, 2u, 3u) == MR_OK);
    CHECK(mr_sem_give(&sem) == MR_OK);
    CHECK(mr_sem_give(&sem) == MR_ERR_FULL);
    CHECK(mr_sem_get_count(&sem, &cnt) == MR_OK);
    CHECK(cnt == 3u);
    CHECK(mr_sem_take(&sem, MR_NO_WAIT) == MR_OK);
    CHECK(mr_sem_take(&sem, MR_NO_WAIT) == MR_OK);
    CHECK(mr_sem_take(&sem, MR_NO_WAIT) == MR_OK);
    CHECK(mr_sem_take(&sem, MR_NO_WAIT) == MR_ERR_EMPTY);
    CHECK(mr_sem_deinit(&sem) == MR_OK);
}

static void test_blocking_prio_wakeup_and_direct_handoff(void) {
    mr_sem_t sem;
    uint32_t cnt = 99u;

    reset_env();
    CHECK(mr_kernel_init() == MR_OK);
    CHECK(mr_sem_init(&sem, 0u, 2u) == MR_OK);
    CHECK(mr_task_init(&t_hi,  "hi",  dummy_task, NULL, 4u,  s_hi,  sizeof(s_hi),  8u) == MR_OK);
    CHECK(mr_task_init(&t_mid, "mid", dummy_task, NULL, 10u, s_mid, sizeof(s_mid), 8u) == MR_OK);
    CHECK(mr_task_init(&t_lo,  "lo",  dummy_task, NULL, 20u, s_lo,  sizeof(s_lo),  8u) == MR_OK);
    CHECK(mr_kernel_start() == MR_OK);

    /* All 3 tasks block on empty semaphore: t_hi(4) -> t_mid(10) -> t_lo(20). */
    CHECK(mr_sem_take(&sem, MR_WAIT_FOREVER) == MR_OK); /* t_hi blocks */
    CHECK(mr_task_self() == &t_mid);
    CHECK(mr_sem_take(&sem, MR_WAIT_FOREVER) == MR_OK); /* t_mid blocks */
    CHECK(mr_task_self() == &t_lo);

    /* sched_lock blocks blocking take synchronously with MR_ERR_STATE. */
    CHECK(mr_sched_lock() == MR_OK);
    CHECK(mr_sem_take(&sem, 10u) == MR_ERR_STATE);
    CHECK(mr_sem_take(&sem, MR_NO_WAIT) == MR_ERR_EMPTY); /* non-blocking allowed */
    CHECK(mr_sched_unlock() == MR_OK);

    /* Conservative deinit refuses while waiters exist. */
    CHECK(mr_sem_deinit(&sem) == MR_ERR_BUSY);

    /* t_lo gives: MUST wake highest-priority waiter t_hi directly with count==0! */
    CHECK(mr_sem_give(&sem) == MR_OK);
    CHECK(mr_task_self() == &t_hi);
    CHECK(mr_sem_get_count(&sem, &cnt) == MR_OK);
    CHECK(cnt == 0u); /* direct handoff, never bumped to 1 */
    CHECK(t_hi.wait_err == MR_OK);
    CHECK(mr_task_get_state(&t_mid) == MR_TASK_STATE_BLOCKED);
    CHECK(mr_debug_verify_invariants() == MR_OK);

    /* Give again via ISR: wakes t_mid (still prio 10 < t_lo 20), t_hi stays running. */
    mr_host_set_in_isr(true);
    CHECK(mr_sem_give_from_isr(&sem) == MR_OK);
    mr_host_set_in_isr(false);
    CHECK(mr_task_self() == &t_hi);
    CHECK(mr_task_get_state(&t_mid) == MR_TASK_STATE_READY);
    CHECK(t_mid.wait_err == MR_OK);
    CHECK(mr_waitq_empty(&sem.waitq));
    CHECK(mr_sem_deinit(&sem) == MR_OK);
    CHECK(mr_debug_verify_invariants() == MR_OK);
}

static void test_timeout_and_isr_preempt(void) {
    mr_sem_t sem;

    reset_env();
    CHECK(mr_kernel_init() == MR_OK);
    CHECK(mr_sem_init(&sem, 0u, 1u) == MR_OK);
    CHECK(mr_task_init(&t_hi, "hi", dummy_task, NULL, 5u,  s_hi, sizeof(s_hi), 8u) == MR_OK);
    CHECK(mr_task_init(&t_lo, "lo", dummy_task, NULL, 15u, s_lo, sizeof(s_lo), 8u) == MR_OK);
    CHECK(mr_kernel_start() == MR_OK);

    /* t_hi blocks with 3-tick timeout -> t_lo runs. */
    CHECK(mr_sem_take(&sem, 3u) == MR_OK);
    CHECK(mr_task_self() == &t_lo);
    CHECK(mr_task_get_state(&t_hi) == MR_TASK_STATE_BLOCKED);

    /* Invalid timeout (> MR_TICK_MAX_DELAY) rejected cleanly. */
    CHECK(mr_sem_take(&sem, (mr_tick_t)(MR_TICK_MAX_DELAY + 1u)) == MR_ERR_INVAL);

    /* Advance 3 ticks -> t_hi times out and preempts t_lo with MR_ERR_TIMEOUT. */
    fire_tick();
    fire_tick();
    CHECK(mr_task_self() == &t_lo);
    fire_tick();
    CHECK(mr_task_self() == &t_hi);
    CHECK(t_hi.wait_err == MR_ERR_TIMEOUT);
    CHECK(mr_waitq_empty(&sem.waitq));

    /* t_hi blocks again (forever); ISR give_from_isr preempts t_lo on ISR exit! */
    CHECK(mr_sem_take(&sem, MR_WAIT_FOREVER) == MR_OK);
    CHECK(mr_task_self() == &t_lo);

    mr_host_set_in_isr(true);
    CHECK(mr_sem_give_from_isr(&sem) == MR_OK);
    CHECK(mr_task_self() == &t_lo); /* deferred inside ISR */
    mr_host_set_in_isr(false);      /* tail-chains PendSV immediately! */
    CHECK(mr_task_self() == &t_hi);
    CHECK(t_hi.wait_err == MR_OK);
    CHECK(mr_sem_deinit(&sem) == MR_OK);
    CHECK(mr_debug_verify_invariants() == MR_OK);
}

int main(void) {
    test_init_deinit_and_contracts();
    test_binary_and_counting_bounds();
    test_blocking_prio_wakeup_and_direct_handoff();
    test_timeout_and_isr_preempt();

    printf("test_s5b_sem: %u passed, %u failed\n", g_pass, g_fail);
    return (g_fail == 0u) ? 0 : 1;
}

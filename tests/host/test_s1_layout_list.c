#include <stdio.h>
#include <string.h>

#include "minirtos.h"
#include "mr_internal.h"

/*
 * minirtos Step 1 Host Unit Test Suite:
 *   1. TCB ABI layout, 8-byte stack macro alignment, CTZ bit-scan verification
 *   2. Intrusive circular doubly-linked list & disjoint multi-node membership
 *   3. 32-level O(1) bitmap ready queue & round-robin rotation
 *   4. Priority-ordered wait queue (`mr_waitq_t`) with FIFO tie-breaking
 *   5. Wrap-safe sorted wake-tick list across 0xFFFFFFFF -> 0x00000000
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

static void init_dummy_tcb(mr_task_t *tcb, const char *name, uint8_t prio)
{
    memset(tcb, 0, sizeof(*tcb));
    tcb->name      = name;
    tcb->base_prio = prio;
    tcb->eff_prio  = prio;
    mr_list_init(&tcb->sched_node);
    mr_list_init(&tcb->timer_node);
    mr_list_init(&tcb->all_node);
    mr_list_init(&tcb->held_mutex_list);
}

/* 1. TCB layout, stack alignment macros, error strings, and CTZ */
static void test_tcb_and_stack_layout(void)
{
    MR_STACK_DEFINE(s_test_stack_odd, 250u);
    uint8_t p;

    printf(" [Step 1.1] test_tcb_and_stack_layout\n");

    CHECK(offsetof(mr_task_t, sp) == 0u);
    CHECK(offsetof(mr_task_t, exc_return) == sizeof(void *));
    CHECK(sizeof(mr_stack_elem_t) == 8u);

    /* 250 bytes rounded up to 8-byte elements -> 32 * 8 = 256 bytes */
    CHECK(sizeof(s_test_stack_odd) == 256u);
    CHECK((((uintptr_t)&s_test_stack_odd[0]) & 7u) == 0u);

    /* Millisecond-to-tick ceiling + 1 guard tick macro (@ default 1000 Hz) */
    CHECK(MR_MS_TO_TICKS_AT_LEAST(1u) == 2u);
    CHECK(MR_MS_TO_TICKS_AT_LEAST(10u) == 11u);

    /* IPC control block magic constants must be distinct non-zero 32-bit tags */
    CHECK(MR_SEM_MAGIC_INIT != 0u);
    CHECK(MR_MUTEX_MAGIC_INIT != 0u);
    CHECK(MR_MQ_MAGIC_INIT != 0u);
    CHECK(MR_SEM_MAGIC_INIT != MR_MUTEX_MAGIC_INIT);
    CHECK(MR_MUTEX_MAGIC_INIT != MR_MQ_MAGIC_INIT);

    /* Verify error code diagnostic strings */
    CHECK(strcmp(mr_err_str(MR_OK), "MR_OK") == 0);
    CHECK(strcmp(mr_err_str(MR_ERR_ALIGN), "MR_ERR_ALIGN") == 0);
    CHECK(strcmp(mr_err_str(MR_ERR_SIZE), "MR_ERR_SIZE") == 0);
    CHECK(strcmp(mr_err_str(MR_ERR_ISR_CTX), "MR_ERR_ISR_CTX") == 0);

    /* Exhaustively cross-check hardware/builtin CTZ and pure-C99 De Bruijn CTZ */
    for (p = 0u; p < 32u; p++) {
        uint32_t single = ((uint32_t)1u << p);
        uint32_t multi  = single | 0x80000000u; /* Idle bit 31 also set */
        CHECK(mr_ctz32_sw(single) == p);
        CHECK(mr_port_ctz32(single) == p);
        CHECK(mr_ctz32_sw(multi) == p);
        CHECK(mr_port_ctz32(multi) == p);
    }
}

/* 2. Intrusive circular doubly-linked list & disjoint multi-node membership */
static void test_intrusive_circular_list(void)
{
    mr_list_node_t head_a;
    mr_list_node_t head_b;
    mr_list_node_t head_all;
    mr_task_t t1, t2, t3;

    printf(" [Step 1.2] test_intrusive_circular_list\n");

    mr_list_init(&head_a);
    mr_list_init(&head_b);
    mr_list_init(&head_all);
    init_dummy_tcb(&t1, "t1", 1u);
    init_dummy_tcb(&t2, "t2", 2u);
    init_dummy_tcb(&t3, "t3", 3u);

    CHECK(mr_list_empty(&head_a));
    CHECK(!mr_list_is_linked(&t1.sched_node));

    /* Rotate on empty and 1-element list must be safe no-ops */
    mr_list_rotate_left(&head_a);
    CHECK(mr_list_empty(&head_a));

    mr_list_insert_tail(&head_a, &t1.sched_node);
    CHECK(!mr_list_empty(&head_a));
    CHECK(mr_list_is_linked(&t1.sched_node));
    mr_list_rotate_left(&head_a);
    CHECK(MR_CONTAINER_OF(mr_list_first(&head_a), mr_task_t, sched_node) == &t1);

    /* Simultaneous disjoint membership: t1 in waitq (head_a), tick_list (head_b), all_tasks (head_all) */
    mr_list_insert_tail(&head_b, &t1.timer_node);
    mr_list_insert_tail(&head_all, &t1.all_node);
    CHECK(mr_list_is_linked(&t1.sched_node));
    CHECK(mr_list_is_linked(&t1.timer_node));
    CHECK(mr_list_is_linked(&t1.all_node));

    /* Unlinking timer_node (e.g. early IPC wakeup) must not disturb sched_node or all_node */
    mr_list_remove(&t1.timer_node);
    CHECK(!mr_list_is_linked(&t1.timer_node));
    CHECK(mr_list_empty(&head_b));
    CHECK(mr_list_is_linked(&t1.sched_node));
    CHECK(mr_list_is_linked(&t1.all_node));

    /* Idempotent double remove must be a safe no-op */
    mr_list_remove(&t1.timer_node);
    CHECK(!mr_list_is_linked(&t1.timer_node));

    /* 3-element rotation: [t1, t2, t3] -> [t2, t3, t1] */
    mr_list_insert_tail(&head_a, &t2.sched_node);
    mr_list_insert_tail(&head_a, &t3.sched_node);
    mr_list_rotate_left(&head_a);
    CHECK(MR_CONTAINER_OF(mr_list_first(&head_a), mr_task_t, sched_node) == &t2);
    mr_list_remove(&t2.sched_node);
    CHECK(MR_CONTAINER_OF(mr_list_first(&head_a), mr_task_t, sched_node) == &t3);
    mr_list_remove(&t3.sched_node);
    CHECK(MR_CONTAINER_OF(mr_list_first(&head_a), mr_task_t, sched_node) == &t1);
    mr_list_remove(&t1.sched_node);
    CHECK(mr_list_empty(&head_a));
}

/* 3. 32-level bitmap + circular list ready queue */
static void test_ready_queue_32_levels(void)
{
    mr_ready_queue_t rq;
    mr_task_t idle, low, w1, w2, w3, high;

    printf(" [Step 1.3] test_ready_queue_32_levels\n");

    mr_readyq_init(&rq);
    CHECK(rq.bitmap == 0u);
    CHECK(mr_readyq_peek_highest(&rq) == NULL);

    init_dummy_tcb(&idle, "idle", MR_PRIO_IDLE); /* 31 */
    init_dummy_tcb(&low,  "low",  25u);
    init_dummy_tcb(&w1,   "w1",   10u);
    init_dummy_tcb(&w2,   "w2",   10u);
    init_dummy_tcb(&w3,   "w3",   10u);
    init_dummy_tcb(&high, "high", 0u);

    mr_readyq_insert_tail(&rq, &idle);
    CHECK(mr_readyq_peek_highest(&rq) == &idle);

    mr_readyq_insert_tail(&rq, &low);
    CHECK(mr_readyq_peek_highest(&rq) == &low);

    /* Three peer tasks sharing priority 10 */
    mr_readyq_insert_tail(&rq, &w1);
    mr_readyq_insert_tail(&rq, &w2);
    mr_readyq_insert_tail(&rq, &w3);
    CHECK(mr_readyq_peek_highest(&rq) == &w1);

    /* Preempted by priority 0 */
    mr_readyq_insert_tail(&rq, &high);
    CHECK(mr_readyq_peek_highest(&rq) == &high);

    /* Remove prio 0 -> falls back to front of prio 10 (w1) */
    mr_readyq_remove(&rq, &high);
    CHECK((rq.bitmap & 1u) == 0u);
    CHECK(mr_readyq_peek_highest(&rq) == &w1);

    /* Round-robin rotation at prio 10: w1 -> w2 -> w3 -> w1 */
    mr_readyq_rotate(&rq, 10u);
    CHECK(mr_readyq_peek_highest(&rq) == &w2);
    mr_readyq_rotate(&rq, 10u);
    CHECK(mr_readyq_peek_highest(&rq) == &w3);
    mr_readyq_rotate(&rq, 10u);
    CHECK(mr_readyq_peek_highest(&rq) == &w1);

    /* Removing w1 and w2 must keep bit 10 set until w3 also leaves */
    mr_readyq_remove(&rq, &w1);
    mr_readyq_remove(&rq, &w2);
    CHECK((rq.bitmap & (1u << 10u)) != 0u);
    CHECK(mr_readyq_peek_highest(&rq) == &w3);

    mr_readyq_remove(&rq, &w3);
    CHECK((rq.bitmap & (1u << 10u)) == 0u);
    CHECK(mr_readyq_peek_highest(&rq) == &low);

    mr_readyq_remove(&rq, &low);
    CHECK(mr_readyq_peek_highest(&rq) == &idle);
}

/* 4. Priority-ordered wait queue (`mr_waitq_t`) with FIFO tie-breaking */
static void test_priority_waitq_ordering(void)
{
    mr_waitq_t wq;
    mr_task_t t_p20_a, t_p5_a, t_p10, t_p5_b, t_p0, t_p20_b;
    mr_task_t *expected[6];
    int i;

    printf(" [Step 1.4] test_priority_waitq_ordering\n");

    mr_waitq_init(&wq);
    CHECK(mr_waitq_empty(&wq));
    CHECK(mr_waitq_peek(&wq) == NULL);

    init_dummy_tcb(&t_p20_a, "p20_a", 20u);
    init_dummy_tcb(&t_p5_a,  "p5_a",  5u);
    init_dummy_tcb(&t_p10,   "p10",   10u);
    init_dummy_tcb(&t_p5_b,  "p5_b",  5u);
    init_dummy_tcb(&t_p0,    "p0",    0u);
    init_dummy_tcb(&t_p20_b, "p20_b", 20u);

    mr_waitq_insert(&wq, &t_p20_a);
    mr_waitq_insert(&wq, &t_p5_a);
    mr_waitq_insert(&wq, &t_p10);
    mr_waitq_insert(&wq, &t_p5_b);
    mr_waitq_insert(&wq, &t_p0);
    mr_waitq_insert(&wq, &t_p20_b);

    expected[0] = &t_p0;
    expected[1] = &t_p5_a;
    expected[2] = &t_p5_b;
    expected[3] = &t_p10;
    expected[4] = &t_p20_a;
    expected[5] = &t_p20_b;

    for (i = 0; i < 6; i++) {
        mr_task_t *front = mr_waitq_peek(&wq);
        CHECK(front == expected[i]);
        if (front != NULL) {
            mr_list_remove(&front->sched_node);
        }
    }
    CHECK(mr_waitq_empty(&wq));
}

/* 5. Wrap-safe sorted absolute wake-tick queue across 0xFFFFFFFF -> 0 */
static void test_wrap_safe_tick_list(void)
{
    mr_list_node_t tick_list;
    mr_tick_t base_now = 0xFFFFFFF0u; /* 16 ticks before 32-bit rollover */
    mr_task_t ta, tb, tc, td, te;
    mr_task_t *head_task;

    printf(" [Step 1.5] test_wrap_safe_tick_list\n");

    mr_list_init(&tick_list);
    init_dummy_tcb(&ta, "ta_+8",   1u);
    init_dummy_tcb(&tb, "tb_+16",  2u);
    init_dummy_tcb(&tc, "tc_+32",  3u);
    init_dummy_tcb(&td, "td_+8_2", 4u);
    init_dummy_tcb(&te, "te_max",  5u);

    ta.wake_tick = base_now + 8u;                 /* 0xFFFFFFF8u */
    tb.wake_tick = base_now + 16u;                /* 0x00000000u (exact rollover) */
    tc.wake_tick = base_now + 32u;                /* 0x00000010u (post-rollover) */
    td.wake_tick = base_now + 8u;                 /* 0xFFFFFFF8u (tie with ta) */
    te.wake_tick = base_now + MR_TICK_MAX_DELAY;  /* 0x7FFFFFEFu (max half-space) */

    /* Insert in scrambled order; ta inserted before td to verify FIFO tie-break */
    mr_tick_list_insert(&tick_list, &tc);
    mr_tick_list_insert(&tick_list, &te);
    mr_tick_list_insert(&tick_list, &ta);
    mr_tick_list_insert(&tick_list, &td);
    mr_tick_list_insert(&tick_list, &tb);

    /* At 0xFFFFFFF7, nobody has expired yet */
    head_task = MR_CONTAINER_OF(mr_list_first(&tick_list), mr_task_t, timer_node);
    CHECK(head_task == &ta);
    CHECK(!mr_tick_reached(0xFFFFFFF7u, head_task->wake_tick));

    /* At 0xFFFFFFF8, ta and td expire in FIFO order; tb (0x00000000) does NOT */
    CHECK(mr_tick_reached(0xFFFFFFF8u, head_task->wake_tick));
    mr_list_remove(&head_task->timer_node);

    head_task = MR_CONTAINER_OF(mr_list_first(&tick_list), mr_task_t, timer_node);
    CHECK(head_task == &td);
    CHECK(mr_tick_reached(0xFFFFFFF8u, head_task->wake_tick));
    mr_list_remove(&head_task->timer_node);

    head_task = MR_CONTAINER_OF(mr_list_first(&tick_list), mr_task_t, timer_node);
    CHECK(head_task == &tb);
    CHECK(!mr_tick_reached(0xFFFFFFF8u, head_task->wake_tick));
    CHECK(!mr_tick_reached(0xFFFFFFFFu, head_task->wake_tick));

    /* Rollover to 0x00000000 -> tb expires; tc (0x00000010) still waiting */
    CHECK(mr_tick_reached(0x00000000u, head_task->wake_tick));
    mr_list_remove(&head_task->timer_node);

    head_task = MR_CONTAINER_OF(mr_list_first(&tick_list), mr_task_t, timer_node);
    CHECK(head_task == &tc);
    CHECK(!mr_tick_reached(0x0000000Fu, head_task->wake_tick));
    CHECK(mr_tick_reached(0x00000010u, head_task->wake_tick));

    /* Simulate early IPC cancellation of tc */
    mr_list_remove(&tc.timer_node);

    /* Only max-delay te (0x7FFFFFEF) remains, unreached at 0x00000010 */
    head_task = MR_CONTAINER_OF(mr_list_first(&tick_list), mr_task_t, timer_node);
    CHECK(head_task == &te);
    CHECK(!mr_tick_reached(0x00000010u, head_task->wake_tick));
    CHECK(mr_tick_reached(0x7FFFFFEFu, head_task->wake_tick));
    mr_list_remove(&te.timer_node);
    CHECK(mr_list_empty(&tick_list));
}

int main(void)
{
    printf("=== minirtos Step 1 Unit Tests ===\n");
    test_tcb_and_stack_layout();
    test_intrusive_circular_list();
    test_ready_queue_32_levels();
    test_priority_waitq_ordering();
    test_wrap_safe_tick_list();

    printf("=== Summary: %d passed, %d failed ===\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}

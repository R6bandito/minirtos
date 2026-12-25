#ifndef MR_INTERNAL_H
#define MR_INTERNAL_H

#include "mr_types.h"
#include "mr_port.h"

/* ==========================================================================
 * 1. Container-of & Intrusive Circular Doubly-Linked List Primitives
 * ========================================================================== */

/* Recover enclosing struct pointer from an embedded member pointer. */
#define MR_CONTAINER_OF(ptr, type, member) \
    ((type *)((char *)(ptr) - offsetof(type, member)))

/* Initialize a list head or standalone unlinked node to point to itself. */
static inline void mr_list_init(mr_list_node_t *node)
{
    node->prev = node;
    node->next = node;
}

/* Return true if a sentinel list head contains no elements. */
static inline bool mr_list_empty(const mr_list_node_t *head)
{
    return (head->next == head);
}

/* Return true if an embedded node is currently linked into a list. */
static inline bool mr_list_is_linked(const mr_list_node_t *node)
{
    return (node->next != node);
}

/* Core link helper: insert `node` strictly between `prev` and `next`. */
static inline void mr_list_link_between(mr_list_node_t *prev,
                                        mr_list_node_t *next,
                                        mr_list_node_t *node)
{
    node->next = next;
    node->prev = prev;
    prev->next = node;
    next->prev = node;
}

/* Insert `node` immediately before `pos` (when `pos == head`, appends at tail). */
static inline void mr_list_insert_before(mr_list_node_t *pos, mr_list_node_t *node)
{
    mr_list_link_between(pos->prev, pos, node);
}

/* Insert `node` at the front of `head` (becomes head->next). */
static inline void mr_list_insert_head(mr_list_node_t *head, mr_list_node_t *node)
{
    mr_list_link_between(head, head->next, node);
}

/* Insert `node` at the back of `head` (becomes head->prev, FIFO order). */
static inline void mr_list_insert_tail(mr_list_node_t *head, mr_list_node_t *node)
{
    mr_list_link_between(head->prev, head, node);
}

/*
 * Remove `node` from its list and reset it to self-loop state.
 * Idempotent: calling remove on an already-unlinked node is a safe no-op.
 */
static inline void mr_list_remove(mr_list_node_t *node)
{
    mr_list_node_t *prev = node->prev;
    mr_list_node_t *next = node->next;
    prev->next = next;
    next->prev = prev;
    node->prev = node;
    node->next = node;
}

/* Return the first element node of non-empty `head` (caller checks !empty). */
static inline mr_list_node_t *mr_list_first(const mr_list_node_t *head)
{
    return head->next;
}

/*
 * Rotate `head` left by one element for O(1) same-priority round-robin:
 * moves current front element to back; no-op if list has 0 or 1 element.
 */
static inline void mr_list_rotate_left(mr_list_node_t *head)
{
    if (head->next != head && head->next->next != head) {
        mr_list_node_t *first = head->next;
        mr_list_remove(first);
        mr_list_insert_tail(head, first);
    }
}

/* ==========================================================================
 * 2. 32-Level O(1) Ready Queue Layout (260 Bytes on 32-bit Targets)
 * ========================================================================== */

typedef struct mr_ready_queue {
    uint32_t       bitmap;              /* Bit `p` (1u << p) == 1 iff lists[p] is non-empty */
    mr_list_node_t lists[MR_PRIO_MAX];  /* Per-priority circular doubly-linked task lists */
} mr_ready_queue_t;

static inline void mr_readyq_init(mr_ready_queue_t *rq)
{
    uint32_t i;
    rq->bitmap = 0u;
    for (i = 0u; i < MR_PRIO_MAX; i++) {
        mr_list_init(&rq->lists[i]);
    }
}

/* Enqueue `task` at the tail of its effective priority level (standard FIFO). */
static inline void mr_readyq_insert_tail(mr_ready_queue_t *rq, mr_task_t *task)
{
    uint8_t prio = task->eff_prio;
    mr_list_insert_tail(&rq->lists[prio], &task->sched_node);
    rq->bitmap |= ((uint32_t)1u << prio);
}

/* Enqueue `task` at the head of its effective priority level (e.g. priority demotion). */
static inline void mr_readyq_insert_head(mr_ready_queue_t *rq, mr_task_t *task)
{
    uint8_t prio = task->eff_prio;
    mr_list_insert_head(&rq->lists[prio], &task->sched_node);
    rq->bitmap |= ((uint32_t)1u << prio);
}

/* Remove `task` from `rq` at its current `task->eff_prio` and update bitmap if empty. */
static inline void mr_readyq_remove(mr_ready_queue_t *rq, mr_task_t *task)
{
    uint8_t prio = task->eff_prio;
    mr_list_remove(&task->sched_node);
    if (mr_list_empty(&rq->lists[prio])) {
        rq->bitmap &= ~((uint32_t)1u << prio);
    }
}

/*
 * O(1) lookup of the highest-priority runnable task in `rq`.
 * Returns NULL only when `rq->bitmap == 0u` (before Idle task initialization).
 */
static inline mr_task_t *mr_readyq_peek_highest(const mr_ready_queue_t *rq)
{
    uint8_t top_prio;
    if (rq->bitmap == 0u) {
        return NULL;
    }
    top_prio = mr_port_ctz32(rq->bitmap);
    return MR_CONTAINER_OF(mr_list_first(&rq->lists[top_prio]), mr_task_t, sched_node);
}

/* Rotate same-priority list `prio` for round-robin time slicing / yield. */
static inline void mr_readyq_rotate(mr_ready_queue_t *rq, uint8_t prio)
{
    mr_list_rotate_left(&rq->lists[prio]);
}

/* ==========================================================================
 * 3. Priority-Ordered Wait Queue (`mr_waitq_t`) Layout Helpers
 * ========================================================================== */

static inline void mr_waitq_init(mr_waitq_t *wq)
{
    mr_list_init(&wq->list);
}

static inline bool mr_waitq_empty(const mr_waitq_t *wq)
{
    return mr_list_empty(&wq->list);
}

/*
 * Insert `task->sched_node` into `wq` ordered by `eff_prio` ascending
 * (0 highest priority at front; equal priorities maintain FIFO order).
 */
static inline void mr_waitq_insert(mr_waitq_t *wq, mr_task_t *task)
{
    mr_list_node_t *pos = wq->list.next;
    while (pos != &wq->list) {
        const mr_task_t *cur = MR_CONTAINER_OF(pos, mr_task_t, sched_node);
        if (task->eff_prio < cur->eff_prio) {
            break;
        }
        pos = pos->next;
    }
    mr_list_insert_before(pos, &task->sched_node);
}

/* Peek highest-priority waiting task without removing it, or NULL if empty. */
static inline mr_task_t *mr_waitq_peek(const mr_waitq_t *wq)
{
    if (mr_list_empty(&wq->list)) {
        return NULL;
    }
    return MR_CONTAINER_OF(wq->list.next, mr_task_t, sched_node);
}

/* ==========================================================================
 * 4. Wrap-Safe Tick Comparison & Sorted Wake-Tick Queue Helpers
 * ========================================================================== */

/*
 * Modulo-2^32 half-space ordering:
 * Returns true if tick `a` is strictly before tick `b`.
 */
static inline bool mr_tick_before(mr_tick_t a, mr_tick_t b)
{
    return ((int32_t)(uint32_t)(a - b) < 0);
}

/*
 * Returns true if current tick `now` has reached or passed `wake_tick`:
 * equivalent to `(int32_t)(wake_tick - now) <= 0`.
 */
static inline bool mr_tick_reached(mr_tick_t now, mr_tick_t wake_tick)
{
    return ((int32_t)(uint32_t)(wake_tick - now) <= 0);
}

/*
 * Insert `task->timer_node` into `tick_list` ordered by `task->wake_tick`
 * ascending (wrap-safe; tasks waking on the exact same tick keep FIFO order).
 */
static inline void mr_tick_list_insert(mr_list_node_t *tick_list, mr_task_t *task)
{
    mr_list_node_t *pos = tick_list->next;
    while (pos != tick_list) {
        const mr_task_t *cur = MR_CONTAINER_OF(pos, mr_task_t, timer_node);
        if (mr_tick_before(task->wake_tick, cur->wake_tick)) {
            break;
        }
        pos = pos->next;
    }
    mr_list_insert_before(pos, &task->timer_node);
}

#endif /* MR_INTERNAL_H */

#ifndef MR_PORT_HOST_H
#define MR_PORT_HOST_H

#include <stdbool.h>
#include <stdint.h>

/*
 * Host simulation control interface for pure-C99 deterministic unit tests.
 * Models Cortex-M4 BASEPRI masking, ISR nesting, and deferred PendSV coalescing.
 */

/* Reset all host simulation registers and counters to power-on defaults. */
void     mr_host_reset(void);

/*
 * Simulate entering/leaving an external managed ISR.
 * Leaving ISR with interrupts unmasked and defer disabled automatically
 * flushes any pending PendSV (mirrors Cortex-M4 tail-chaining).
 */
void     mr_host_set_in_isr(bool in_isr);

/*
 * Force PendSV requests to stay pending even in unmasked thread mode so tests
 * can inspect intermediate state (e.g. g_mr_next_tcb refreshes, DYING window).
 */
void     mr_host_set_defer_pendsv(bool defer);

/* Explicitly execute a pending PendSV switch (calls mr_sched_switch_context). */
void     mr_host_flush_pendsv(void);

/* Simulation state inspection helpers for assertions. */
bool     mr_host_is_pendsv_pending(void);
bool     mr_host_is_irq_masked(void);
uint32_t mr_host_get_irq_mask(void);
uint32_t mr_host_get_yield_count(void);
uint32_t mr_host_get_switch_count(void);
uint32_t mr_host_get_start_count(void);
uint32_t mr_host_get_halt_count(void);

#endif /* MR_PORT_HOST_H */

#include "mr_port_host.h"
#include "mr_internal.h"

/*
 * Pure-C99 host simulation port (Step 2).
 * Does NOT spawn OS threads or fibers; deterministically simulates Cortex-M4
 * BASEPRI nesting, IPSR context, and deferred PendSV tail-chain coalescing.
 */

static uint32_t s_sim_irq_masked   = 0u;
static bool     s_sim_in_isr       = false;
static bool     s_sim_defer_pendsv = false;
static bool     s_sim_pendsv_pend  = false;

static uint32_t s_sim_yield_count  = 0u;
static uint32_t s_sim_switch_count = 0u;
static uint32_t s_sim_start_count  = 0u;
static uint32_t s_sim_halt_count   = 0u;

static void host_maybe_flush_pendsv(void)
{
    if (s_sim_pendsv_pend &&
        !s_sim_in_isr &&
        (s_sim_irq_masked == 0u) &&
        !s_sim_defer_pendsv) {
        s_sim_pendsv_pend = false;
        s_sim_switch_count++;
        mr_sched_switch_context();
    }
}

void mr_host_reset(void)
{
    s_sim_irq_masked   = 0u;
    s_sim_in_isr       = false;
    s_sim_defer_pendsv = false;
    s_sim_pendsv_pend  = false;

    s_sim_yield_count  = 0u;
    s_sim_switch_count = 0u;
    s_sim_start_count  = 0u;
    s_sim_halt_count   = 0u;
}

void mr_host_set_in_isr(bool in_isr)
{
    s_sim_in_isr = in_isr;
    if (!in_isr) {
        host_maybe_flush_pendsv();
    }
}

void mr_host_set_defer_pendsv(bool defer)
{
    s_sim_defer_pendsv = defer;
    if (!defer) {
        host_maybe_flush_pendsv();
    }
}

void mr_host_flush_pendsv(void)
{
    if (s_sim_pendsv_pend) {
        s_sim_pendsv_pend = false;
        s_sim_switch_count++;
        mr_sched_switch_context();
    }
}

bool mr_host_is_pendsv_pending(void)
{
    return s_sim_pendsv_pend;
}

bool mr_host_is_irq_masked(void)
{
    return (s_sim_irq_masked != 0u);
}

uint32_t mr_host_get_irq_mask(void)
{
    return s_sim_irq_masked;
}

uint32_t mr_host_get_yield_count(void)
{
    return s_sim_yield_count;
}

uint32_t mr_host_get_switch_count(void)
{
    return s_sim_switch_count;
}

uint32_t mr_host_get_start_count(void)
{
    return s_sim_start_count;
}

uint32_t mr_host_get_halt_count(void)
{
    return s_sim_halt_count;
}

/* ==========================================================================
 * mr_port.h Contract Implementation
 * ========================================================================== */

mr_irq_state_t mr_port_irq_save(void)
{
    mr_irq_state_t prev = s_sim_irq_masked;
    s_sim_irq_masked = MR_CFG_BASEPRI_MASK;
    return prev;
}

void mr_port_irq_restore(mr_irq_state_t state)
{
    s_sim_irq_masked = state;
    host_maybe_flush_pendsv();
}

bool mr_port_is_in_isr(void)
{
    return s_sim_in_isr;
}

void *mr_port_stack_init(mr_stack_elem_t *stack_base,
                         size_t           stack_bytes,
                         mr_task_fn_t     entry,
                         void            *arg,
                         void           (*exit_trampoline)(void))
{
    uint32_t *top;
    (void)entry;
    (void)arg;
    (void)exit_trampoline;

    /* Reserve a simulated 64B (16-word) frame at top of 8B-aligned stack. */
    top = (uint32_t *)(void *)((uint8_t *)(void *)stack_base + stack_bytes);
    return (void *)(top - 16u);
}

void mr_port_start_first_task(void)
{
    s_sim_start_count++;
    s_sim_irq_masked = 0u;
    s_sim_pendsv_pend = false;
}

void mr_port_yield(void)
{
    s_sim_yield_count++;
    s_sim_pendsv_pend = true;
    host_maybe_flush_pendsv();
}

void mr_port_halt(void)
{
    /* Record halt without blocking so host unit tests can assert panic paths. */
    s_sim_halt_count++;
}

#include "mr_port.h"

/*
 * Temporary compile-only stub for Cortex-M4 (Step 2).
 * Replaced in Step 3 by real BASEPRI inline masking and mr_port_asm.S.
 */

mr_irq_state_t mr_port_irq_save(void)
{
    return 0u;
}

void mr_port_irq_restore(mr_irq_state_t state)
{
    (void)state;
}

bool mr_port_is_in_isr(void)
{
    return false;
}

void *mr_port_stack_init(mr_stack_elem_t *stack_base,
                         size_t           stack_bytes,
                         mr_task_fn_t     entry,
                         void            *arg,
                         void           (*exit_trampoline)(void))
{
    uint8_t *top = (uint8_t *)(void *)stack_base + stack_bytes;
    (void)entry;
    (void)arg;
    (void)exit_trampoline;
    return (void *)(top - 64u);
}

void mr_port_start_first_task(void)
{
    for (;;) {
    }
}

void mr_port_yield(void)
{
}

void mr_port_halt(void)
{
    for (;;) {
    }
}

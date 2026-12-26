#ifndef MR_PORT_H
#define MR_PORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mr_config.h"
#include "mr_types.h"

/*
 * Narrow hardware/simulation port contract required by the minirtos C99 kernel.
 *   - host_test : port/host_test/mr_port_host.c (Step 2 pure-C99 simulator)
 *   - cortex_m4 : Step 2 compile stub -> Step 3 real BASEPRI + mr_port_asm.S
 */

typedef uint32_t mr_irq_state_t;

/*
 * Minimum aligned stack size enforced by mr_task_init().
 *   - Soft-float (Phase 1): 8B canary + 64B basic frame + 56B margin = 128B
 *   - Hardware FPU (Phase 2): 8B canary + 200B extended frame + 56B margin = 264B
 */
#if (MR_CFG_ENABLE_FPU != 0)
#define MR_PORT_MIN_STACK_BYTES     264u
#else
#define MR_PORT_MIN_STACK_BYTES     128u
#endif

/* ==========================================================================
 * 1. Bit-Scan Acceleration (O(1) Ready Bitmap Lookup)
 * ========================================================================== */

/*
 * Pure C99 De Bruijn O(1) Count-Trailing-Zeros fallback for non-GCC compilers
 * and cross-verification unit tests. Precondition: `x != 0u`.
 */
static inline uint8_t mr_ctz32_sw(uint32_t x)
{
    static const uint8_t s_debruijn_ctz32[32] = {
         0u,  1u, 28u,  2u, 29u, 14u, 24u,  3u,
        30u, 22u, 20u, 15u, 25u, 17u,  4u,  8u,
        31u, 27u, 13u, 23u, 21u, 19u, 16u,  7u,
        26u, 12u, 18u,  6u, 11u,  5u, 10u,  9u
    };
    uint32_t lsb = x & (0u - x);
    uint32_t idx = (uint32_t)(lsb * 0x077CB531u) >> 27u;
    return s_debruijn_ctz32[idx];
}

/*
 * Return index (0..31) of the least-significant set bit in `x`.
 * Precondition: `x != 0u`.
 * On Cortex-M4 with arm-none-eabi-gcc, __builtin_ctz emits single-cycle `rbit` + `clz`.
 */
static inline uint8_t mr_port_ctz32(uint32_t x)
{
#if defined(__GNUC__) || defined(__clang__)
    return (uint8_t)__builtin_ctz(x);
#else
    return mr_ctz32_sw(x);
#endif
}

/* ==========================================================================
 * 2. Interrupt Masking, Context Detection & Switching Hooks
 * ========================================================================== */

/* Mask RTOS-managed interrupts (BASEPRI on Cortex-M4) and return prior mask. */
mr_irq_state_t mr_port_irq_save(void);

/* Restore interrupt mask previously returned by mr_port_irq_save(). */
void           mr_port_irq_restore(mr_irq_state_t state);

/* Return true when executing inside an ISR/exception handler (IPSR != 0). */
bool           mr_port_is_in_isr(void);

/* Build initial fake exception + software frame at top of 8B-aligned stack. */
void          *mr_port_stack_init(mr_stack_elem_t *stack_base,
                                  size_t           stack_bytes,
                                  mr_task_fn_t     entry,
                                  void            *arg,
                                  void           (*exit_trampoline)(void));

/* Start executing the first selected task (`g_mr_curr_tcb`). */
void           mr_port_start_first_task(void);

/* Request an asynchronous context switch (sets PENDSVSET on Cortex-M4). */
void           mr_port_yield(void);

/* Halt execution on unrecoverable kernel panic (host_test records & returns). */
void           mr_port_halt(void);

#endif /* MR_PORT_H */

#ifndef MR_PORT_H
#define MR_PORT_H

#include <stdint.h>
#include "mr_types.h"

/*
 * Narrow hardware/simulation port contract required by the minirtos C99 kernel.
 * Step 1 introduces bit-scan acceleration (CTZ); interrupt masking and context
 * switch hooks are completed in Step 2 (host_test) and Step 3 (cortex_m4).
 */

typedef uint32_t mr_irq_state_t;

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

#endif /* MR_PORT_H */

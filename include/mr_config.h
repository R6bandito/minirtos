#ifndef MR_CONFIG_H
#define MR_CONFIG_H

/*
 * minirtos compile-time static configuration.
 * Override any MR_CFG_* macro via compiler -D flags or user wrapper before build.
 */

/* Fixed number of scheduling priority levels: 0 (highest) .. 31 (Idle). */
#define MR_PRIO_MAX                     32u
#define MR_PRIO_IDLE                    31u
#define MR_PRIO_USER_MAX                30u

#ifndef MR_CFG_TICK_HZ
/* System tick frequency in Hz (default 1000 Hz = 1 ms per tick). */
#define MR_CFG_TICK_HZ                  1000u
#endif

#ifndef MR_CFG_DEFAULT_TIME_SLICE
/* Default round-robin quantum in ticks for same-priority tasks (>= 1). */
#define MR_CFG_DEFAULT_TIME_SLICE       10u
#endif

#ifndef MR_CFG_IDLE_STACK_BYTES
/* Built-in static Idle task stack size in bytes (must be multiple of 8). */
#define MR_CFG_IDLE_STACK_BYTES         256u
#endif

#ifndef MR_CFG_ATTR_IDLE_STACK
/* Optional linker section attribute for built-in Idle stack (e.g. CCMRAM). */
#define MR_CFG_ATTR_IDLE_STACK
#endif

#ifndef MR_CFG_NVIC_PRIO_BITS
/*
 * Number of implemented upper priority bits in Cortex-M NVIC registers.
 * STM32F4 and most Cortex-M4 parts implement 4 bits (levels 0..15).
 */
#define MR_CFG_NVIC_PRIO_BITS           4u
#endif

#ifndef MR_CFG_MAX_SYSCALL_IRQ_PRIO
/*
 * Logical NVIC priority threshold (0 .. (1 << MR_CFG_NVIC_PRIO_BITS) - 1).
 * Interrupts numerically lower (higher urgency) than this value bypass RTOS
 * BASEPRI critical sections with zero jitter and MUST NOT call minirtos APIs.
 */
#define MR_CFG_MAX_SYSCALL_IRQ_PRIO     5u
#endif

/* Hardware-shifted byte value written directly into Cortex-M BASEPRI register. */
#define MR_CFG_BASEPRI_MASK \
    ((uint32_t)((MR_CFG_MAX_SYSCALL_IRQ_PRIO) << (8u - (MR_CFG_NVIC_PRIO_BITS))) & 0xFFu)

#ifndef MR_CFG_ENABLE_FPU
/*
 * Hardware FPU (FPv4-SP-D16) context switch support:
 *   0 = Phase 1 default (-mfloat-abi=soft, 64B basic frame)
 *   1 = Phase 2 lazy-stacking S16-S31 conditional save/restore via TCB.exc_return
 */
#define MR_CFG_ENABLE_FPU               0
#endif

#ifndef MR_CFG_PI_MAX_CHAIN_DEPTH
/* Bounded lock-chain depth when propagating Mutex Priority Inheritance. */
#define MR_CFG_PI_MAX_CHAIN_DEPTH       8u
#endif

#ifndef MR_CFG_CHECK_LEVEL
/*
 * Diagnostic & invariant check level:
 *   0 = Minimal release (public API contracts active; switch canary/audit off)
 *   1 = Production default (enables O(1) stack bottom canary check on switch)
 *   2 = Test & audit mode (enables mr_debug_verify_invariants() full graph walk)
 */
#define MR_CFG_CHECK_LEVEL              1
#endif

#ifndef MR_CFG_CHECK_STACK_CANARY
/* Enable lightweight bottom-of-stack magic word check on context switch. */
#define MR_CFG_CHECK_STACK_CANARY       ((MR_CFG_CHECK_LEVEL) >= 1)
#endif

/* C99 compile-time assertion macro (no C11 _Static_assert dependency). */
#define MR_STATIC_ASSERT(cond, name) \
    typedef char mr_static_assert_##name[(cond) ? 1 : -1]

#endif /* MR_CONFIG_H */

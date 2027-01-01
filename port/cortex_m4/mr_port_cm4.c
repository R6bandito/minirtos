#include "mr_port.h"

/*
 * ARM Cortex-M4 hardware port — C-side foundation (Step 3-A).
 *
 * Responsibilities in this file:
 *   1. Hard compile-time ABI assertions locking C struct offsets for mr_port_asm.S
 *   2. BASEPRI critical section masking (MR_CFG_BASEPRI_MASK) & IPSR context check
 *   3. Initial 64-byte fake exception + software stack frame builder
 *   4. System exception priority setup (SHPR2/SHPR3), SVC launch trigger & PendSV trigger
 *   5. Panic halt routine (PRIMASK=1 + spin)
 *
 * Assembly handlers (SVC_Handler & PendSV_Handler) are added in Step 3-B / 3-C
 * inside port/cortex_m4/mr_port_asm.S.
 */

/* ==========================================================================
 * 1. Hard ABI & Configuration Assertions (Shared Contract with mr_port_asm.S)
 * ========================================================================== */

MR_STATIC_ASSERT(sizeof(void *) == 4u, cm4_pointer_must_be_32_bit);
MR_STATIC_ASSERT(sizeof(mr_irq_state_t) == 4u, cm4_irq_state_must_be_32_bit);
MR_STATIC_ASSERT(sizeof(mr_task_t) == 92u, cm4_tcb_size_must_be_92_bytes);

/* Exact offsets relied on by upcoming SVC_Handler / PendSV_Handler assembly. */
MR_STATIC_ASSERT(offsetof(mr_task_t, sp) == 0u, cm4_asm_tcb_sp_offset_0);
MR_STATIC_ASSERT(offsetof(mr_task_t, exc_return) == 4u, cm4_asm_tcb_exc_return_offset_4);
MR_STATIC_ASSERT(offsetof(mr_task_t, state) == 24u, cm4_asm_tcb_state_offset_24);
MR_STATIC_ASSERT((uint32_t)MR_TASK_STATE_DYING == 4u, cm4_asm_state_dying_is_4);

/* BASEPRI mask sanity checks (must stay shifted into implemented upper bits). */
MR_STATIC_ASSERT((MR_CFG_NVIC_PRIO_BITS >= 1u) && (MR_CFG_NVIC_PRIO_BITS <= 8u),
                 cm4_nvic_prio_bits_valid);
MR_STATIC_ASSERT((MR_CFG_MAX_SYSCALL_IRQ_PRIO > 0u) &&
                 (MR_CFG_MAX_SYSCALL_IRQ_PRIO < (1u << MR_CFG_NVIC_PRIO_BITS)),
                 cm4_max_syscall_prio_in_range);
MR_STATIC_ASSERT((MR_CFG_BASEPRI_MASK > 0u) && (MR_CFG_BASEPRI_MASK <= 0xFFu),
                 cm4_basepri_mask_non_zero);

/* Exported to mr_port_asm.S so -DMR_CFG_* overrides stay single-source-of-truth. */
const uint32_t g_mr_cm4_basepri_mask = MR_CFG_BASEPRI_MASK;

/* ==========================================================================
 * 2. ARMv7-M System Control Block (SCB) & Frame Constants
 * ========================================================================== */

#define MR_CM4_SCB_ICSR                     ((volatile uint32_t *)0xE000ED04u)
#define MR_CM4_SCB_SHPR2                    ((volatile uint32_t *)0xE000ED1Cu)
#define MR_CM4_SCB_SHPR3                    ((volatile uint32_t *)0xE000ED20u)

#define MR_CM4_ICSR_PENDSVSET               ((uint32_t)1u << 28u)

/* SHPR2[31:24] = PRI_11 (SVCall). */
#define MR_CM4_SHPR2_SVCALL_MASK            ((uint32_t)0xFF000000u)

/* SHPR3[23:16] = PRI_14 (PendSV), SHPR3[31:24] = PRI_15 (SysTick). */
#define MR_CM4_SHPR3_PENDSV_SYSTICK_MASK    ((uint32_t)0xFFFF0000u)

/* Initial xPSR with Thumb state bit EPSR.T (bit 24) set. */
#define MR_CM4_INITIAL_XPSR                 ((uint32_t)0x01000000u)

/* ==========================================================================
 * 3. Interrupt Masking & Execution Context Detection
 * ========================================================================== */

mr_irq_state_t mr_port_irq_save(void) {
    mr_irq_state_t prev;
    uint32_t       mask = MR_CFG_BASEPRI_MASK;

    /*
     * Use `basepri_max` so nesting never accidentally lowers an already
     * tighter (numerically smaller, non-zero) interrupt mask.
     * Early-clobber `=&r` prevents GCC from aliasing `prev` and `mask`.
     */
    __asm__ __volatile__(
        "mrs %0, basepri     \n\t"
        "msr basepri_max, %1 \n\t"
        "isb                 \n\t"
        : "=&r" (prev)
        : "r" (mask)
        : "memory"
    );
    return prev;
}

void mr_port_irq_restore(mr_irq_state_t state) {
    __asm__ __volatile__(
        "msr basepri, %0 \n\t"
        "isb             \n\t"
        :
        : "r" (state)
        : "memory"
    );
}

bool mr_port_is_in_isr(void) {
    uint32_t ipsr;

    __asm__ __volatile__(
        "mrs %0, ipsr"
        : "=r" (ipsr)
    );
    return (ipsr != 0u);
}

/* ==========================================================================
 * 4. Initial 64-Byte Task Stack Frame Builder
 * ========================================================================== */

/*
 * Stack layout constructed below the 8-byte-aligned stack top (grows downward):
 *
 *   High Addr  +-----------------------+  <- stack_base + stack_bytes (8B aligned)
 *              |  xPSR = 0x01000000    |  \
 *              |  PC   = entry & ~1u   |   |
 *              |  LR   = exit_tramp.   |   |
 *              |  R12  = 0x12121212    |   | Hardware exception frame (32B)
 *              |  R3   = 0x03030303    |   | auto-popped by BX EXC_RETURN
 *              |  R2   = 0x02020202    |   |
 *              |  R1   = 0x01010101    |   |
 *              |  R0   = arg           |  /
 *              +-----------------------+
 *              |  R11  = 0x11111111    |  \
 *              |  R10  = 0x10101010    |   |
 *              |  R9   = 0x09090909    |   |
 *              |  R8   = 0x08080808    |   | Software-saved frame (32B)
 *              |  R7   = 0x07070707    |   | popped by ldmia in SVC / PendSV
 *              |  R6   = 0x06060606    |   |
 *              |  R5   = 0x05050505    |   |
 *              |  R4   = 0x04040404    |  /
 *   Low Addr   +-----------------------+  <- returned initial PSP (8B aligned)
 */
void *mr_port_stack_init(mr_stack_elem_t *stack_base,
                         size_t           stack_bytes,
                         mr_task_fn_t     entry,
                         void            *arg,
                         void           (*exit_trampoline)(void))
{
    uint8_t  *top = (uint8_t *)(void *)stack_base + stack_bytes;
    uint32_t *sp  = (uint32_t *)(void *)top;

    /* Hardware-stacked exception frame (8 words = 32 bytes). */
    *(--sp) = MR_CM4_INITIAL_XPSR;                        /* xPSR (Thumb T=1) */
    *(--sp) = ((uint32_t)(uintptr_t)entry) & 0xFFFFFFFEu; /* PC (bit 0 cleared per ARMv7-M) */
    *(--sp) = (uint32_t)(uintptr_t)exit_trampoline;       /* LR (safe self-exit trampoline) */
    *(--sp) = 0x12121212u;                                /* R12 */
    *(--sp) = 0x03030303u;                                /* R3  */
    *(--sp) = 0x02020202u;                                /* R2  */
    *(--sp) = 0x01010101u;                                /* R1  */
    *(--sp) = (uint32_t)(uintptr_t)arg;                   /* R0  */

    /* Software-saved register frame (8 words = 32 bytes). */
    *(--sp) = 0x11111111u;                                /* R11 */
    *(--sp) = 0x10101010u;                                /* R10 */
    *(--sp) = 0x09090909u;                                /* R9  */
    *(--sp) = 0x08080808u;                                /* R8  */
    *(--sp) = 0x07070707u;                                /* R7  */
    *(--sp) = 0x06060606u;                                /* R6  */
    *(--sp) = 0x05050505u;                                /* R5  */
    *(--sp) = 0x04040404u;                                /* R4  */

    return (void *)sp;
}

/* ==========================================================================
 * 5. First-Task Launch, PendSV Trigger & Fatal Halt
 * ========================================================================== */

void mr_port_start_first_task(void) {
    volatile uint32_t *const shpr2 = MR_CM4_SCB_SHPR2;
    volatile uint32_t *const shpr3 = MR_CM4_SCB_SHPR3;

    /* Keep SVCall (PRI_11) at priority 0 so SVC 0 runs above BASEPRI mask. */
    *shpr2 &= ~MR_CM4_SHPR2_SVCALL_MASK;

    /* Pin PendSV (PRI_14) and SysTick (PRI_15) to lowest priority (0xFF). */
    *shpr3 = (*shpr3 & ~MR_CM4_SHPR3_PENDSV_SYSTICK_MASK)
           | MR_CM4_SHPR3_PENDSV_SYSTICK_MASK;

    /*
     * Clear PRIMASK/FAULTMASK so SVC 0 cannot escalate to HardFault.
     * SVC_Handler (Step 3-B) resets MSP from VTOR, switches to PSP, clears
     * BASEPRI to 0, and returns into the first task via EXC_RETURN.
     */
    __asm__ __volatile__(
        "cpsie i \n\t"
        "cpsie f \n\t"
        "dsb     \n\t"
        "isb     \n\t"
        "svc 0   \n\t"
        :
        :
        : "memory"
    );
}

void mr_port_yield(void) {
    *MR_CM4_SCB_ICSR = MR_CM4_ICSR_PENDSVSET;

    /*
     * In thread mode, flush the store buffer and pipeline so PendSV fires
     * immediately before returning past the yield point. Inside an ISR,
     * hardware tail-chaining handles deferred PendSV without stalling.
     */
    if (!mr_port_is_in_isr()) {
        __asm__ __volatile__(
            "dsb \n\t"
            "isb \n\t"
            :
            :
            : "memory"
        );
    }
}

void mr_port_halt(void) {
    /* Fatal panic: mask all configurable interrupts (including non-RTOS IRQs). */
    __asm__ __volatile__(
        "cpsid i \n\t"
        "dsb     \n\t"
        "isb     \n\t"
        :
        :
        : "memory"
    );

    for (;;) {
        __asm__ __volatile__("nop");
    }
}

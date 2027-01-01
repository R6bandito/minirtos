/*
 * ARM Cortex-M4 context-switch handlers for minirtos (Step 3-B).
 *
 * Exports two strong vector-table symbols (override startup .weak stubs):
 *   - SVC_Handler    : one-shot launch of the very first task (`g_mr_curr_tcb`)
 *   - PendSV_Handler : atomic `g_mr_curr_tcb -> g_mr_next_tcb` context switch
 *
 * Hard ABI offsets (`sp @ 0`, `exc_return @ 4`, `state @ 24`, `DYING == 4`)
 * are compile-time verified by MR_STATIC_ASSERT in port/cortex_m4/mr_port_cm4.c.
 */

    .syntax unified
    .cpu cortex-m4
    .thumb

#include "mr_config.h"

    /* Hard ABI offsets into `mr_task_t` (locked by MR_STATIC_ASSERT in C). */
    .equ MR_TCB_OFF_SP,          0
    .equ MR_TCB_OFF_EXC_RETURN,  4
    .equ MR_TCB_OFF_STATE,       24
    .equ MR_TASK_STATE_DYING,    4

    /* ARMv7-M System Control Block (SCB) Vector Table Offset Register. */
    .equ MR_SCB_VTOR,            0xE000ED08

    /* CONTROL: bit 1 SPSEL=1 (Thread uses PSP), bit 0 nPRIV=0 (privileged), bit 2 FPCA=0. */
    .equ MR_CONTROL_THREAD_PSP,  0x02

    .extern g_mr_curr_tcb
    .extern g_mr_cm4_basepri_mask
    .extern mr_sched_switch_context

/* ==========================================================================
 * 1. SVC_Handler — One-shot launch of the first selected task
 * ========================================================================== */
    .section .text.SVC_Handler, "ax", %progbits
    .global SVC_Handler
    .type   SVC_Handler, %function
    .thumb_func
    .align  2
SVC_Handler:
    /* 1. Reset MSP from vector table entry 0 (VTOR-aware; reclaims main() stack). */
    ldr     r0, =MR_SCB_VTOR
    ldr     r0, [r0]
    ldr     r0, [r0]
    msr     msp, r0

    /* 2. Configure Thread-mode default SP = PSP and explicitly clear FPCA = 0. */
    movs    r0, #MR_CONTROL_THREAD_PSP
    msr     control, r0
    isb

    /* 3. Load first task TCB (`g_mr_curr_tcb`). */
    ldr     r3, =g_mr_curr_tcb
    ldr     r3, [r3]                         /* r3 = first_tcb */
    ldr     r0, [r3, #MR_TCB_OFF_SP]         /* r0 = first_tcb->sp (points to R4) */
    ldr     lr, [r3, #MR_TCB_OFF_EXC_RETURN] /* lr = first_tcb->exc_return (0xFFFFFFFD) */

    /* 4. Pop software-saved frame (R4-R11); r0 advances +32 to R0 slot. */
    ldmia   r0!, {r4-r11}

    /* 5. Commit PSP, clear BASEPRI to 0, and return into first task Thread PSP. */
    msr     psp, r0
    isb
    movs    r0, #0
    msr     basepri, r0
    isb
    bx      lr
    .size   SVC_Handler, .-SVC_Handler

/* ==========================================================================
 * 2. PendSV_Handler — Atomic context switch (`g_mr_curr_tcb -> g_mr_next_tcb`)
 * ========================================================================== */
    .section .text.PendSV_Handler, "ax", %progbits
    .global PendSV_Handler
    .type   PendSV_Handler, %function
    .thumb_func
    .align  2
PendSV_Handler:
    /*
     * 1. Enter atomic switch transaction: mask RTOS-managed IRQs via BASEPRI.
     *    Using `basepri_max` guarantees a tighter mask is never lowered.
     */
    ldr     r2, =g_mr_cm4_basepri_mask
    ldr     r2, [r2]
    msr     basepri_max, r2
    isb

    /* 2. Load outgoing task pointer (`old_tcb = g_mr_curr_tcb`). */
    ldr     r3, =g_mr_curr_tcb
    ldr     r1, [r3]                         /* r1 = old_tcb */

    /*
     * 3. Skip context save if old_tcb is NULL or DYING (self-exiting task).
     *    Avoiding writes to a DYING stack ensures clean handover before release.
     */
    cbz     r1, .L_pendsv_do_switch
    ldrb    r2, [r1, #MR_TCB_OFF_STATE]
    cmp     r2, #MR_TASK_STATE_DYING
    beq     .L_pendsv_do_switch

    /* 4. Save outgoing task callee-saved registers onto its own PSP. */
    mrs     r0, psp                          /* r0 = old task PSP (points to R0) */

#if (MR_CFG_ENABLE_FPU != 0)
    /*
     * Phase 2 FPU lazy-stacking anchor (FPv4-SP-D16):
     *   EXC_RETURN bit 4 == 0 indicates an extended frame with active FPU state.
     *   Save S16-S31 just below the hardware-stacked S0-S15/FPSCR block.
     */
    tst     lr, #0x10
    it      eq
    vstmdbeq r0!, {s16-s31}
#endif

    stmdb   r0!, {r4-r11}                    /* push R4-R11, r0 -= 32 */
    str     r0, [r1, #MR_TCB_OFF_SP]         /* old_tcb->sp = r0 */
    str     lr, [r1, #MR_TCB_OFF_EXC_RETURN] /* old_tcb->exc_return = EXC_RETURN */

.L_pendsv_do_switch:
    /*
     * 5. Invoke C handover (`mr_sched_switch_context`):
     *      - Checks outgoing task stack canary (if enabled)
     *      - Completes DYING -> TERMINATED cleanup & clears magic = 0
     *      - Demotes preempted RUNNING -> READY (preserving slice_rem)
     *      - Sets g_mr_curr_tcb = g_mr_next_tcb and new->state = RUNNING
     *
     *    MSP is hardware-aligned to 8 bytes on exception entry (AAPCS safe).
     *    `bl` overwrites LR, which is intentionally reloaded from next_tcb below.
     */
    bl      mr_sched_switch_context

    /* 6. Load incoming task TCB (`new_tcb = g_mr_curr_tcb`). */
    ldr     r3, =g_mr_curr_tcb
    ldr     r1, [r3]                         /* r1 = new_tcb */
    ldr     r0, [r1, #MR_TCB_OFF_SP]         /* r0 = new_tcb->sp */
    ldr     lr, [r1, #MR_TCB_OFF_EXC_RETURN] /* lr = new_tcb->exc_return */

    /* 7. Restore incoming task callee-saved registers. */
    ldmia   r0!, {r4-r11}                    /* pop R4-R11, r0 += 32 */

#if (MR_CFG_ENABLE_FPU != 0)
    /* Restore S16-S31 iff incoming task saved an extended FPU frame. */
    tst     lr, #0x10
    it      eq
    vldmiaeq r0!, {s16-s31}
#endif

    /* 8. Commit new PSP, release BASEPRI to 0, and return to Thread PSP. */
    msr     psp, r0
    isb
    movs    r0, #0
    msr     basepri, r0
    isb
    bx      lr
    .size   PendSV_Handler, .-PendSV_Handler

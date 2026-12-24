// Guest programs for the device tests (JIT only, EL1, MMU off, on the vmapple map).
#include "harness.h"

    .arch armv8.4-a
    .text
    .p2align 14
    .globl _devices_programs_begin
    .globl _devices_programs_finish
_devices_programs_begin:

// IRQ at 0x280 and FIQ at 0x300 acknowledge, mask the timer, and EOI. Anything else records
// ESR in x23 and skips the instruction.
    .p2align 11
dvectors:
    .rept 5
    .p2align 7
    mrs x23, esr_el1
    mrs x24, elr_el1
    add x24, x24, #4
    msr elr_el1, x24
    eret
    .endr
    .p2align 7
    mrs x20, icc_iar1_el1
    add x21, x21, #1
    mov x22, #3              // enable + IMASK: the line drops
    msr cntv_ctl_el0, x22
    msr icc_eoir1_el1, x20
    eret
    .p2align 7
    mrs x20, icc_iar0_el1
    add x21, x21, #1
    mov x22, #3
    msr cntv_ctl_el0, x22
    msr icc_eoir0_el1, x20
    eret
    .rept 9
    .p2align 7
    mrs x23, esr_el1
    mrs x24, elr_el1
    add x24, x24, #4
    msr elr_el1, x24
    eret
    .endr

PROGRAM p_elapsed_timer
    wfi
    mov x15, #42
END p_elapsed_timer

// Bring up the GIC the way a kernel does, arm the virtual timer for 1 ms,
// and sleep in WFI until its interrupt (PPI 27) arrives.
PROGRAM p_timer_irq
    adr x9, dvectors
    msr vbar_el1, x9
    mov x20, #0
    mov x21, #0
    mov x23, #0
    movz x0, #0x1000, lsl #16       // GICD
    mov w2, #3
    str w2, [x0]                    // GICD_CTLR: EnableGrp0, EnableGrp1
    movz x1, #0x1001, lsl #16       // GICR RD_base
    str wzr, [x1, #0x14]            // GICR_WAKER: wake up
1:  ldr w2, [x1, #0x14]
    tbnz w2, #2, 1b                 // wait for ChildrenAsleep to clear
    add x1, x1, #0x10000            // SGI_base
    mov w2, #(1 << 27)
    str w2, [x1, #0x80]             // IGROUPR0: PPI 27 is group 1
    str w2, [x1, #0x100]            // ISENABLER0
    mov w2, #0x80
    strb w2, [x1, #0x41b]           // IPRIORITYR27
    mov x2, #0xff
    msr icc_pmr_el1, x2
    mov x2, #1
    msr icc_igrpen1_el1, x2
    mov x2, #24000                  // 1 ms at 24 MHz
    msr cntv_tval_el0, x2
    mov x2, #1
    msr cntv_ctl_el0, x2
    mrs x10, cntvct_el0
    mov x13, #500                   // give up after about half a second of wakeups
    msr daifclr, #2
2:  wfi
    cbnz x21, 3f
    subs x13, x13, #1
    b.ne 2b
3:
    mrs x11, cntvct_el0
    msr daifset, #2
    mrs x12, icc_rpr_el1            // idle again after EOI
END p_timer_irq

// The GIC as p_timer_irq brings it up, for the virtual timer's PPI 27 alone.
.macro timer_ppi_setup
    adr x9, dvectors
    msr vbar_el1, x9
    mov x23, #0
    movz x0, #0x1000, lsl #16       // GICD
    mov w2, #3
    str w2, [x0]
    movz x1, #0x1001, lsl #16       // GICR RD_base
    str wzr, [x1, #0x14]
1:  ldr w2, [x1, #0x14]
    tbnz w2, #2, 1b
    add x1, x1, #0x10000            // SGI_base
    mov w2, #(1 << 27)
    str w2, [x1, #0x80]
    str w2, [x1, #0x100]
    mov w2, #0x80
    strb w2, [x1, #0x41b]
    mov x2, #0xff
    msr icc_pmr_el1, x2
    mov x2, #1
    msr icc_igrpen1_el1, x2
.endm

// As in the Mac's idle path, a group 0 timer is pending at DAIFClr #7.
// Translate the next instruction first so a chainable exit could link to
// it at translation time. Only one instruction boundary allows the FIQ.
PROGRAM p_unmask_fiq
    timer_ppi_setup
    str wzr, [x1, #0x80]            // IGROUPR0
    mov x2, #1
    msr icc_igrpen0_el1, x2
    mov x20, #0
    mov x21, #0
    mov x10, #0
    b 3f
2:  msr daifclr, #7
3:  msr daifset, #7
    cbnz x10, 4f
    msr cntv_tval_el0, xzr
    mov x10, #1
    msr cntv_ctl_el0, x10
    mrs x11, isr_el1
    b 2b
4:  mrs x12, isr_el1
    msr cntv_ctl_el0, xzr
END p_unmask_fiq

// MSR DAIF, Xt with a group 1 timer. The first write leaves IRQ masked,
// so the dispatcher can link a chainable exit. The second unmasks it.
PROGRAM p_unmask_irq
    timer_ppi_setup
    mov x10, #1
    mov x20, #0
    mov x21, #0
    msr cntv_tval_el0, xzr
    msr cntv_ctl_el0, x10
    mrs x11, isr_el1
    mrs x12, daif
    bic x13, x12, #0x80
    b 2f
2:  msr daif, x12
    msr daifset, #2
    cmp x12, x13
    mov x12, x13
    b.ne 2b
    mrs x12, isr_el1
    msr cntv_ctl_el0, xzr
END p_unmask_irq

// xnu's idle wait when its next timer is too close to sleep for: interrupts
// masked, polling ISR_EL1 in a loop of chained blocks that never reaches the
// dispatcher. The timer must show up there by itself. Gives up after ~100 ms.
PROGRAM p_timer_poll
    timer_ppi_setup
    mrs x10, cntvct_el0             // before the timer counts from now
    mov x2, #24000                  // 1 ms
    msr cntv_tval_el0, x2
    mov x2, #1
    msr cntv_ctl_el0, x2
    movz x3, #0x24, lsl #16         // ~100 ms
2:  mrs x0, isr_el1
    cbnz x0, 3f
    mrs x11, cntvct_el0
    sub x4, x11, x10
    cmp x4, x3
    b.lo 2b
3:  mrs x11, cntvct_el0
    mrs x15, icc_hppir1_el1         // which interrupt it is
    msr cntv_ctl_el0, xzr           // timer off: the line drops
    mrs x12, isr_el1
END p_timer_poll

// The same wait with WFE in it, as xnu's wfe_to_deadline_or_interrupt has, and
// an event stream slower than the timer (EVNTI 15: one event per 2.7 ms). With
// nothing monitored the WFE waits for the timer instead of looping. x14 counts WFEs.
PROGRAM p_timer_wfe
    timer_ppi_setup
    mov x2, #(15 << 4 | 4)          // EVNTI 15, EVNTEN
    msr cntkctl_el1, x2
    mrs x10, cntvct_el0
    mov x2, #24000
    msr cntv_tval_el0, x2
    mov x2, #1
    msr cntv_ctl_el0, x2
    movz x3, #0x24, lsl #16
    mov x14, #0
2:  mrs x0, isr_el1
    cbnz x0, 3f
    wfe
    add x14, x14, #1
    mrs x11, cntvct_el0
    sub x4, x11, x10
    cmp x4, x3
    b.lo 2b
3:  mrs x11, cntvct_el0
    msr cntv_ctl_el0, xzr
    msr cntkctl_el1, xzr
END p_timer_wfe

// xnu's wait with WFE turned off (cpu_idle's poll on this platform): ISR_EL1
// alone, with an event stream slower than the timer (EVNTI 15). A read that
// finds nothing pending waits as a WFE would, so the loop polls a few times, not
// thousands. x14 counts the polls.
PROGRAM p_isr_poll_wait
    timer_ppi_setup
    mov x2, #(15 << 4 | 4)          // EVNTI 15, EVNTEN
    msr cntkctl_el1, x2
    mrs x10, cntvct_el0
    mov x2, #24000
    msr cntv_tval_el0, x2
    mov x2, #1
    msr cntv_ctl_el0, x2
    movz x3, #0x24, lsl #16
    mov x14, #0
2:  add x14, x14, #1
    mrs x0, isr_el1
    cbnz x0, 3f
    mrs x11, cntvct_el0
    sub x4, x11, x10
    cmp x4, x3
    b.lo 2b
3:  mrs x11, cntvct_el0
    msr cntv_ctl_el0, xzr
    msr cntkctl_el1, xzr
END p_isr_poll_wait

// A thousand WFEs with nothing monitored, no interrupt and no event stream (as
// in early boot): each must still come back about as soon as an event would.
PROGRAM p_wfe_stream
    msr cntkctl_el1, xzr
    mrs x10, cntvct_el0
    mov x13, #1000
2:  wfe
    subs x13, x13, #1
    b.ne 2b
    mrs x11, cntvct_el0
END p_wfe_stream

PROGRAM p_uart
    movz x0, #0x2001, lsl #16       // PL011
    adr x1, uart_msg
1:  ldrb w2, [x1], #1
    cbz w2, 2f
3:  ldr w3, [x0, #0x18]             // FR: wait while TXFF
    tbnz w3, #5, 3b
    str w2, [x0]
    b 1b
2:  ldr w4, [x0, #0xfe0]            // PeriphID0
END p_uart

uart_msg:
    .asciz "hello from the guest\n"

    .p2align 14
_devices_programs_finish:

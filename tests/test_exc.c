#include "harness.h"
#include "exception.h"
#include "translate.h"

#include <mach/mach_time.h>
#include <stdlib.h>

DECLARE_PROGRAM(p_svc);
DECLARE_PROGRAM(p_brk_undef);
DECLARE_PROGRAM(p_dabt);
DECLARE_PROGRAM(p_el0);
DECLARE_PROGRAM(p_sysregs);
DECLARE_PROGRAM(p_sysreg_fast);
DECLARE_PROGRAM(p_sysreg_el0);
DECLARE_PROGRAM(p_irq);
DECLARE_PROGRAM(p_fptrap);
DECLARE_PROGRAM(p_psci);
DECLARE_PROGRAM(p_suspend);
DECLARE_PROGRAM(p_smc);
DECLARE_PROGRAM(p_smc_nomaint);
extern const char exc_programs_begin[], exc_programs_finish[];

#define ACK_PA 0x20000000ull

static HvMachine m;
static uint8_t *stack;
static int failures, checks;

static void ack_write(void *opaque, uint64_t off, uint64_t val, unsigned size) {
    (void)off, (void)val, (void)size;
    ((HvMachine *)opaque)->percpu[0].irq_line = 0;
}

static void check(const char *prog, const char *what, uint64_t got, uint64_t want) {
    checks++;
    if (got != want) {
        printf("  %s: %s = %llx, expected %llx\n", prog, what, (unsigned long long)got, (unsigned long long)want);
        failures++;
    }
}

static int run(const TestProgram *p, HvCpu *cpu, uint64_t x9) {
    static HvCpu init;
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 5, (uint64_t)(uintptr_t)stack + 32768);
    init.x[9] = x9;
    init.x[19] = ACK_PA;
    int before = failures;
    if (run_jit(&m, p, &init, cpu, NULL)) failures++;
    return failures != before;
}

#define ADDR(sym) ((uint64_t)(uintptr_t)(sym))

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    hv_machine_init(&m, 4 << 20);
    stack = aligned_alloc(16384, 65536);
    hv_machine_add_ram(&m, ADDR(exc_programs_begin), exc_programs_finish - exc_programs_begin,
                       (void *)exc_programs_begin, 1);
    hv_machine_add_ram(&m, ADDR(stack), 65536, stack, 0);
    hv_machine_add_mmio(&m, ACK_PA, 0x1000, &m, NULL, ack_write, "irq ack");
    m.trace = getenv("HV_TRACE") != NULL;
    static HvCpu c;

    static const TestProgram svc = TEST_PROGRAM(p_svc);
    if (!run(&svc, &c, 0)) {
        check("svc", "ESR", c.x[1], 0x56000042);
        check("svc", "ELR", c.x[2], c.x[6]);
        check("svc", "SPSR", c.x[3], 0x800003c5);
        check("svc", "NZCV after ERET", c.x[4], 0x80000000);
        check("svc", "vector", c.x[7], 0x200);
        check("svc", "count", c.x[24], 1);
    }

    static const TestProgram bu = TEST_PROGRAM(p_brk_undef);
    if (!run(&bu, &c, 0)) {
        check("brk", "ESR", c.x[1], 0xf2000007);
        check("brk", "ELR", c.x[2], c.x[3]);
        check("udf", "ESR", c.x[4], 0x02000000);
        check("udf", "ELR", c.x[5], c.x[6]);
    }

    static const TestProgram da = TEST_PROGRAM(p_dabt);
    if (!run(&da, &c, 0)) {
        check("dabt", "load ESR", c.x[1], 0x96000010);
        check("dabt", "load FAR", c.x[2], 0x10000);
        check("dabt", "ELR", c.x[3], c.x[4]);
        check("dabt", "store ESR (WnR)", c.x[5], 0x96000050);
        check("dabt", "store FAR", c.x[6], 0x10010);
        check("dabt", "no writeback on a fault", c.x[10], 0x10000);
    }

    static const TestProgram el0 = TEST_PROGRAM(p_el0);
    uint64_t sp0 = ADDR(stack) + 8192;
    uint64_t sp1 = ADDR(stack) + 32768;
    if (!run(&el0, &c, sp0)) {
        check("el0", "SP at EL0", c.x[10], sp0);
        check("el0", "SVC vector (lower EL)", c.x[13], 0x400);
        check("el0", "MRS SCTLR_EL1 at EL0: ESR", c.x[14], 0x02000000);
        check("el0", "MRS SCTLR_EL1 at EL0: vector", c.x[15], 0x400);
        check("el0", "TPIDR_EL0 write/read", c.x[18], 0x55);
        check("el0", "SM3 and SM4 absent from ISAR0", (c.x[8] >> 36) & 0xff, 0);
        check("el0", "SM3 probe: undefined instruction", c.x[20], 0x02000000);
        check("el0", "SM3 probe: faulting PC", c.x[22], c.x[11]);
        check("el0", "SM3 probe: lower EL vector", c.x[25], 0x400);
        check("el0", "still at EL0", c.el, 0);
        check("el0", "SP_EL1 banked", c.sp_el1, sp1);
        check("el0", "exceptions", c.x[24], 3);
    }

    static const TestProgram sr = TEST_PROGRAM(p_sysregs);
    static HvCpu seeded;
    seed_cpu(&seeded, 5, 0);
    if (!run(&sr, &c, 0)) {
        check("sysregs", "TPIDR_EL1", c.x[2], seeded.x[1]);
        check("sysregs", "CurrentEL", c.x[3], 4);
        check("sysregs", "DAIF after set", c.x[4], 0x3c0);
        check("sysregs", "DAIF after clr", c.x[5], 0x300);
        check("sysregs", "NZCV", c.x[7], 0x60000000);
        check("sysregs", "CNTVCT advances", c.x[9] > c.x[8], 1);
        check("sysregs", "CNTFRQ", c.x[10], 24000000);
        check("sysregs", "16K granule advertised", (c.x[11] >> 20) & 0xf, 1);
        check("sysregs", "SP_EL0 via SPSel", c.x[12], 0);
        check("sysregs", "SP_EL1 via SPSel", c.x[13], sp1);
        check("sysregs", "MIDR implementer", c.x[14] >> 24, 0x61);
        check("sysregs", "FPCR", c.x[17], 1u << 24);
        check("sysregs", "VBAR", c.x[18], c.vbar_el1);
        check("sysregs", "CNTV_CVAL", c.x[21], 0x123);
        check("sysregs", "CNTV_CTL ISTATUS", c.x[23], 5);
    }
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    check("host", "mach_absolute_time is 24 MHz (timebase 125/3)", (uint64_t)tb.numer * 1000 + tb.denom, 125003);

    static const TestProgram sf = TEST_PROGRAM(p_sysreg_fast);
    m.stats_interval = 1000000;
    HvStats st;
    hv_stats_total(&m, &st);
    uint64_t mrs0 = st.helper[HV_OP_MRS], msr0 = st.helper[HV_OP_MSR];
    uint64_t f2 = m.stats.flush_why[2], f3 = m.stats.flush_why[3];
    if (!run(&sf, &c, 0)) {
        m.stats_interval = 0;
        check("sysreg_fast", "UAO #1", c.x[1], 1u << 23);
        check("sysreg_fast", "UAO #0", c.x[2], 0);
        check("sysreg_fast", "UAO reg", c.x[3], 1u << 23);
        check("sysreg_fast", "CONTEXTIDR_EL1", c.x[4], 0x1234);
        check("sysreg_fast", "ACTLR_EL1", c.x[5], 0x5678);
        check("sysreg_fast", "AMAIR_EL1", c.x[6], 0x9abc);
        check("sysreg_fast", "MDSCR_EL1", c.x[7], 0xdef0);
        check("sysreg_fast", "VBAR_EL1 mask", c.x[9], c.x[8]);
        check("sysreg_fast", "CNTKCTL_EL1", c.x[10], 3);
        check("sysreg_fast", "el0_cnt mirrored", c.el0_cnt, 3);
        check("sysreg_fast", "DCZID_EL0", c.x[11], 4);
        check("sysreg_fast", "OSLSR_EL1", c.x[12], 8);
        check("sysreg_fast", "PAuth key read", c.x[13], 0);
        check("sysreg_fast", "PMU read", c.x[14], 0);
        check("sysreg_fast", "impdef read", c.x[15], 0);
        check("sysreg_fast", "SCTLR PAC inline bits", c.x[18], (c.x[17] | (1ull << 31) | 0x180) & ~0x20ull);
        check("sysreg_fast", "NZCV preserved", c.x[19], 0xa0000000);
        check("sysreg_fast", "SCTLR WXN slow", c.x[20], c.x[18] | (1ull << 19));
        check("sysreg_fast", "TTBR1 changed slow", c.x[21], c.x[16] ^ 0x1000);
        hv_stats_total(&m, &st);
        check("sysreg_fast", "0 MRS traps", st.helper[HV_OP_MRS] - mrs0, 0);
        check("sysreg_fast", "only 2 slow MSR traps (WXN + TTBR1)", st.helper[HV_OP_MSR] - msr0, 2);
        check("sysreg_fast", "SCTLR WXN TLB flush", m.stats.flush_why[2] - f2, 1);
        check("sysreg_fast", "TTBR1 changed TLB flush", m.stats.flush_why[3] - f3, 1);
    }
    m.stats_interval = 0;

    static const TestProgram se = TEST_PROGRAM(p_sysreg_el0);
    if (!run(&se, &c, 0)) {
        check("sysreg_el0", "CNTFRQ EL1", c.x[0], 24000000);
        check("sysreg_el0", "DCZID EL0", c.x[1], 4);
        check("sysreg_el0", "CNTFRQ EL0", c.x[2], 24000000);
        check("sysreg_el0", "2 UNDEF traps (PAuth+UAO)", c.x[24], 2);
        check("sysreg_el0", "last ESR UNDEF", c.x[20], 0x02000000);
        check("sysreg_el0", "vector lower EL", c.x[25], 0x400);
    }

    static const TestProgram irq = TEST_PROGRAM(p_irq);
    m.percpu[0].irq_line = 1;
    if (!run(&irq, &c, 0)) {
        check("irq", "masked IRQ not taken across WFI", c.x[1], 0);
        check("irq", "taken after DAIFClr", c.x[2], 1);
        check("irq", "vector", c.x[3], 0x280);
        check("irq", "ELR = next instruction", c.x[4], c.x[5]);
        check("irq", "line acknowledged", m.percpu[0].irq_line, 0);
    }
    m.percpu[0].irq_line = 0;

    static const TestProgram fp = TEST_PROGRAM(p_fptrap);
    if (!run(&fp, &c, 0)) {
        check("fptrap", "ESR", c.x[1], 0x1fe00000);
        check("fptrap", "one trap", c.x[2], 1);
        double d1, d2, d0;
        memcpy(&d1, &seeded.v[1], 8);
        memcpy(&d2, &seeded.v[2], 8);
        d0 = d1 + d2;
        uint64_t want;
        memcpy(&want, &d0, 8);
        check("fptrap", "FADD retried", c.x[3], want);
    }

    static const TestProgram ps = TEST_PROGRAM(p_psci);
    if (!run(&ps, &c, 0)) {
        check("psci", "PSCI_VERSION", c.x[3], 0x10000);
        check("psci", "PSCI_FEATURES(CPU_ON)", c.x[2], 0);
        check("psci", "PSCI_FEATURES(SYSTEM_SUSPEND 64)", c.x[4], 0);
        check("psci", "PSCI_FEATURES(SYSTEM_SUSPEND 32)", c.x[5], 0);
        check("psci", "PSCI_FEATURES(NODE_HW_STATE)", c.x[6], 0);
        check("psci", "PSCI_FEATURES(unknown)", c.x[7], ~0ull);
    }
    static const TestProgram sp = TEST_PROGRAM(p_suspend);
    if (!run(&sp, &c, 0)) {
        check("suspend", "halt reason", c.halted, HV_HALT_SLEEP);
        check("suspend", "wake entry", c.sleep_entry, 0x12345678);
        /* The host requested a save as CPU 0 entered the suspend HVC. Only a wake-vector restart is safe. */
        c.halted = HV_HALT_SAVE;
        c.x[0] = 0xc400000e;
        c.x[1] = 0x12340000;
        hv_exception_insn(&c, 0xd4000002, c.pc);
        check("suspend", "sleep wins over concurrent save", c.halted, HV_HALT_SLEEP);
        check("suspend", "wake entry retained", c.sleep_entry, 0x12340000);
    }

    /* A wake's held time asleep: the first CPU_ON steps every CPU's counter forward once (issue #47, 13.x). */
    {
        static HvCpu sec;
        c.halted = HV_HALT_NONE;
        c.mpidr = 0x80000000;
        hv_cpu_reset_index(&sec, &m, 1);
        sec.mpidr = 0x80000001;
        sec.off = sec.parked_off = 1;
        uint64_t before = m.cntvoff;
        c.cntvoff = m.cntvoff;
        hv_psci_hold_counter_jump(30 * 24000000ull);
        c.x[0] = 0xc4000003, c.x[1] = 0x80000001, c.x[2] = 0x1000, c.x[3] = 7;
        hv_exception_insn(&c, 0xd4000002, c.pc);
        check("held jump", "CPU_ON succeeded", c.x[0], 0);
        check("held jump", "machine counter 30 s later", before - m.cntvoff, 30 * 24000000ull);
        check("held jump", "calling CPU stepped too", c.cntvoff, m.cntvoff);
        check("held jump", "started CPU starts from it", sec.cntvoff, m.cntvoff);
        check("held jump", "started CPU entry and context", sec.pc == 0x1000 && sec.x[0] == 7, 1);
        sec.off = sec.parked_off = 1;
        c.x[0] = 0xc4000003, c.x[1] = 0x80000001, c.x[2] = 0x1000, c.x[3] = 7;
        hv_exception_insn(&c, 0xd4000002, c.pc);
        check("held jump", "second CPU_ON steps nothing", before - m.cntvoff, 30 * 24000000ull);
        check("held jump", "nothing left held", hv_psci_take_held_jump(), 0);
        hv_psci_hold_counter_jump(5);
        check("held jump", "take returns and drops", hv_psci_take_held_jump() + hv_psci_take_held_jump(), 5);
        m.cntvoff = before;
        c.cntvoff = before;
    }

    /* Self-modifying code runs from a writable copy. */
    const TestProgram *smc_progs[2];
    static const TestProgram smc1 = TEST_PROGRAM(p_smc), smc2 = TEST_PROGRAM(p_smc_nomaint);
    smc_progs[0] = &smc1;
    smc_progs[1] = &smc2;
    uint8_t *code = aligned_alloc(16384, 16384);
    hv_machine_add_ram(&m, ADDR(code), 16384, code, 0);
    for (int i = 0; i < 2; i++) {
        const TestProgram *p = smc_progs[i];
        size_t len = (const char *)p->end - (const char *)p->start + 4;
        memcpy(code, p->start, len);
        TestProgram copy = {p->name, NULL, code, code + ((const char *)p->end - (const char *)p->start)};
        if (!run(&copy, &c, 0)) check(p->name, "1 then 2 after patching", c.x[1], 3);
    }

    /* A fault report must describe the CPU that took the exception. */
    static HvCpu second;
    uint64_t recent0 = m.percpu[0].nrecent;
    uint32_t changes0 = m.percpu[0].nelchg;
    hv_cpu_reset_index(&second, &m, 1);
    second.pc = ADDR(p_svc);
    m.stop_pc = ADDR(p_svc_end);
    check("cpu history", "second CPU reached the stop PC", hv_run(&second), HV_EXIT_HALT);
    check("cpu history", "first CPU's block history", m.percpu[0].nrecent, recent0);
    check("cpu history", "first CPU's exception history", m.percpu[0].nelchg, changes0);
    check("cpu history", "second CPU recorded blocks", m.percpu[1].nrecent > 0, 1);
    check("cpu history", "second CPU recorded SVC and ERET", m.percpu[1].nelchg, 2);
    check("cpu history", "SVC return address", m.percpu[1].elchg[0].from, second.x[6]);
    check("cpu history", "ERET destination", m.percpu[1].elchg[1].to, second.x[6]);

    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}

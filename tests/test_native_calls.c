/* Exercise the post-recognition helper with real stage-1 tables. */
#include <Accelerate/Accelerate.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "dispatch.h"
#include "mmu.h"
#include "native_calls.h"
#include "translate.h"

enum { PAGE = 16384, SIZE = 2 * PAGE - 64, CODE = 2, LENGTH = 3, SRC = 4, DST = 8, IN_OFF = 97, OUT_OFF = 113 };
#define BASE 0x80000000ull
#define VA(i) (0x180000000ull + (i) * PAGE)
#define PA(i) (BASE + (i) * PAGE)
#define ENTRY (VA(CODE) + 0x34dc)
#define RW (3ull | (1 << 10) | (1 << 6) | (1ull << 54))
#define RX (3ull | (1 << 10) | (3 << 6))

static HvMachine machine;
static HvCpu cpu;
static _Alignas(PAGE) Bytef ram[16][PAGE];
static uint64_t *leaf = (uint64_t *)ram[1];
static Bytef plain[SIZE], encoded[SIZE + 100];
static uLong source_len = sizeof encoded;
static int scenario, calls;
enum { NORMAL, REMAP, MUTATE, INTERRUPT, PROTECT, CHANGE_LENGTH, MOVE_CODE };

/* Called instead of host uncompress by the test object only. Deterministically
   exercise the interval between snapshot and commit, including a remote TLBI. */
int test_uncompress(Bytef *dst, uLongf *len, const Bytef *src, uLong n) {
    calls++;
    assert(!(cpu.pc_state->walk_seq & 1));
    int rc = uncompress(dst, len, src, n);
    switch (scenario) {
    case REMAP:
        leaf[DST + 1] = PA(14) | RW;
        assert(hv_tlbi_drop_remote_va(&cpu, VA(DST + 1), 0) == 1);
        break;
    case MUTATE: ram[6][IN_OFF] ^= 1; break;
    case INTERRUPT: cpu.exit_req = 1; break;
    case PROTECT: leaf[DST] |= 1 << 7; break;
    case CHANGE_LENGTH: ram[LENGTH][0] ^= 1; break;
    case MOVE_CODE: leaf[CODE] = PA(15) | RX; break;
    }
    /* A host library may change the live floating-point environment. */
    __asm__ volatile("msr fpcr, xzr\nmsr fpsr, xzr");
    return rc;
}

static void reset(void) {
    scenario = NORMAL;
    cpu.exit_req = 0;
    cpu.el = 0;
    cpu.pc = ENTRY;
    cpu.x[0] = VA(DST) + OUT_OFF;
    cpu.x[1] = VA(LENGTH);
    cpu.x[2] = VA(SRC) + IN_OFF;
    cpu.x[3] = source_len;
    cpu.x[30] = VA(12);
    cpu.nzcv = 0xb0000000;
    cpu.sctlr_el1 = 1;
    cpu.tcr_el1 = 28 | (2u << 14);
    cpu.mair_el1 = 0xff;
    cpu.cpacr_el1 = 3u << 20;
    cpu.ttbr0_el1 = BASE;
    ((uint64_t *)ram[0])[(VA(0) >> 25) & 2047] = PA(1) | 3;
    leaf[CODE] = PA(CODE) | RX;
    leaf[LENGTH] = PA(LENGTH) | RW;
    uLong cap = SIZE + 7;
    memcpy(ram[LENGTH], &cap, sizeof cap);
    /* Unaligned buffers, with adjacent virtual pages in reverse PA order. */
    memset(&ram[DST], 0x5a, sizeof ram - DST * PAGE);
    for (int i = 0; i < 3; i++) {
        leaf[SRC + i] = PA(6 - i) | RW;
        leaf[DST + i] = PA(10 - i) | RW;
    }
    for (size_t i = 0; i < source_len; i++)
        ram[6 - (i + IN_OFF) / PAGE][(i + IN_OFF) % PAGE] = encoded[i];
}

static int invoke(void) {
    cpu.fpcr = 1 << 22;
    cpu.fpsr = 1 << 4;
    hv_fp_enter(&cpu);
    int ok = hv_native_call(&cpu, ENTRY, PA(CODE) >> 14);
    hv_fp_leave(&cpu);
    assert(cpu.fpcr == (1 << 22) && cpu.fpsr == (1 << 4));
    cpu.fpcr = cpu.fpsr = 0;
    hv_fp_enter(&cpu);
    assert(cpu.nzcv == 0xb0000000 && !(cpu.pc_state->walk_seq & 1));
    return ok;
}

static void reject(void) {
    uint64_t regs[31], cap;
    memcpy(regs, cpu.x, sizeof regs);
    memcpy(&cap, ram[LENGTH], sizeof cap);
    assert(!invoke());
    assert(cpu.pc == ENTRY && !memcmp(regs, cpu.x, sizeof regs));
    if (scenario == CHANGE_LENGTH) cap ^= 1;
    assert(!memcmp(&cap, ram[LENGTH], sizeof cap));
    for (int i = DST; i < 16; i++)
        for (int j = 0; j < PAGE; j++) assert(ram[i][j] == 0x5a);
    reset();
}

static void check_profile(void) {
    reset();
    cpu.pc = VA(CODE) + 0x8b8;
    cpu.x[0] = 1; /* An opaque converter must never be dereferenced. */
    cpu.x[1] = VA(LENGTH) + PAGE - 16;
    cpu.x[2] = VA(DST);
    cpu.x[3] = 0;
    cpu.x[4] = kvImageDoNotTile;
    uint64_t plane[] = {VA(48), 1, 512, 2048}; /* No pixel mapping. */
    memcpy(ram[LENGTH] + PAGE - 16, plane, 16);
    memcpy(ram[6], plane + 2, 16);
    memcpy(ram[10], plane, sizeof plane);
    HvVImageStats *s = &hv_cpu_stats(&cpu)->vimage[0];
    assert(!hv_knob[HV_K_PROFILE_VIMAGE]);
    hv_vimage_observe(&cpu, cpu.pc, PA(CODE) >> 14, HV_OP_VIMAGE_PROFILE);
    assert(!s->calls && !hv_knob_set(&machine, "HV_VIMAGE_MARK", 0));
    hv_knob[HV_K_PROFILE_VIMAGE] = 1;
    uint32_t *insn = (uint32_t *)(ram[CODE] + 0x8b8);
    insn[0] = 0xd503237f;
    insn[1] = 0xa9ba6ffc;
    HvBlock b = {.va = cpu.pc, .pa = PA(CODE) + 0x8b8};
    assert(!hv_native_entry(&machine, &b, insn, 2)); /* Wrong page digest. */
    uint32_t page = PA(CODE) >> 14;
    hv_vimage_observe(&cpu, cpu.pc, page + 1, HV_OP_VIMAGE_PROFILE);
    assert(!s->calls);
    uint64_t regs[31];
    memcpy(regs, cpu.x, sizeof regs);
    cpu.fpcr = 1 << 22;
    cpu.fpsr = 1 << 4;
    hv_fp_enter(&cpu);
    hv_vimage_observe(&cpu, cpu.pc, page, HV_OP_VIMAGE_PROFILE);
    hv_fp_leave(&cpu);
    assert(cpu.fpcr == (1 << 22) && cpu.fpsr == (1 << 4));
    hv_fp_enter(&cpu);
    assert(cpu.pc == b.va && !memcmp(regs, cpu.x, sizeof regs) && cpu.nzcv == 0xb0000000);
    assert(s->calls == 1 && s->rows == 1 && s->in_place == 1 && s->tiny == 1);
    assert(!memcmp(ram[10], plane, sizeof plane));
    cpu.x[2] = cpu.x[1]; /* Aliased descriptors straddling noncontiguous pages. */
    cpu.x[3] = 1;
    for (unsigned i = 0; i < 2; i++) {
        uint64_t h = 32 + i;
        memcpy(ram[LENGTH] + PAGE - 8, &h, sizeof h);
        hv_vimage_observe(&cpu, cpu.pc, page, HV_OP_VIMAGE_PROFILE);
    }
    assert(s->medium == 1 && s->large == 1 && s->scratch == 2 && s->pixels == 512 * 66);
    memset(ram[6], 0xff, 8);
    hv_vimage_observe(&cpu, cpu.pc, page, HV_OP_VIMAGE_PROFILE); /* Malformed dimensions. */
    leaf[SRC] = 0;
    hv_vimage_observe(&cpu, cpu.pc, page, HV_OP_VIMAGE_PROFILE);
    cpu.x[4] |= kvImageGetTempBufferSize;
    hv_vimage_observe(&cpu, cpu.pc, page, HV_OP_VIMAGE_PROFILE); /* A query needs no descriptor read. */
    assert(s->unreadable == 2 && s->queries == 1 && s->calls == 6);
    assert(hv_cpu_stats(&cpu)->vimage_unknown == 6 && !hv_cpu_stats(&cpu)->vimage[1].calls);
    assert(!(cpu.pc_state->walk_seq & 1));
    int flush = machine.flush_pending;
    assert(hv_knob_set(&machine, "HV_VIMAGE_MARK", 42) && machine.flush_pending == flush);
}

static void check_rows(void) {
    reset();
    uint32_t page = PA(CODE) >> 14;
    cpu.x[0] = 1;
    cpu.x[1] = VA(SRC);
    cpu.x[2] = VA(DST);
    cpu.x[4] = kvImageDoNotTile;
    HvVImageStats *s = &hv_cpu_stats(&cpu)->vimage[0];
    uint64_t a[] = {VA(22), 1, 1536, 4608}, b[] = {VA(48), 1, 1536, 6144};
    for (int i = 0; i < 16; i++) {
        memcpy(ram[6], a, sizeof a);
        memcpy(ram[10], b, sizeof b);
        hv_vimage_observe(&cpu, cpu.pc, page, HV_OP_VIMAGE_PROFILE);
        a[0] += a[3];
        b[0] += b[3];
    }
    assert(s->wide == 16 && s->repeat == 15 && s->both_next == 15 && s->strips16 == 1);
    /* A size query in between does not make the next row independent. */
    cpu.x[4] |= kvImageGetTempBufferSize;
    hv_vimage_observe(&cpu, cpu.pc, page, HV_OP_VIMAGE_PROFILE);
    cpu.x[4] = kvImageDoNotTile;
    hv_vimage_observe(&cpu, cpu.pc, page, HV_OP_VIMAGE_PROFILE);
    assert(s->same_src == 1 && s->same_dst == 1 && cpu.pc_state->vimage.run == 1);
    memcpy(ram[10], b, sizeof b);
    hv_vimage_observe(&cpu, cpu.pc, page, HV_OP_VIMAGE_PROFILE);
    assert(s->same_src == 2 && s->next_dst == 16 && s->next_src == 15);
    /* Thread, caller, handle, flags, markers, mapping failures and factories
       must each break a sequence, even with identical pixel addresses. */
    cpu.tpidr_el1++;
    hv_vimage_observe(&cpu, cpu.pc, page, HV_OP_VIMAGE_PROFILE);
    cpu.x[30] += 4;
    hv_vimage_observe(&cpu, cpu.pc, page, HV_OP_VIMAGE_PROFILE);
    cpu.x[0]++;
    hv_vimage_observe(&cpu, cpu.pc, page, HV_OP_VIMAGE_PROFILE);
    cpu.x[4] = 0;
    hv_vimage_observe(&cpu, cpu.pc, page, HV_OP_VIMAGE_PROFILE);
    hv_vimage_mark(&machine, 43);
    hv_vimage_observe(&cpu, cpu.pc, page, HV_OP_VIMAGE_PROFILE);
    hv_vimage_observe(&cpu, cpu.pc, page + 1, HV_OP_VIMAGE_PROFILE);
    hv_vimage_observe(&cpu, cpu.pc, page, HV_OP_VIMAGE_PROFILE);
    assert(s->wide == 24 && s->repeat == 17);
    cpu.ttbr0_el1 ^= 1ull << 48; /* Same translations, different ASID. */
    hv_vimage_observe(&cpu, cpu.pc, page, HV_OP_VIMAGE_PROFILE);
    assert(s->repeat == 17);
    a[0] -= 2 * a[3];
    b[0] -= b[3];
    memcpy(ram[6], a, sizeof a);
    memcpy(ram[10], b, sizeof b);
    hv_vimage_observe(&cpu, cpu.pc, page, HV_OP_VIMAGE_PROFILE);
    assert(s->repeat == 18 && s->both_prev == 1 && s->strips16 == 1);
    assert(hv_knob_set(&machine, "HV_PROFILE_VIMAGE", 0));
    assert(hv_knob_set(&machine, "HV_PROFILE_VIMAGE", 1));
    hv_vimage_observe(&cpu, cpu.pc, page, HV_OP_VIMAGE_PROFILE);
    assert(s->repeat == 18);

    vImage_CGImageFormat f = {8, 24, NULL, 0, 0, NULL, 0};
    memcpy(ram[LENGTH] + PAGE - 16, &f, 16);
    memcpy(ram[6], (uint8_t *)&f + 16, sizeof f - 16);
    cpu.x[1] = VA(LENGTH) + PAGE - 16;
    f.bitsPerPixel = 32;
    memcpy(ram[10], &f, sizeof f);
    hv_vimage_observe(&cpu, cpu.pc, page, HV_OP_VIMAGE_INFO);
    assert(!cpu.pc_state->vimage.run && s->infos == 1 && !s->bad_format);
    cpu.x[0] = cpu.x[1];
    cpu.x[1] = cpu.x[2];
    hv_vimage_observe(&cpu, cpu.pc, page, HV_OP_VIMAGE_FORMAT);
    assert(s->formats == 1 && !s->bad_format);
    leaf[SRC] = 0;
    hv_vimage_observe(&cpu, cpu.pc, page, HV_OP_VIMAGE_FORMAT);
    assert(s->formats == 2 && s->bad_format == 1 && !memcmp(ram[10], &f, sizeof f));
}

static int sample_birth(struct HvVfsTable *t, uint64_t id, uint64_t ino, uint64_t stamp[2]) {
    assert(!t && !(cpu.pc_state->walk_seq & 1));
    if (id != 23 || ino != 37) return 0;
    if (scenario == REMAP) ((uint64_t *)ram[LENGTH])[12]++; /* no longer this file */
    stamp[0] = 1620277689;
    stamp[1] = 123456789;
    return 1;
}

/* Run the driver's attribute dispatch in EL1 with a date that straddles
   two pages. Match only the known sequence and never modify guest code. */
static void check_shared_date(int match, int requested, int writable, int change) {
    static const uint32_t dispatch[] = {
        0xf94006a8, 0x37500368, 0x370003e8, 0x37080488, 0x37100528,
        0x371805c8, 0x37200668, 0x37280708, 0x374807a8, 0x37380848,
        0x374008e8, 0x37680988, 0x37700a68, 0x37780b48, 0x368800c8,
        0xf9403268, 0xf9005aa8
    };
    const uint64_t kernel = 0xfffffff000000000ull;
    const uint64_t rw = 3 | (1 << 10) | (1ull << 53);
    reset();
    cpu.el = 1;
    cpu.ttbr1_el1 = BASE;
    cpu.tcr_el1 |= 28u << 16 | 1u << 30;
    cpu.pc = kernel + CODE * PAGE;
    ((uint64_t *)ram[0])[0] = PA(1) | 3;
    leaf[CODE] = PA(CODE) | 3 | (1 << 10) | (2 << 6);
    leaf[LENGTH] = PA(LENGTH) | rw;
    leaf[DST] = PA(DST) | rw;
    leaf[DST + 1] = PA(DST + 1) | rw | (writable ? 0 : 1 << 7);
    uint32_t *insn = (uint32_t *)ram[CODE];
    memcpy(insn, dispatch, sizeof dispatch);
    if (!match) insn[16] ^= 1;
    cpu.x[19] = kernel + LENGTH * PAGE;
    cpu.x[21] = kernel + (DST + 1) * PAGE - 0x68;
    uint64_t *node = (uint64_t *)ram[LENGTH];
    node[1] = 23, node[12] = 37;
    uint64_t *attr = (uint64_t *)(ram[DST] + PAGE - 0x68);
    uint64_t *nsec = (uint64_t *)ram[DST + 1];
    attr[0] = 7, attr[1] = requested ? 1 << 12 : 0, attr[12] = 42, *nsec = 43;
    machine.shared_birthtime = sample_birth;
    scenario = change;
    machine.stop_pc = cpu.pc + 0x50;
    assert(hv_run(&cpu) == HV_EXIT_HALT && cpu.pc == machine.stop_pc);
    int ok = match && requested && writable;
    int supplied = ok && change == NORMAL;
    assert(attr[0] == (supplied ? 0x1007 : 7) && attr[1] == cpu.x[8]);
    assert(attr[12] == (supplied ? 1620277689 : 42) && *nsec == (supplied ? 123456789 : 43));
    assert(insn[0] == dispatch[0]);

    /* A creation-only write must reach SETATTR even with no other
       attributes pending. Preserve the request's file handle and IDs. */
    static const uint32_t setter[] = {
        0x37400108, 0x37200208, 0x37680388, 0x377004a8, 0x377805a8,
        0x35000697, 0x52800014, 0x14000048, 0x110006f7, 0x321e02b5,
        0xb9404ac9, 0xb90073f5, 0xb900c3e9, 0xf94002c9, 0xb2780129, 0xf90002c9
    };
    cpu.pc = kernel + CODE * PAGE + 0x200;
    memcpy(ram[CODE] + 0x200, setter, sizeof setter);
    if (!match) insn[0x200 / 4 + 15] ^= 1;
    cpu.x[22] = cpu.x[21];
    cpu.x[21] = 64; /* FATTR_FH */
    cpu.x[23] = 0;
    attr[0] = 7, attr[12] = 0x100000035, *nsec = 456;
    cpu.sp_el0 = cpu.sp = kernel + (DST + 1) * PAGE + 0x100;
    uint32_t *req = (uint32_t *)(ram[DST + 1] + 0x170);
    memset(req, 0, 88);
    req[0] = 64, req[2] = 16, req[19] = 501, req[20] = 20;
    machine.stop_pc = cpu.pc + 0xe4;
    machine.stop_pc2 = cpu.pc + 0x18;
    assert(hv_run(&cpu) == HV_EXIT_HALT && cpu.pc == (ok ? machine.stop_pc : machine.stop_pc2));
    assert(attr[0] == (ok ? 0x1007 : 7) && cpu.x[23] == (unsigned)ok);
    assert(req[0] == (ok ? HV_FATTR_BIRTHTIME | 64 : 64) && req[0] == cpu.x[21]);
    assert(req[1] == (ok ? 53 : 0) && req[18] == (unsigned)ok && req[21] == (ok ? 456 : 0));
    assert(req[2] == 16 && req[19] == 501 && req[20] == 20);
    machine.stop_pc = machine.stop_pc2 = ~0ull;
    machine.shared_birthtime = NULL;
}

/* The interval macOS's display timers step by: the one asked for, not the aligned one, which can be left at 0. */
static uint64_t timer_interval(int on, uint32_t last) {
    static const uint32_t next[] = {0xf9406e96, 0xeb1502e8, 0x540009a4, 0xeb16011f, 0x5400096c, 0xf9407688, 0xd342fd08,
                                    0xcb0802a1, 0xf9407a88, 0xa90123ff, 0xf90013f6, 0x910043e0};
    enum { AT = 0xaec, WORDS = sizeof next / 4 };
    uint32_t *insn = (uint32_t *)(ram[CODE] + AT);
    reset();
    memcpy(insn, next, sizeof next);
    insn[WORDS] = last;
    leaf[LENGTH] = PA(LENGTH) | RW;
    uint64_t *timer = (uint64_t *)ram[LENGTH];
    memset(timer, 0, 0x100);
    timer[0xd0 / 8] = 400000;
    cpu.pc = VA(CODE) + AT - 4; /* the sequence starts inside the block, as it can in macOS */
    insn[-1] = 0xd503201f;
    cpu.x[20] = VA(LENGTH);
    cpu.x[21] = 1000000, cpu.x[23] = 1000100;
    cpu.sp_el0 = cpu.sp = VA(LENGTH) + 0x1000;
    assert(hv_knob_set(&machine, "HV_DISPLAY_TIMER", on)); /* also drops the last case's code */
    machine.stop_pc = VA(CODE) + AT + 4 * (WORDS + 1);
    machine.stop_pc2 = VA(CODE) + AT + 4 * 4 + 0x12c; /* late by more than an interval of 0 */
    assert(hv_run(&cpu) == HV_EXIT_HALT);
    assert(cpu.pc == (cpu.x[22] ? machine.stop_pc : machine.stop_pc2));
    assert(insn[0] == next[0]); /* the guest's own code is untouched */
    machine.stop_pc = machine.stop_pc2 = ~0ull;
    return cpu.x[22];
}

/* When the display last refreshed, as WindowServer asks at time now. Refreshes come every 400 and told is the last one the
   display told it about; it never says when a frame was shown. */
static uint64_t told_refresh;
static uint64_t last_refresh(int on, uint64_t now, uint32_t running, uint32_t last) {
    static const uint32_t code[] = {0xf941da80, 0x8b150008, 0xeb13011f, 0x540000a9, 0xf9402e88, 0x528d5e09, 0xb8696908, 0x35000208,
                                    0xf94007e8, 0xb40001c8, 0xcb130109, 0xeb08026a, 0x9a898149, 0x9ad5092a, 0x9b15a549,
                                    0xb40000e9, 0xcb09026a, 0xcb15026b, 0x8b090169, 0xeb08027f};
    enum { AT = 0x29c, WORDS = sizeof code / 4 };
    uint32_t *insn = (uint32_t *)(ram[CODE] + AT);
    reset();
    memcpy(insn, code, sizeof code);
    insn[WORDS] = last;
    insn[WORDS + 1] = 0x14000002; /* b out */
    insn[WORDS + 2] = 0xaa1303e0; /* mov x0, x19: now */
    leaf[LENGTH] = PA(LENGTH) | RW;
    memset(ram[LENGTH], 0, PAGE);
    uint64_t *server = (uint64_t *)ram[LENGTH];
    server[0x3b0 / 8] = told_refresh;
    server[0x58 / 8] = VA(LENGTH) + 0x1000 - 0x6af0; /* the display, and whether it is refreshing */
    server[0x1000 / 8] = running;
    cpu.pc = VA(CODE) + AT;
    cpu.x[19] = now, cpu.x[20] = VA(LENGTH), cpu.x[21] = 400;
    cpu.sp_el0 = cpu.sp = VA(LENGTH) + 0x2000;
    assert(hv_knob_set(&machine, "HV_LAST_REFRESH", on));
    machine.stop_pc = VA(CODE) + AT + 4 * (WORDS + 3);
    assert(hv_run(&cpu) == HV_EXIT_HALT);
    assert(cpu.pc == machine.stop_pc);
    assert(!memcmp(insn, code, sizeof code)); /* the guest's own code is untouched */
    machine.stop_pc = ~0ull;
    told_refresh = server[0x3b0 / 8];
    return cpu.x[0];
}

int main(void) {
    /* A fresh VM honors the opt-out. Removing it restores the default. */
    assert(!unsetenv("HV_PROFILE_VIMAGE"));
    assert(!setenv("HV_VIMAGE_PROCS", "bench_daily,com.apple.WebKit", 1));
    assert(!setenv("HV_NATIVE_CALLS", "0", 1));
    assert(!hv_machine_init(&machine, 1 << 20));
    assert(hv_knob[HV_K_NATIVE_CALLS] == 0);
    hv_machine_free(&machine);
    assert(!unsetenv("HV_NATIVE_CALLS"));
    assert(!hv_machine_init(&machine, 1 << 20));
    assert(hv_knob[HV_K_NATIVE_CALLS] == 1);
    assert(!strcmp(machine.vimage_procs[0], "bench_daily") && !strcmp(machine.vimage_procs[1], "com.apple.WebKit"));
    assert(!machine.vimage_procs[2][0]);
    assert(!hv_machine_add_ram(&machine, BASE, sizeof ram, ram, 0));
    hv_cpu_reset(&cpu, &machine);
    uint32_t state = 42;
    for (size_t i = 0; i < SIZE; i++) {
        state = state * 1664525u + 1013904223u;
        plain[i] = state >> 24;
    }
    assert(compress2(encoded, &source_len, plain, SIZE, 1) == Z_OK && source_len + IN_OFF > 2 * PAGE);
    reset();

    /* Same prologue and offset but the rest of the page is unrelated. */
    HvBlock b = {.va = ENTRY, .pa = PA(CODE) + 0x34dc};
    uint32_t *insn = (uint32_t *)(ram[CODE] + 0x34dc);
    insn[0] = 0xd503237f;
    insn[1] = 0xd10083ff;
    assert(!hv_native_entry(&machine, &b, insn, 2));
    assert(!hv_native_entry(&machine, &b, insn, 1));

    hv_knob[HV_K_NATIVE_CALLS] = 0;
    reject();
    hv_knob[HV_K_NATIVE_CALLS] = 1;
    cpu.el = 1; reject();
    cpu.cpacr_el1 = 0; reject();
    cpu.exit_req = 1; reject();
    cpu.tcr_el1 = 28; reject();
    cpu.x[30] |= 1; reject();
    cpu.x[1]++; reject();
    cpu.x[0] = 0; reject();
    cpu.x[1] = 0; reject();
    cpu.x[2] = 0; reject();
    cpu.x[2] = ~0ull - 10; reject();
    cpu.x[3] = 32769; reject();
    cpu.x[3] = 0; reject();
    cpu.x[0] = cpu.x[2]; reject();
    cpu.x[0] = cpu.x[1]; reject();
    leaf[DST] = leaf[SRC + 1]; reject();
    leaf[DST + 1] = leaf[DST]; reject();
    leaf[DST + 2] = 0; reject();
    leaf[DST + 1] |= 1 << 7; reject();
    leaf[DST + 1] &= ~(1ull << 54); reject(); /* executable output */
    leaf[SRC + 2] = 0; reject();
    leaf[SRC] &= ~(1ull << 6); reject(); /* kernel only */
    leaf[SRC] &= ~(1ull << 10); reject(); /* access flag fault */
    leaf[LENGTH] |= 1 << 7; reject();
    leaf[CODE] = PA(13) | RX; reject();
    leaf[SRC] |= 1 << 2; reject(); /* Device memory */
    leaf[DST] = PA(99) | RW; reject(); /* no RAM */
    machine.ram[0].readonly = 1; reject();
    machine.ram[0].readonly = 0;
    machine.ram[0].code_pages[DST] = 1; reject();
    machine.ram[0].code_pages[DST] = 0;
    ram[LENGTH][1] = 0x80; reject(); /* capacity over the limit */
    memset(ram[LENGTH], 0, sizeof(uLong)); reject();
    assert(!calls);

    ram[6][IN_OFF] ^= 1; reject();
    ram[LENGTH][1] = 0; reject();
    for (int i = REMAP; i <= MOVE_CODE; i++) {
        scenario = i;
        reject();
    }
    hv_mmu_bulk_begin(&cpu);
    assert(hv_tlbi_drop_remote_va(&cpu, VA(DST), 0) == 0);
    assert(hv_tlbi_drop_remote_range(&cpu, VA(SRC), 3, 0) == 0);
    hv_mmu_bulk_end(&cpu);
    assert(hv_tlbi_drop_remote_range(&cpu, VA(SRC), 3, 0) == 1);

    uint64_t regs[30];
    memcpy(regs, &cpu.x[1], sizeof regs);
    assert(invoke());
    assert(!memcmp(regs, &cpu.x[1], sizeof regs));
    assert(cpu.x[0] == Z_OK && cpu.pc == VA(12) && cpu.exit_reason == HV_EXIT_BRANCH);
    uLong len;
    memcpy(&len, ram[LENGTH], sizeof len);
    assert(len == SIZE);
    for (size_t i = 0; i < SIZE; i++)
        assert(ram[10 - (i + OUT_OFF) / PAGE][(i + OUT_OFF) % PAGE] == plain[i]);
    assert(ram[10][OUT_OFF - 1] == 0x5a && ram[8][SIZE + OUT_OFF - 2 * PAGE] == 0x5a);
    HvNativeStats s = hv_cpu_stats(&cpu)->native;
    assert(s.handled == 1 && s.bytes == SIZE && s.failed == 2 && s.interrupted == 2);
    assert(s.calls == s.handled + s.failed + s.unsupported + s.unmapped + s.interrupted);
    /* The next invocation must never reuse the previous destination. */
    reset();
    leaf[DST + 1] = PA(14) | RW;
    assert(invoke());
    assert(!memcmp(ram[14], plain + PAGE - OUT_OFF, PAGE));
    for (int i = 0; i < PAGE; i++) assert(ram[9][i] == 0x5a);
    check_profile();
    check_rows();
    assert(hv_knob[HV_K_DISPLAY_TIMER] == 1);
    assert(timer_interval(1, 0xd2800002) == 400000);
    assert(timer_interval(0, 0xd2800002) == 0);
    assert(timer_interval(1, 0xd2800022) == 0); /* one other instruction: not that function */
    assert(hv_knob[HV_K_LAST_REFRESH] == 1);
    enum { SELECT = 0x9a898140 }; /* csel x0, x10, x9, hi */
    for (int super = 0; super < 2; super++) { /* the changed instructions in several blocks, or in one */
        assert(hv_knob_set(&machine, "HV_SUPERBLOCKS", super));
        told_refresh = 1000;
        assert(last_refresh(0, 9990, 1, SELECT) == 1000 && told_refresh == 1000); /* macOS: overdue, however often it asks */
        assert(last_refresh(1, 9990, 1, 0x9a898141) == 1000); /* one other instruction: not that function */
        assert(last_refresh(1, 9990, 1, SELECT) == 9590 && told_refresh == 9990); /* due now ... */
        assert(last_refresh(1, 9995, 1, SELECT) == 9990); /* ... and then an interval later, refreshing or not */
        assert(last_refresh(1, 9996, 0, SELECT) == 9990 && told_refresh == 9990);
        assert(last_refresh(1, 10390, 1, SELECT) == 9990 && told_refresh == 10390);
        told_refresh = 0; /* no refresh yet */
        assert(last_refresh(1, 9990, 0, SELECT) == 0 && told_refresh == 0);
    }
    assert(hv_knob_set(&machine, "HV_SUPERBLOCKS", 0));
    check_shared_date(1, 1, 1, NORMAL);
    check_shared_date(1, 0, 1, NORMAL);
    check_shared_date(1, 1, 0, NORMAL);
    check_shared_date(1, 1, 1, REMAP);
    assert(hv_knob_set(&machine, "HV_SUPERBLOCKS", 1));
    check_shared_date(0, 1, 1, NORMAL);
    hv_machine_free(&machine);
    puts("native calls: ok");
    return 0;
}

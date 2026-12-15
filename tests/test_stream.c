#include "harness.h"
#include "mmu.h"
#include "translate.h"

#include <stdlib.h>

DECLARE_PROGRAM(indexed);
DECLARE_PROGRAM(indexed_offset);
DECLARE_PROGRAM(refill_scratch);
DECLARE_PROGRAM(refill);
DECLARE_PROGRAM(refill_casp);
extern const char refill_last[];
DECLARE_PROGRAM(brighten);
DECLARE_PROGRAM(pipe_copy);
DECLARE_PROGRAM(shuffle);
DECLARE_PROGRAM(narrow);
DECLARE_PROGRAM(convert);
DECLARE_PROGRAM(copy_vec);
DECLARE_PROGRAM(pre_copy);
DECLARE_PROGRAM(expose);
DECLARE_PROGRAM(variable);
DECLARE_PROGRAM(gather_color);
DECLARE_PROGRAM(gather_unsafe);
extern const char gather_last[];
extern const char stream_begin[], stream_finish[];

enum { PAGE = 1 << HV_TLB_PAGE_BITS, PAGES = 4 };
enum { IN = 0x40000000, OUT = IN + HV_TLB_SIZE * PAGE };
/* The native run sees a contiguous buffer. Give the guest exactly the same
   addresses, but back each page separately and in reverse order. */
static _Alignas(PAGE) uint8_t ref[PAGES * PAGE], ram[PAGES][PAGE], stack[PAGE];
static _Alignas(PAGE) uint8_t input[PAGE], output[PAGE];
static HvMachine m;
static HvCpu init, native, jit;

static void reset(void) {
    for (size_t i = 0; i < sizeof ref; i++) ref[i] = (i * 19 + (i >> 7)) ^ (i >> 11);
}

static void user(HvCpu *cpu) {
    cpu->el = 0;
}

/* Make sure the intended cases actually emitted a second path. */
static uint32_t words(const TestProgram *p, int enabled, uint32_t flags) {
    HvBlock b = {.va = (uintptr_t)p->start, .pa = (uintptr_t)p->start, .flags = flags};
    hv_knob[HV_K_STREAM_LOOPS] = enabled;
    if (hv_translate_emit(&m, &b, p->start, ((uintptr_t)p->end - b.va) / 4)) abort();
    uint32_t n = hv_translate_last_words();
    hv_translate_discard_slots(&m);
    return n;
}

static int ordinary_only(const TestProgram *p) {
    int bad = 0;
    m.slow_mem = 1;
    bad |= words(p, 0, 0) != words(p, 1, 0);
    m.slow_mem = 0;
    m.trace = 1;
    bad |= words(p, 0, 0) != words(p, 1, 0);
    m.trace = 0;
    m.chain = 0;
    bad |= words(p, 0, 0) != words(p, 1, 0);
    m.chain = 1;
    m.stop_pc = (uintptr_t)p->start;
    bad |= words(p, 0, 0) != words(p, 1, 0);
    m.stop_pc = ~0ull;
    if (bad) printf("stream: ignored debug or execution mode\n");
    return bad;
}

static int check(const TestProgram *p, unsigned src, unsigned dst, unsigned count) {
    seed_cpu(&init, src + count, (uintptr_t)stack + PAGE / 2);
    init.x[0] = (uintptr_t)ref + src;
    init.x[1] = (uintptr_t)ref + dst;
    init.x[2] = count;
    init.x[6] = 0xabcdef0000000000ull | count; /* w6 must zero the high half */
    init.x[7] = count;
    init.x[11] = 13;
    init.x[28] = count - 1;
    init.x[9] = init.x[10] = 0;
    reset();
    for (int i = 0; i < PAGES; i++) memcpy(ram[PAGES - i - 1], ref + i * PAGE, PAGE);
    run_native(p, &init, &native, reset);
    int bad = run_jit(&m, p, &init, &jit, user);
    bad |= compare_cpus(p->name, &native, &jit);
    for (int i = 0; i < PAGES; i++)
        if (memcmp(ram[PAGES - i - 1], ref + i * PAGE, PAGE)) bad = 1;
    if (bad) printf("%s: src %u dst %u count %u failed\n", p->name, src, dst, count);
    return bad != 0;
}

/* Enter the chained code with a warm TLB and a pending exit. Exactly the
   first iteration must retire, even if the whole loop fits in RAM. */
static int interrupted(void) {
    static const TestProgram p = TEST_PROGRAM(brighten);
    if (check(&p, 32, 2 * PAGE + 32, 13)) return 1;
    HvBlock b = {.va = (uintptr_t)p.start, .pa = (uintptr_t)p.start};
    if (hv_translate_block(&m, &b, p.start, ((uintptr_t)p.end - b.va) / 4)) return 1;
    memcpy(jit.x, init.x, sizeof jit.x);
    jit.exit_req = 1;
    hv_fp_enter(&jit);
    hv_enter(&jit, b.code);
    hv_fp_leave(&jit);
    hv_translate_discard_slots(&m);
    int bad = jit.pc != b.va || jit.x[0] != init.x[0] + 64 || jit.x[1] != init.x[1] + 64 || jit.x[2] != 12;
    if (bad) printf("stream: missed a pending exit\n");
    return bad;
}

/* Different virtual pages with exactly the same TLB index. Check both
   access orders, a spilled counter and an unequal output stride. */
static int colliding(const TestProgram *p, unsigned count) {
    seed_cpu(&init, 1337, (uintptr_t)stack + PAGE / 2);
    init.x[0] = (uintptr_t)ref;
    init.x[1] = (uintptr_t)ref + PAGE;
    init.x[2] = count;
    init.x[6] = 0xabcdef0000000000ull | count;
    init.x[28] = count - 1;
    init.x[9] = init.x[10] = 0;
    reset();
    memcpy(input, ref, PAGE);
    memcpy(output, ref + PAGE, PAGE);
    run_native(p, &init, &native, reset);
    native.x[0] += IN - init.x[0];
    native.x[1] += OUT - init.x[1];
    if (p->start == indexed) native.x[13] += OUT - init.x[1];
    init.x[0] = IN;
    init.x[1] = OUT;
    m.stats_interval = 1000000;
    uint64_t before = m.percpu[0].stats.helper[HV_OP_MEM];
    int bad = run_jit(&m, p, &init, &jit, user);
    uint64_t slow = m.percpu[0].stats.helper[HV_OP_MEM] - before;
    m.stats_interval = 0;
    bad |= compare_cpus(p->name, &native, &jit);
    bad |= memcmp(input, ref, PAGE) || memcmp(output, ref + PAGE, PAGE);
    /* With post-indexing, a miss calls the full helper. The ordinary
       translation misses on every alternating access. */
    if (p->start == copy_vec) bad |= hv_knob[HV_K_STREAM_LOOPS] ? slow > 2 : slow < count;
    if (bad) printf("%s: colliding pages failed (%llu slow accesses)\n", p->name, (unsigned long long)slow);
    return bad != 0;
}

static int invalidate_pair(void) {
    hv_cpu_reset(&jit, &m);
    user(&jit);
    HvTlbEntry *slot = hv_tlb_ent(&jit, (OUT >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), 0);
    int bad = 0;
    for (int i = 0; i < 2; i++) {
        hv_tlb_stream_pair(&jit, IN, OUT);
        bad |= slot->write_tag != OUT - HV_TLB_ADJ;
        if (i) hv_tlbi_drop_remote_range(&jit, IN - PAGE, 3, 0);
        else hv_tlbi_drop_remote_va(&jit, IN, 0);
        bad |= slot->write_tag != HV_TLB_INVALID;
    }
    /* A failed read must never reuse the previous run's mapping. */
    hv_tlb_stream_pair(&jit, IN, OUT);
    hv_tlb_stream_pair(&jit, 0x20000000, OUT);
    bad |= jit.tlb[hv_stream_scratch()].read_tag != HV_TLB_INVALID;
    if (bad) printf("stream: stale mapping after page invalidation\n");
    return bad;
}

static unsigned written;
static void device_write(void *opaque, uint64_t off, uint64_t val, unsigned size) {
    (void)opaque;
    (void)val;
    if (off == written) written += size;
}

static int boundaries(void) {
    static const TestProgram copy = TEST_PROGRAM(copy_vec);
    seed_cpu(&init, 717, (uintptr_t)stack + PAGE / 2);
    init.x[0] = IN; /* collides with both device and ROM */
    init.x[1] = 0x20000000;
    init.x[2] = 11;
    written = 0;
    int bad = run_jit(&m, &copy, &init, &jit, user) || written != 11 * 32;
    /* Writes to this separate ROM region are ignored. */
    init.x[1] = 0x30000000;
    init.x[2] = 17;
    bad |= run_jit(&m, &copy, &init, &jit, user);
    for (unsigned i = 0; i < PAGE; i++) if (ram[0][i]) bad = 1;
    /* The eighteenth store runs past RAM. Stop at the exception vector
       with the faulting instruction and the guest pointers intact. */
    init.x[1] = (uintptr_t)ref + sizeof ref - 32 * 17;
    init.x[2] = 18;
    m.stop_pc2 = 0x400; /* synchronous exception from EL0 */
    bad |= run_jit(&m, &copy, &init, &jit, user);
    m.stop_pc2 = ~0ull;
    bad |= jit.pc != 0x400 || jit.elr_el1 != (uintptr_t)copy.start + 4 || jit.far_el1 != init.x[1] + 17 * 32 ||
           jit.x[0] != init.x[0] + 18 * 32 || jit.x[1] != jit.far_el1 || jit.x[2] != 1;
    if (bad) printf("stream: device, ROM or fault check failed\n");
    return bad;
}

static int indexed_checks(void) {
    static const TestProgram copy = TEST_PROGRAM(indexed);
    int bad = ordinary_only(&copy);
    hv_knob[HV_K_INDEXED_STREAMS] = 0;
    bad |= words(&copy, 0, 0) != words(&copy, 1, 0);
    hv_knob[HV_K_INDEXED_STREAMS] = 1;
    m.watch_va = 1;
    bad |= words(&copy, 0, 0) != words(&copy, 1, 0);
    m.watch_va = 0;

    /* Reject lookalikes with a second index, a clobbered base, a register
       seeing a host pointer, a post-increment or a non-power-of-two stride. */
    static const struct { int pos; uint32_t word; } variants[] = {
        {1, 0x8b0b002d}, /* add x13, x1, x11 */
        {1, 0x8b090000}, /* add x0, x0, x9 */
        {3, 0x4e081c08}, /* mov v8.d[0], x0 */
        {5, 0xac8125a8}, /* stp q8, q9, [x13], #32 */
        {8, 0x91006129}, /* add x9, x9, #24 */
    };
    _Alignas(64) uint32_t code[16];
    size_t bytes = (uintptr_t)copy.end - (uintptr_t)copy.start;
    if (bytes > sizeof code) abort();
    TestProgram variant = {.start = code, .end = (char *)code + bytes};
    for (unsigned i = 0; i < sizeof variants / sizeof *variants; i++) {
        memcpy(code, copy.start, bytes);
        code[variants[i].pos] = variants[i].word;
        bad |= words(&variant, 0, 0) != words(&variant, 1, 0);
    }

    /* The next store faults after a long direct run. Neither a host pointer
       nor a speculative increment may escape into the guest exception. */
    hv_knob[HV_K_STREAM_LOOPS] = 1;
    hv_flush_blocks(&m);
    seed_cpu(&init, 38, (uintptr_t)stack + PAGE / 2);
    init.x[0] = (uintptr_t)ref;
    init.x[1] = (uintptr_t)ref + sizeof ref - 32 * 67;
    init.x[2] = 68;
    init.x[9] = init.x[10] = 0;
    m.stop_pc2 = 0x400;
    bad |= run_jit(&m, &copy, &init, &jit, user);
    bad |= jit.pc != 0x400 || jit.elr_el1 != (uintptr_t)copy.start + 20 ||
           jit.x[0] != init.x[0] || jit.x[1] != init.x[1] || jit.x[9] != 32 * 67 || jit.x[10] != 67 ||
           jit.x[7] != init.x[0] + 32 * 67 || jit.x[13] != jit.far_el1 || jit.far_el1 != (uintptr_t)ref + sizeof ref;
    m.stop_pc2 = ~0ull;
    if (bad) puts("indexed stream guard or exception failed");
    return bad;
}

static int gather_emitted(const TestProgram *p, uint32_t flags) {
    hv_knob[HV_K_JIT_GATHER] = 0;
    uint32_t normal = words(p, 0, flags);
    hv_knob[HV_K_JIT_GATHER] = 1;
    return normal != words(p, 0, flags);
}

static int gathers(void) {
    static const TestProgram color = TEST_PROGRAM(gather_color);
    static const TestProgram unsafe = TEST_PROGRAM(gather_unsafe);
    hv_knob[HV_K_GROUPS] = 1;
    int bad = !gather_emitted(&color, 0) || gather_emitted(&unsafe, 0) ||
              gather_emitted(&color, HV_BLOCK_EL1);
    m.trace = 1;
    bad |= gather_emitted(&color, 0);
    m.trace = 0;
    m.watch_va = 1;
    bad |= gather_emitted(&color, 0);
    m.watch_va = 0;
    m.watch_pa = 1;
    bad |= gather_emitted(&color, 0);
    m.watch_pa = 0;
    hv_knob[HV_K_TEST3] = 1;
    bad |= gather_emitted(&color, 0);
    hv_knob[HV_K_TEST3] = 0;
    m.slow_mem = 1;
    bad |= gather_emitted(&color, 0);
    m.slow_mem = 0;
    hv_knob[HV_K_GROUPS] = 0;
    bad |= gather_emitted(&color, 0);
    hv_knob[HV_K_GROUPS] = 1;
    for (int on = 0; on <= 1; on++) {
        hv_knob[HV_K_JIT_GATHER] = on;
        hv_flush_blocks(&m);
        /* Table fits, just fits, then straddles two reversed RAM pages.
           The store can overlap the input, but only after all four reads. */
        for (int i = 0; i < 256; i++) {
            unsigned x = i * 0x01010101u ^ 0xffaa5500u;
            bad |= check(&color, i, 2 * PAGE + 3, x);
        }
        bad |= check(&color, PAGE - 512, PAGE - 512, 0xff800100);
        bad |= check(&color, PAGE - 511, PAGE, 0x00ff01ff);
        bad |= check(&color, PAGE - 2, 2 * PAGE, 0xff00ff00);

        /* Only the last index faults. Never fault just because the full
           table would cross a page if all the accessed entries are valid. */
        bad |= check(&color, sizeof ref - 510, PAGE, 0xfefdfc00);
        seed_cpu(&init, 97, (uintptr_t)stack + PAGE / 2);
        init.x[0] = (uintptr_t)ref + sizeof ref - 510;
        init.x[1] = (uintptr_t)ref;
        init.x[2] = 0xff000100;
        m.stop_pc2 = 0x400;
        bad |= run_jit(&m, &color, &init, &jit, user);
        m.stop_pc2 = ~0ull;
        uint16_t entries[2];
        memcpy(entries, ram[0] + PAGE - 510, sizeof entries);
        bad |= jit.elr_el1 != (uintptr_t)gather_last || jit.far_el1 != init.x[0] + 510 ||
               jit.x[3] != entries[1] || jit.x[4] != entries[0] || jit.x[5] != entries[0] ||
               jit.x[10] != 510 || jit.x[11] != init.x[11];
    }
    if (bad) printf("gather: translation, result or precise fault check failed\n");
    return bad;
}

static int refills(void) {
    static const TestProgram casp = TEST_PROGRAM(refill_casp);
    hv_knob[HV_K_GROUPS] = 0;
    uint32_t separate = words(&casp, 0, 0);
    hv_knob[HV_K_GROUPS] = 1;
    /* Check the plan before executing a possibly stale grouped address. */
    if (words(&casp, 0, 0) != separate) {
        puts("CASP second compare register reused as an unchanged base");
        return 1;
    }
    hv_flush_blocks(&m);
    if (check(&casp, 64, 2 * PAGE + 16, 1)) return 1;

    static const TestProgram bytes = TEST_PROGRAM(refill), scratch = TEST_PROGRAM(refill_scratch);
    hv_knob[HV_K_GROUPS] = hv_knob[HV_K_SUPERBLOCKS] = 1;
    hv_knob[HV_K_JIT_REFILL] = 0;
    uint32_t normal = words(&bytes, 0, 0);
    hv_knob[HV_K_JIT_REFILL] = 1;
    int bad = normal == words(&bytes, 0, 0);
    m.watch_pa = 1;
    bad |= normal != words(&bytes, 0, 0);
    m.watch_pa = 0;
    hv_flush_blocks(&m);
    bad |= check(&scratch, 8, PAGE, 1); /* intervening ALU needs x6 */
    bad |= check(&bytes, 4, PAGE, 0);    /* taken length check */
    bad |= check(&bytes, 33, PAGE, 1);
    bad |= check(&bytes, PAGE - 2, PAGE + 2, 1);
    init.x[0] = (uintptr_t)ref + sizeof ref - 2;
    m.stop_pc2 = 0x400;
    bad |= run_jit(&m, &bytes, &init, &jit, user);
    bad |= jit.pc != 0x400 || jit.elr_el1 != (uintptr_t)refill_last || jit.far_el1 != init.x[0] + 2;
    m.stop_pc2 = ~0ull;
    if (bad) puts("byte refill guard or exception failed");
    return bad;
}

int main(void) {
    if (hv_machine_init(&m, 8 << 20)) return 1;
    hv_machine_add_ram(&m, (uintptr_t)stream_begin, stream_finish - stream_begin, (void *)stream_begin, 1);
    for (int i = 0; i < PAGES; i++)
        hv_machine_add_ram(&m, (uintptr_t)ref + i * PAGE, PAGE, ram[PAGES - i - 1], 0);
    hv_machine_add_ram(&m, 0x30000000, PAGE, ram[0], 1);
    hv_machine_add_ram(&m, IN, PAGE, input, 0);
    hv_machine_add_ram(&m, OUT, PAGE, output, 0);
    hv_machine_add_mmio(&m, 0x20000000, PAGE, NULL, NULL, device_write, "stream");
    static const TestProgram cases[] = {TEST_PROGRAM(brighten), TEST_PROGRAM(pipe_copy), TEST_PROGRAM(shuffle),
                                        TEST_PROGRAM(narrow), TEST_PROGRAM(convert), TEST_PROGRAM(copy_vec),
                                        TEST_PROGRAM(pre_copy), TEST_PROGRAM(expose), TEST_PROGRAM(variable),
                                        TEST_PROGRAM(indexed), TEST_PROGRAM(indexed_offset)};
    hv_knob[HV_K_TEST3] = 0;
    hv_knob[HV_K_INDEXED_STREAMS] = 1;
    int failed = ordinary_only(&cases[0]);
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        const TestProgram *p = &cases[i];
        int eligible = p->start != convert && p->start != expose && p->start != variable;
        if ((words(p, 0, 0) < words(p, 1, 0)) != eligible ||
            words(p, 0, HV_BLOCK_EL1) != words(p, 1, HV_BLOCK_EL1) ||
            words(p, 0, HV_BLOCK_FPOFF) != words(p, 1, HV_BLOCK_FPOFF)) {
            printf("%s: unexpected translation\n", p->name);
            failed++;
        }
    }
    for (int mode = 0; mode < 3; mode++) {
        hv_knob[HV_K_STREAM_LOOPS] = mode != 0;
        hv_knob[HV_K_GROUPS] = hv_knob[HV_K_SUPERBLOCKS] = mode == 2;
        hv_flush_blocks(&m);
        for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
            const TestProgram *p = &cases[i];
            unsigned bias = p->start == brighten ? 32 : p->start == indexed_offset ? 16 : 0;
            unsigned step = p->start == pipe_copy ? 32 : 1;
            failed += check(p, bias, 2 * PAGE + bias, step);
            failed += check(p, bias + 3, 2 * PAGE + bias + 17, 341 * step);
            failed += check(p, bias + PAGE - 129, 2 * PAGE + bias + 1, 201 * step);
            failed += check(p, bias + 16, bias + 48, 113 * step); /* overlapping */
            failed += check(p, bias, bias, 77 * step); /* in place */
            failed += check(p, bias, 2 * PAGE + bias, 512 * step);
            if (p->start == copy_vec || p->start == narrow || p->start == indexed) failed += colliding(p, PAGE / 32);
            if (p->start == pipe_copy) failed += colliding(p, PAGE);
            if (p->start == shuffle) failed += colliding(p, PAGE / 64);
        }
        failed += interrupted();
        failed += invalidate_pair();
        memset(ram[0], 0, PAGE);
        failed += boundaries();
    }
    failed += indexed_checks();
    failed += gathers();
    failed += refills();
    printf("SIMD loops: %d failures\n", failed);
    return failed != 0;
}

#include "dispatch.h"
#include "lookup_profile.h"
#include "translate.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static HvMachine machine;
static unsigned cases;

static int check(const uint32_t *insns, unsigned n, unsigned flags,
                 int single, int group, int copy, int loop, int read_loop, int write) {
    HvBlock block = {.flags = flags, .va = 0x10000, .pa = 0x10000};
    assert(!hv_translate_block(&machine, &block, insns, n));
    int path[4] = {0}, adds = 0, writes = 0, loops = 0, reads = 0, early = 0;
    for (unsigned i = 0; i < hv_translate_last_words(); i++) {
        size_t word = (size_t)(block.code - machine.jit.base) + i;
        HvLookupSite s = hv_lookup_at(machine.lookups, word);
        if (!s.path) continue;
        assert(s.kernel == !!(flags & HV_BLOCK_EL1));
        uint32_t w = block.code[i];
        assert((w & 0xffc00000) == 0xf9400000); /* ldr Xt, [Xn, #imm] */
        unsigned slot = (w >> 10) & 3;
        if (s.kind == HV_LOOKUP_ADDEND) {
            assert(slot == 3 && word > s.tag);
            HvLookupSite tag = hv_lookup_at(machine.lookups, s.tag);
            assert(tag.path == s.path && tag.reg == s.reg && tag.loop == s.loop);
            adds++;
            continue;
        }
        assert(s.tag == word && slot == (s.kind == HV_LOOKUP_WRITE));
        int adjacent = hv_lookup_at(machine.lookups, word + 1).kind == HV_LOOKUP_ADDEND;
        if (adjacent) {
            assert(hv_knob[HV_K_EARLY_READ] && !s.kernel && s.kind == HV_LOOKUP_READ && s.path != HV_LOOKUP_GROUP);
            assert((block.code[i + 1] & 0x3e0) == (w & 0x3e0)); /* same TLB slot */
            early++;
        }
        uint32_t sub = block.code[i + 1 + adjacent];
        assert((sub & 0xffe0fc00u) == 0xcb000000u && ((sub >> 5) & 31) == s.reg);
        path[s.path]++;
        loops += s.loop != HV_LOOKUP_NO_LOOP;
        reads += s.loop == HV_LOOKUP_READ_LOOP;
        writes += s.kind == HV_LOOKUP_WRITE;
    }
    assert(path[1] == single && path[2] == group && path[3] == copy);
    assert(loops == loop && reads == read_loop && writes == write && adds == single + group + copy);
    cases++;
    return early;
}

static void test_layout(void) {
    assert(!hv_machine_init(&machine, 16 << 20) && machine.lookups);
    const uint32_t load[] = {0xf9400020, 0xd65f03c0}; /* ldr x0,[x1]; ret */
    const uint32_t group[] = {0xf9400020, 0xf9400422, 0xd65f03c0};
    const uint32_t loop[] = {0xf9400020, 0xf9400422, 0xb5ffffc3, 0xd65f03c0}; /* cbnz x3, -8 */
    const uint32_t store[] = {0xf9400020, 0xf9000422, 0xb5ffffc3, 0xd65f03c0};
    const uint32_t partial[] = {0xf9400020, 0xf9400062, 0xb5ffffe4, 0xd65f03c0}; /* cbnz x4, -4 */
    const uint32_t ordered[] = {0xc8dffc20, 0xb5ffffe4, 0xd65f03c0}; /* ldar x0,[x1] */
    const uint32_t forward[] = {0xf9400020, 0xb5000043, 0xf9400062, 0xd65f03c0};
    const uint32_t empty[] = {0xd503201f, 0xd503201f, 0xd503201f, 0xd503201f, 0xd65f03c0};
    hv_knob[HV_K_GROUPS] = 1;
    int early = hv_knob[HV_K_EARLY_READ];
    assert(check(load, 2, 0, 1, 0, 0, 0, 0, 0) == early);
    assert(!check(load, 2, HV_BLOCK_EL1, 1, 0, 0, 0, 0, 0));
    assert(!check(group + 1, 2, 0, 1, 0, 0, 0, 0, 0));
    assert(check(group, 3, 0, 0, 1, 2, 0, 0, 0) == early);
    check(loop, 4, 0, 0, 1, 2, 3, 3, 0);
    check(loop, 4, HV_BLOCK_EL1, 0, 1, 2, 3, 3, 0);
    check(store, 4, 0, 0, 1, 2, 3, 0, 2);
    check(partial, 4, 0, 2, 0, 0, 1, 1, 0);
    assert(!check(ordered, 3, 0, 1, 0, 0, 1, 0, 0));
    check(forward, 4, 0, 2, 0, 0, 0, 0, 0);
    hv_knob[HV_K_GROUPS] = 0;
    check(loop, 4, 0, 2, 0, 0, 2, 2, 0);
    hv_flush_blocks(&machine);
    check(empty, 5, 0, 0, 0, 0, 0, 0, 0);
    for (unsigned i = 0; i < 128; i++) assert(!hv_lookup_at(machine.lookups, i).path);
    hv_machine_free(&machine);
    assert(!machine.lookups);
}

static void test_label_boundaries(void) {
    assert(!hv_machine_init(&machine, 1 << 20) && machine.lookups);
    HvLookupProfile *p = machine.lookups;
    for (unsigned at = 0; at < 8; at++) {
        const unsigned distances[] = {1, 4, 5};
        for (unsigned j = 0; j < sizeof distances / sizeof distances[0]; j++) {
            unsigned delta = distances[j];
            hv_lookup_clear(p, 0, 32);
            HvLookupSite s = {.tag = at, .path = HV_LOOKUP_COPY, .loop = HV_LOOKUP_LOOP,
                              .reg = 30, .kind = HV_LOOKUP_WRITE, .kernel = 1};
            hv_lookup_mark(p, s, delta);
            s.tag += 8;
            hv_lookup_mark(p, s, delta);
            for (unsigned i = 0; i < 24; i++) {
                HvLookupSite r = hv_lookup_at(p, i);
                if (i == at || i == at + 8 || i == at + delta || i == at + 8 + delta) {
                    assert(r.path == s.path && r.reg == s.reg && r.kernel && r.loop == s.loop);
                    assert(r.kind == (i == r.tag ? HV_LOOKUP_WRITE : HV_LOOKUP_ADDEND));
                } else assert(!r.path);
            }
            hv_lookup_clear(p, at, 8);
            assert(!hv_lookup_at(p, at + delta).path && hv_lookup_at(p, at + 8).path);
            cases++;
        }
    }
    assert(!hv_lookup_at(p, machine.jit.capacity).path && !hv_lookup_at(p, SIZE_MAX).path);
    hv_machine_free(&machine);
}

int main(void) {
    setenv("HV_PROF_LOOKUPS", "0", 1);
    assert(!hv_machine_init(&machine, 1 << 20) && !machine.lookups);
    hv_machine_free(&machine);
    setenv("HV_PROF_LOOKUPS", "1", 1);
    setenv("HV_SUPERBLOCKS", "1", 1);
    for (int i = 0; i <= 1; i++) {
        setenv("HV_TLBT", i ? "1" : "0", 1);
        setenv("HV_EARLY_READ", "0", 1);
        test_layout();
        setenv("HV_EARLY_READ", "1", 1);
        test_layout();
    }
    test_label_boundaries();
    printf("JIT lookup profiler: %u checks passed\n", cases);
    return 0;
}

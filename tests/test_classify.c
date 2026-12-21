#include "classify.h"

#include <stdio.h>
#include <string.h>

extern const uint32_t hv_classify_cases[];
extern const uint32_t hv_classify_cases_end[];

static const HvInsnKind expected[] = {
    HV_INSN_COPY, HV_INSN_COPY, HV_INSN_COPY, HV_INSN_COPY, HV_INSN_COPY, HV_INSN_COPY,
    HV_INSN_PCREL, HV_INSN_PCREL,
    HV_INSN_BRANCH, HV_INSN_BRANCH, HV_INSN_BRANCH, HV_INSN_BRANCH, HV_INSN_BRANCH,
    HV_INSN_BRANCH_REG, HV_INSN_BRANCH_REG, HV_INSN_BRANCH_REG, HV_INSN_BRANCH_REG,
    HV_INSN_ERET,
    HV_INSN_LOAD_LITERAL, HV_INSN_LOAD_LITERAL,
    HV_INSN_MEMORY, HV_INSN_MEMORY, HV_INSN_MEMORY, HV_INSN_MEMORY, HV_INSN_MEMORY,
    HV_INSN_PREFETCH,
    HV_INSN_EXCEPTION, HV_INSN_EXCEPTION, HV_INSN_EXCEPTION,
    HV_INSN_SYSREG, HV_INSN_SYSREG, HV_INSN_SYSREG,
    HV_INSN_SYS, HV_INSN_SYS,
    HV_INSN_BARRIER, HV_INSN_BARRIER,
    HV_INSN_WAIT,
    HV_INSN_PAC, HV_INSN_PAC, HV_INSN_PAC, HV_INSN_PAC, HV_INSN_PAC,
    HV_INSN_UNDEFINED,
};

int main(void) {
    size_t count = (size_t)(hv_classify_cases_end - hv_classify_cases);
    size_t want = sizeof expected / sizeof expected[0];
    if (count != want) {
        printf("case count %zu does not match %zu expectations\n", count, want);
        return 1;
    }
    int failures = 0;
    for (size_t i = 0; i < count; i++) {
        HvInsnKind got = hv_classify(hv_classify_cases[i]);
        if (got != expected[i]) {
            printf("case %zu: %08x is %s, expected %s\n", i, hv_classify_cases[i],
                   hv_insn_kind_name(got), hv_insn_kind_name(expected[i]));
            failures++;
        }
    }
    /* Words with 0xfe or 0xff on top are unallocated (SIMD and FP op0 1111): an opaque pixel run as code must
       raise the guest's undefined instruction, not be copied to the host. Real SIMD and FP code is still copied. */
    static const struct { uint32_t insn; HvInsnKind kind; } more[] = {
        {0xfff4f4f4, HV_INSN_UNDEFINED}, {0xffffffff, HV_INSN_UNDEFINED}, {0xfefefefe, HV_INSN_UNDEFINED},
        {0xfe000000, HV_INSN_UNDEFINED}, {0x4e208400, HV_INSN_COPY} /* add v0.16b */, {0x1e220020, HV_INSN_COPY} /* scvtf */,
        {0x9e220020, HV_INSN_COPY} /* scvtf s0, x1 */,
        /* Optional SIMD instructions can be probed even when the guest ID registers omit them. */
        {0xce63c004, HV_INSN_UNDEFINED} /* sm3partw1, ChatGPT startup probe */,
        {0xce63c441, HV_INSN_UNDEFINED} /* sm3partw2 */, {0xce431041, HV_INSN_UNDEFINED} /* sm3ss1 */,
        {0xce438041, HV_INSN_UNDEFINED} /* sm3tt1a */, {0xce439441, HV_INSN_UNDEFINED} /* sm3tt1b */,
        {0xce43a841, HV_INSN_UNDEFINED} /* sm3tt2a */, {0xce43bc41, HV_INSN_UNDEFINED} /* sm3tt2b */,
        {0xcec08441, HV_INSN_UNDEFINED} /* sm4e */, {0xce63c841, HV_INSN_UNDEFINED} /* sm4ekey */,
        {0xceffffff, HV_INSN_UNDEFINED} /* unallocated */,
        {0xce031041, HV_INSN_COPY} /* eor3 */, {0xce231041, HV_INSN_COPY} /* bcax */,
        {0xce608c00, HV_INSN_COPY} /* rax1 */, {0xce9fffff, HV_INSN_COPY} /* xar #63 */,
        {0xce638041, HV_INSN_COPY} /* sha512h */, {0xce638441, HV_INSN_COPY} /* sha512h2 */,
        {0xcec08041, HV_INSN_COPY} /* sha512su0 */, {0xce638841, HV_INSN_COPY} /* sha512su1 */,
    };
    for (size_t i = 0; i < sizeof more / sizeof more[0]; i++) {
        HvInsnKind got = hv_classify(more[i].insn);
        if (got != more[i].kind) {
            printf("%08x is %s, expected %s\n", more[i].insn, hv_insn_kind_name(got), hv_insn_kind_name(more[i].kind));
            failures++;
        }
    }
    printf("%zu cases, %d failures\n", count + sizeof more / sizeof more[0], failures);
    return failures != 0;
}

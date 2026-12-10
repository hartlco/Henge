/* host/csr.c: finding the kernel's csr_config from csr_check. The instruction sequences are the
   csr_check bodies of the five VMAPPLE kernels Henge installs, copied from the kernelcaches; the
   function must read the adrp/ldr in each and name that build's csr_config. */
#include "csr.h"

#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

typedef struct {
    const char *name;
    uint64_t code_va;
    uint64_t csr_va;
    int nwords;
    uint32_t words[12];
} Kernel;

/* csr_check as each kernelcache has it: 22G120 and 23G93 start with bti c, the others do not. */
static const Kernel kernels[] = {
    {"22G120", 0xfffffe000800f9e8, 0xfffffe0007676d50, 12,
     {0xd503245f, 0xf0ffb328, 0xb94d5108, 0x12002d09, 0x321d012a, 0x5280022b, 0x6a0b011f, 0x1a8a0128, 0x6a28001f,
      0x1a9f07e0, 0xd65f03c0, 0xd503237f}},
    {"23G93", 0xfffffe0008137e84, 0xfffffe00076efa38, 12,
     {0xd503245f, 0x90ffadc8, 0xb94a3908, 0x12002d09, 0x321d012a, 0x5280022b, 0x6a0b011f, 0x1a8a0128, 0x6a28001f,
      0x1a9f07e0, 0xd65f03c0, 0xd503237f}},
    {"24G90", 0xfffffe00082e16c0, 0xfffffe00077b4350, 11,
     {0xf0ffa688, 0xb9435108, 0x12003109, 0x321d012a, 0x5280022b, 0x6a0b011f, 0x1a8a0128, 0x6a28001f, 0x1a9f07e0,
      0xd65f03c0, 0xd503237f}},
    {"25G83", 0xfffffe000a1a47d4, 0xfffffe00078a1160, 11,
     {0xb0feb7e8, 0xb9416108, 0x12003109, 0x321d012a, 0x5280022b, 0x6a0b011f, 0x1a8a0128, 0x6a28001f, 0x1a9f07e0,
      0xd65f03c0, 0xd503237f}},
    {"26B123", 0xfffffe000a48dcdc, 0xfffffe000794a3f8, 11,
     {0xb0fea5e8, 0xb943f908, 0x12003109, 0x321d012a, 0x5280022b, 0x6a0b011f, 0x1a8a0128, 0x6a28001f, 0x1a9f07e0,
      0xd65f03c0, 0xd503237f}},
};

static void test_kernels(void) {
    static uint8_t text[4096];
    for (size_t k = 0; k < sizeof kernels / sizeof kernels[0]; k++) {
        const Kernel *ke = &kernels[k];
        memset(text, 0, sizeof text);
        memcpy(text + 0x100, ke->words, (size_t)ke->nwords * 4);
        // The function sits at 0x100; the adrp's PC is the virtual address of that word.
        uint64_t va = ke->code_va - 0x100;
        CHECK(hv_csr_config_in_text(text, sizeof text, va) == ke->csr_va);
        // And at the start of the buffer, with no offset.
        uint64_t direct = hv_csr_config_in_text((const uint8_t *)ke->words, (size_t)ke->nwords * 4, ke->code_va);
        CHECK(direct == ke->csr_va);
        printf("test_csr: %s names %#llx\n", ke->name, (unsigned long long)direct);
    }
}

static void test_refusals(void) {
    static uint8_t text[4096];
    memset(text, 0, sizeof text);
    CHECK(hv_csr_config_in_text(text, sizeof text, 0xfffffe0008000000) == 0);

    // The tail without the mov before it is not csr_check.
    memcpy(text + 0x100, kernels[2].words + 1, 10 * 4);
    CHECK(hv_csr_config_in_text(text, sizeof text, kernels[2].code_va - 0x100) == 0);

    // A changed ret ends it.
    memcpy(text + 0x100, kernels[2].words, sizeof kernels[2].words);
    text[0x100 + 9 * 4] = 0; // 24G90's ret is the tenth word (22G120/23G93 have pacibsp first)
    CHECK(hv_csr_config_in_text(text, sizeof text, kernels[2].code_va - 0x100) == 0);

    // A low target is not the kernel's csr_config.
    memcpy(text + 0x100, kernels[2].words, sizeof kernels[2].words);
    CHECK(hv_csr_config_in_text(text, sizeof text, 0x100000) == 0);

    // An adrp/ldr without csr_check's test tail is not enough.
    memset(text, 0, sizeof text);
    memcpy(text + 0x100, kernels[2].words, 4 * 4);
    CHECK(hv_csr_config_in_text(text, sizeof text, kernels[2].code_va - 0x100) == 0);
}

int main(void) {
    test_kernels();
    test_refusals();
    if (failures) fprintf(stderr, "test_csr: %d failure%s\n", failures, failures == 1 ? "" : "s");
    else printf("test_csr: all pass\n");
    return failures ? 1 : 0;
}

#include "csr.h"

#include <string.h>

/* The stable part of csr_check. It differs from build to build only in the page and offset of
   csr_config, which the adrp/ldr pair before these words holds. Darwin 22 through 27 all emit this
   (22G120 and 23G93 put a `bti c` before the adrp; that does not move it). */
#define CSR_MOV  0x5280022bu /* mov w11, #0x11 */
#define CSR_TST  0x6a0b011fu /* tst w8, w11 */
#define CSR_CSEL 0x1a8a0128u /* csel w8, w9, w10, eq */
#define CSR_BICS 0x6a28001fu /* bics wzr, w0, w8 */
#define CSR_CSET 0x1a9f07e0u /* cset w0, ne */
#define CSR_RET  0xd65f03c0u /* ret */

static uint32_t rd32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, sizeof v);
    return v;
}

/* adrp Xd, label: sign_extend(immhi:immlo) << 12 added to the page of the instruction. */
static uint64_t adrp_va(uint32_t insn, uint64_t pc) {
    int64_t imm = (((int64_t)(insn >> 5) & 0x7ffff) << 2) | ((insn >> 29) & 3);
    if (imm & (1 << 20)) imm -= 1 << 21;
    return (pc & ~0xfffull) + (uint64_t)(imm << 12);
}

uint64_t hv_csr_config_in_text(const uint8_t *text, size_t len, uint64_t va) {
    if (!text || len < 44) return 0;
    for (size_t i = 0; i + 20 <= len; i += 4) {
        if (rd32(text + i) != CSR_TST) continue;
        if (rd32(text + i + 4) != CSR_CSEL || rd32(text + i + 8) != CSR_BICS ||
            rd32(text + i + 12) != CSR_CSET || rd32(text + i + 16) != CSR_RET) continue;
        if (i < 20 || rd32(text + i - 4) != CSR_MOV || rd32(text + i - 8) != 0x321d012au /* orr w10, w9, #8 */)
            continue;
        uint32_t and = rd32(text + i - 12);
        if ((and & 0xffc003ffu) != 0x12000109u) continue; /* and w9, w8, #imm */
        uint32_t adrp = rd32(text + i - 20), ldr = rd32(text + i - 16);
        if ((adrp & 0x9f00001fu) != 0x90000008u) continue; /* adrp x8, page */
        if ((ldr & 0xffc0001fu) != 0xb9400008u) continue;  /* ldr w8, [x8, #imm] */
        uint64_t target = adrp_va(adrp, va + (i - 20)) + (uint64_t)((ldr >> 10) & 0xfff) * 4;
        if (target >> 40 == 0xfffffe) return target; /* kernel space: a real csr_config, not a stray copy */
    }
    return 0;
}

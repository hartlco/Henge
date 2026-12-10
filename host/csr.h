#ifndef HV_CSR_H
#define HV_CSR_H

#include <stddef.h>
#include <stdint.h>

/* Where the guest kernel keeps its live System Integrity Protection configuration (csr_config, the u32
   csr_check reads). The kernels Henge runs do not export csr_config's symbol, but csr_check itself is a
   small leaf function with the same shape from Darwin 22 through 27: it loads csr_config once and tests
   the requested bits. Given a copy of kernel text, find that function and return the address its load
   names, or 0. `va` is the virtual address of text[0], which the PC-relative adrp needs. */
uint64_t hv_csr_config_in_text(const uint8_t *text, size_t len, uint64_t va);

#endif

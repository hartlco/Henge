#ifndef HENGEVM_NATIVE_CALLS_H
#define HENGEVM_NATIVE_CALLS_H

#include "machine.h"

/* Match at translation time. Only the resulting helper may attempt the
   operation. A zero return from hv_native_call runs the original block. */
int hv_native_entry(HvMachine *m, const HvBlock *b, const uint32_t *code, uint32_t avail);
int hv_native_call(HvCpu *cpu, uint64_t pc, uint32_t physical_page);
void hv_native_report(const HvNativeStats *now, const HvNativeStats *last);

#endif

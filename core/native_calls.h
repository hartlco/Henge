#ifndef HENGEVM_NATIVE_CALLS_H
#define HENGEVM_NATIVE_CALLS_H

#include "machine.h"

/* Return the verified helper opcode, or zero. Observation always falls through.
   A zero return from hv_native_call also runs the original block. */
int hv_native_entry(HvMachine *m, const HvBlock *b, const uint32_t *code, uint32_t avail);
int hv_native_call(HvCpu *cpu, uint64_t pc, uint32_t physical_page);
void hv_shared_getattr(HvCpu *cpu, uint64_t pc, uint32_t physical_page);
void hv_shared_setattr(HvCpu *cpu, uint64_t pc, uint32_t physical_page);
void hv_vimage_observe(HvCpu *cpu, uint64_t pc, uint32_t physical_page, unsigned op);
void hv_vimage_mark(HvMachine *m, int mark);
void hv_native_report(const HvNativeStats *now, const HvNativeStats *last);

#endif

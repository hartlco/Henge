#ifndef HENGEVM_LEGACY_VMM_H
#define HENGEVM_LEGACY_VMM_H

#include <stddef.h>
#include <stdint.h>

#include "cpu.h"

struct HvMachine;

/* Account compatibility (opt-in in liukaixiang817/Henge's codex/icloud-macos15-26-27, on here): the
   guest's own answer to XNU's `vmm-present` sysctl is changed for the processes that talk to Apple's
   account, activation and cloud services, and left alone for everything else. The handler is found by
   its complete instruction shape and its kernel's exact Darwin version; other guests, other kernels
   and every other caller keep the truthful answer. Nothing on disk, in the kernel's files, in SIP,
   in the boot policy or in any Apple private flag changes. */

/* The measured proc layout when a kernel profile does not say otherwise. */
#define HV_LEGACY_PROC_COMM 0x5ccu

/* 1 if the 26 instructions at code are the verified vmm-present sysctl handler (legacy_vmm_policy.c). */
int hv_legacy_vmm_match(const uint8_t *code, size_t size);
/* The process name at the measured layout, "command" and full name agreeing. */
int hv_legacy_vmm_process_name_at(const uint8_t *proc, size_t size, size_t comm, char name[33]);
/* The name if that process is one the policy routes, and the list's own spelling of it. */
int hv_legacy_vmm_process_at(const uint8_t *proc, size_t size, size_t comm, const char **name);
int hv_legacy_vmm_process(const uint8_t *proc, size_t size, const char **name);

/* The translator calls this at the one instruction the handler's guarded sysctl takes answers from.
   Returns 1 (and publishes the site) only for a verified kernel; 0 leaves the instruction alone. */
int hv_legacy_vmm_handle(HvCpu *cpu, uint64_t pc);
/* Installs the hook on a machine, before its CPUs start. */
void hv_legacy_vmm_configure(struct HvMachine *machine);

#endif

#ifndef HENGEVM_LOOKUP_PROFILE_H
#define HENGEVM_LOOKUP_PROFILE_H

#include "machine.h"

enum { HV_LOOKUP_SINGLE = 1, HV_LOOKUP_GROUP, HV_LOOKUP_COPY };
enum { HV_LOOKUP_NO_LOOP, HV_LOOKUP_LOOP, HV_LOOKUP_READ_LOOP };
enum { HV_LOOKUP_READ, HV_LOOKUP_WRITE, HV_LOOKUP_ADDEND };

typedef struct HvLookupSite {
    size_t tag; /* offset of the tag load in JIT words, also identifies its addend load */
    unsigned path, loop, kind, reg, kernel;
} HvLookupSite;

typedef struct HvLookupProfile HvLookupProfile;
void hv_lookup_start(HvMachine *m);
void hv_lookup_invalidate(HvLookupProfile *p);
void hv_lookup_clear(HvLookupProfile *p, size_t start, size_t words);
void hv_lookup_mark(HvLookupProfile *p, HvLookupSite site, unsigned distance);
HvLookupSite hv_lookup_at(const HvLookupProfile *p, size_t word);
void hv_lookup_sample(HvCpu *cpu, uint64_t thread, const char *name);
void hv_lookup_report(HvMachine *m, int final);

#endif

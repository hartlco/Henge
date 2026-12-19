#ifndef HENGE_ARCH_ARCHIVE_H
#define HENGE_ARCH_ARCHIVE_H

#include <stdint.h>

/* The caller verifies the downloaded or imported ZIP against the bundled
   manifest first. Only these three fixed names are extracted, into an
   empty private staging directory. A nonzero progress result cancels. */
int hv_arch_extract(const char *archive, const char *directory, int boot_only,
                    int (^progress)(uint64_t done, uint64_t total));

#endif

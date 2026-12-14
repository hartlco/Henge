#ifndef HENGEVM_SCROLL_MEMORY_H
#define HENGEVM_SCROLL_MEMORY_H

#include "hostmem.h"

/* A scroll and memory activity coinciding is evidence for a comparison, never proof of a cause.
   Count at most one wait per capture. Only this process's counters enter the decision. */
typedef struct {
    uint64_t start;
    uint32_t wait_ms, swap_mb, decompressed_mb;
} HvScrollWait;

typedef struct {
    HvScrollWait recent[12];
    unsigned next;
} HvScrollHistory;

static inline void hv_scroll_wait(HvScrollWait *worst, const HvHostMem *a, const HvHostMem *b, uint64_t elapsed,
                                  uint64_t waited, uint64_t page_bytes) {
    if (waited < 100000000 || elapsed < waited || elapsed - waited > 100000000 || elapsed > 2000000000 ||
        waited / 1000000 <= worst->wait_ms) return;
    if (!a->footprint || !b->footprint || a->swapins > b->swapins || a->decompressions > b->decompressions) return;
    uint64_t swap = (b->swapins - a->swapins) >> 20;
    uint64_t decompressed = ((b->decompressions - a->decompressions) * page_bytes) >> 20;
    if (swap < 8 && (decompressed < 32 || (a->compressed >> 20) < 256)) return;
    worst->wait_ms = (uint32_t)(waited / 1000000);
    worst->swap_mb = (uint32_t)swap;
    worst->decompressed_mb = (uint32_t)decompressed;
}

static inline void hv_scroll_record(HvScrollHistory *history, HvScrollWait wait) {
    history->recent[history->next] = wait;
    history->next = (history->next + 1) % (sizeof history->recent / sizeof history->recent[0]);
}

static inline unsigned hv_scroll_recent(const HvScrollHistory *history, uint64_t now, HvScrollWait *worst) {
    unsigned count = 0;
    *worst = (HvScrollWait){0};
    for (unsigned i = 0; i < sizeof history->recent / sizeof history->recent[0]; i++) {
        const HvScrollWait *w = history->recent + i;
        if (!w->wait_ms || now - w->start > 600ull * 1000000000) continue;
        count++;
        if (w->wait_ms > worst->wait_ms) *worst = *w;
    }
    return count;
}

#endif

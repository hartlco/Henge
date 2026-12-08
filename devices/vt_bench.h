#ifndef HENGEVM_VT_BENCH_H
#define HENGEVM_VT_BENCH_H

/* How this host's own VideoToolbox decodes, for each clip in a bench file (vtlab/bench/pack.py): whether it gets a
   hardware decoder, at how many frames a second, in what pixel format, and what copying each picture out costs (as a
   copy into the Mac's memory would). Log only; blocks for a second or so. iPadOS won't start decoders for the Mac
   through Apple's own host side (builds 189-191), so Henge would answer the Mac itself: this shows for which
   codecs that can pay off. */
void hv_vt_bench(const char *path);

/* The same on a background thread, once per process. */
void hv_vt_bench_soon(const char *path);

#endif

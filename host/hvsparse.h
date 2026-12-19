#ifndef HENGEVM_HVSPARSE_H
#define HENGEVM_HVSPARSE_H

#include <stdint.h>

/* A disk image with its holes left out, for moving one to an iPhone: Finder's
   file sharing copies every byte of a sparse file, holes included.
     "HVSPARSE" magic, u64 logical size, then records {u64 offset, u64 length, data}
     until a record with length 0. Little-endian. The terminal offset is
     zero for legacy files or {u32 CRC-32, "CRC1"} over the logical size and
     all data records (offset, length and bytes), excluding the terminator. */

/* Pack src (a sparse raw image) into dst. Returns 0 or -1. */
int hv_sparse_pack(const char *src, const char *dst);
/* The same; progress(position, size, opaque) may be NULL. */
int hv_sparse_pack_progress(const char *src, const char *dst, void (*progress)(uint64_t done, uint64_t total, void *opaque), void *opaque);
/* Both: unpack into a sparse file. progress(done, total, opaque) may be NULL. Returns 0 or -1. */
int hv_sparse_unpack(const char *src, const char *dst, void (*progress)(uint64_t done, uint64_t total, void *opaque), void *opaque);

/* First install only. Stream an XZ-compressed HVSPARSE image straight
   into its sparse file, require the integrity record and never replace dst.
   Returning nonzero from progress cancels installation. */
int hv_sparse_install_xz(const char *src, const char *dst, uint64_t expected_size,
                         int (^progress)(uint64_t done, uint64_t total));

#endif

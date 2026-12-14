#ifndef HENGEVM_SNAPSHOT_H
#define HENGEVM_SNAPSHOT_H

#include <stddef.h>
#include <stdint.h>

/* Instant resume: the whole machine (CPUs, RAM, devices, the screen) in one file, and back.

   Saving needs a completed pause (every CPU out of guest code, devices idle, the GPU's own memory
   copied back into the guest's). The wake monitor alone saves a guest in SYSTEM_SUSPEND, including its wake address.
   Restoring goes into a machine just made by hv_vm_create with the same settings, before
   hv_vm_start. ident is the caller's own description of what the file is valid for (the Mac and its settings); a file
   made under another ident, or by a build of the engine whose machine differs (SNAP_MACHINE, the saved layouts, a
   device feature the guest's driver uses), is refused. A later build with the same machine resumes it.

   The disk is not in the file: it has to be exactly as it was when the file was written, so a file must be resumed at
   most once, and never after the Mac has run on without it. */
int hv_snapshot_save(const char *path, const char *ident, char *err, size_t errlen);
/* Ordinary app switches can withdraw a save. 1 means cancelled before
   publication, 0 means published (and the caller must retire it on resume).
   The callback runs synchronously on the saving thread. */
typedef int (^HvSaveCancelled)(void);
int hv_snapshot_save_interruptible(const char *path, const char *ident, HvSaveCancelled cancelled,
                                   uint64_t *written, char *err, size_t errlen);
int hv_snapshot_restore(const char *path, const char *ident, char *err, size_t errlen);
/* Called on the loading thread between reads. Return nonzero to abandon
   this machine without ever retiring its save or running a guest CPU. */
typedef int (^HvRestoreProgress)(uint64_t read, uint64_t size);
int hv_snapshot_restore_progress(const char *path, const char *ident, HvRestoreProgress progress,
                                 char *err, size_t errlen);
extern int hv_snapshot_any_disk; /* lab: skip the disk identity check (a clone of the saved disk) */
/* 0 if path holds a complete snapshot made with ident by a build with this machine; its size in bytes and when it was
   made. -2: another ident; -3: another machine; -1: no complete snapshot. */
int hv_snapshot_check(const char *path, const char *ident, uint64_t *bytes, int64_t *saved_at);
/* Preflight only. The caller still has to match the Mac's identity and validate the disk on restore. */
int hv_snapshot_requirements(const char *path, uint64_t *ram_mb, int *cpus);

#endif

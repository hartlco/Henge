#ifndef HENGEVM_PREVIEW_H
#define HENGEVM_PREVIEW_H

#include <stddef.h>

#define HV_PREVIEW_COUNT 16
#define HV_PREVIEW_JPEG_MAX (2 * 1024 * 1024)
#define HV_PREVIEW_BODY 4096
#define HV_PREVIEW_REPLY (64 * 1024) /* includes a possible OCR result and terminating NUL */
#define HV_PREVIEW_MAX_BYTES (64 * 1024 * 1024)
#define HV_PREVIEW_FOLDER "Henge Previews "
#define HV_PREVIEW_PATH "/.henge/preview"

/* A copy of an added folder's descriptor, -ENOENT for an ordinary name, or -errno. */
typedef int (*HvPreviewFolder)(const char *name);

/* One shared image, one bounded JPEG in a new Helper-created batch folder.
   A render returns a small JSON receipt (200). A batch timing report returns 204.
   A recognition request returns text as JSON (200) without creating a file. */
int hv_preview_handle(const char *root, HvPreviewFolder extra, const void *body, size_t length,
                      char *reply, size_t capacity);
void hv_preview_monitor(void);

#endif

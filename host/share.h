#ifndef HENGEVM_SHARE_H
#define HENGEVM_SHARE_H

#include <stddef.h>
#include <stdint.h>
#include "preview.h"

/* The Helper can mount this view on demand. Only the guest can reach it. */
#define HV_PHOTO_PATH "/.henge/photos"
#define HV_PHOTO_DISK "Henge Photos"
/* A malloc'd list of NUL-terminated added folder names, ending with an empty name. */
typedef char *(*HvShareFolderNames)(void);

/* What the Mac and the device share: a folder and the clipboard (see share.c). The guest reaches this
   at HV_SHARE_ADDR, port 80, which the network hands to the Unix socket. Returns 0, or -1 if the socket
   can't be made. agent and audio_tool are optional paths to the bundled guest helper and audio script. */
#define HV_SHARE_ADDR "10.0.2.4"
int hv_share_start(const char *folder, const char *socket_path, const char *agent, const char *audio_tool,
                   HvPreviewFolder extra, HvShareFolderNames names);
/* Keep the folder and server, drop the last Mac's clipboard, helper and outstanding polls. */
void hv_share_reset_session(void);

/* A clipboard travels as a list of items: each a type name ("text" UTF-8, "rtf", "png", "url"), a NUL, its length in
   decimal, a NUL, then that many bytes. */
#define HV_CLIP_ITEMS "application/x-henge-clipboard"
int hv_clip_valid(const void *items, size_t n); /* well formed, with at least one item */
int hv_clip_find(const void *items, size_t n, const char *type, const char **data, size_t *len);
char *hv_clip_add(char *items, size_t *n, const char *type, const void *data, size_t len); /* realloc'd list */

/* The device's clipboard, for the guest to pick up: items, or just text. */
void hv_share_set_clipboard_items(const void *items, size_t n);
void hv_share_set_clipboard(const char *text);
/* A user-initiated paste. Send Command-V only after the helper confirms that precise write.
   The ticket is zero on failure. Status is 0 pending, 1 applied, -1 replaced or declined. */
uint64_t hv_share_begin_paste(const char *text);
int hv_share_paste_status(uint64_t ticket);
void hv_share_end_paste(uint64_t ticket);
/* What the guest last copied, once (malloc'd), or NULL if nothing is new: its items, or just its text. */
void *hv_share_take_clipboard_items(size_t *n);
char *hv_share_take_clipboard(void);
/* Seconds since a helper in macOS was last heard from (the menu bar app or the first, clipboard-only one), or -1. */
long hv_share_agent_seen(void);
/* The same for the menu bar app alone, with the version it said it was. */
long hv_share_helper_seen(char *version, size_t n);
/* macOS memory pressure (1 normal, 2 warning, 4 critical) and swap used, or 0 without a recent sample. */
int hv_share_guest_memory(uint32_t *swap_mb);

/* The device's status for the helper's menu: a JSON object, sent to it when it changes. */
void hv_share_set_status(const char *json);
/* "sleepCheck" in the status JSON: one answer per nonzero ticket. Only the initial check
   can tell the helper to request sleep. Input withdraws that permission immediately. */
void hv_share_sleep_check(uint64_t ticket, int allow_sleep);
void hv_share_cancel_sleep(void);
enum { HV_SLEEP_WAITING, HV_SLEEP_CLEAR, HV_SLEEP_SYSTEM, HV_SLEEP_DISPLAY, HV_SLEEP_UNKNOWN };
int hv_share_sleep_answer(void);
/* What the helper asked for since the last call (bits), once: pause the Mac; show or hide Henge's controls on the
   device; hide them by themselves whenever the helper runs, or not. */
#define HV_SHARE_PAUSE 1u
#define HV_SHARE_SHOW_CONTROLS 2u
#define HV_SHARE_HIDE_CONTROLS 4u
#define HV_SHARE_AUTOHIDE_ON 8u
#define HV_SHARE_AUTOHIDE_OFF 16u
unsigned hv_share_take_requests(void);
/* The menu bar app as the guest downloads it (a .tar.gz of Henge Helper.app) and its version. */
void hv_share_set_helper(const char *path, const char *version);

#endif

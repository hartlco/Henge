#ifndef HENGEVM_PLATFORM_H
#define HENGEVM_PLATFORM_H

#include <stdint.h>

/* The identities a Mac reports. A Henge Mac claims to be a Mac Apple shipped -- one of the profiles
   in devices/platform.c, either the ECID's desktop pick or the 14-inch MacBook Pro the picker
   offers -- rather than the firmware's own "Apple Virtual Machine 1" / "VirtualMac2,1" placeholder,
   because macOS, its Setup Assistant and Apple's servers all read the model identifier, the
   product name, the serial and the board serial as one machine's.

   Rocket9876/Henge's GuestIdentity is the same idea; this keeps it in C, where the config region
   and the device tree read it. Every value comes from the machine's ECID -- which is already its
   identity, the disk was installed under it -- so a Mac keeps all of them across boots and no two
   Macs share them. The model is one of the profiles picked from the ECID, the serial is the
   ten-character form Apple has used since 2021 (three for the plant, then seven), and the board
   serial, UUID, model number and MAC follow from the same input.

   There is no SMBIOS on an arm64 Mac. The serial, model and SoC name go to the guest through the
   vmapple config region (devices/cfg.c); the rest are written into the firmware's own device tree
   properties while iBoot runs (host/dt_fixup.c), which is how the firmware hands them to the
   kernel. Nothing on disk changes. */
typedef struct HvPlatformId {
    /* IOPlatformSerialNumber: ten characters in the 2021-and-later shape -- three for the plant,
       then seven -- from Apple's alphabet (no I, no O). */
    char serial[13];
    /* The board serial (MLB): seventeen characters from the same alphabet, following the serial
       (same plant and next two characters) with a check character a recovery server validates. */
    char mlb[18];
    /* IOPlatformUUID, also the device tree's system-id: sixteen bytes, a version 4 UUID's shape
       but derived from the ECID rather than random, so it survives a reboot like a real Mac's. */
    uint8_t uuid[16];
    /* ROM: what macOS reports as the firmware's address, which OpenCore sets to the primary
       Ethernet MAC. Henge's NIC reports that same address (see hv_platform_mac_from_ecid), so
       this is that address and not a second, disagreeing one. */
    uint8_t rom[6];
    /* Model Number: the part number System Information shows beside the model identifier, eleven
       characters with the leading Z of a build-to-order machine. */
    char model_number[12];
    /* The model identifier, in the firmware's thirteen-character slot: "iMac21,1", "Mac13,1",
       "Macmini9,1", "Mac17,13". */
    char model[13];
    /* The product's name, in the firmware's twenty-three-character product-name slot. */
    char product_name[24];
    /* The chip, as the guest's config region carries it ("Apple M1", "Apple M1 Max"). */
    char soc_name[16];
} HvPlatformId;

/* The NIC address this Mac reports: one of Apple's OUIs and three bytes from the ECID. The
   firmware's 02:48:56:4d:00:01 is a locally administered address and the same on every Mac, which
   two Henge Macs on one network both carry. hv_platform_from_ecid stores this same address as
   the ROM. */
void hv_platform_mac_from_ecid(uint64_t ecid, uint8_t out[6]);

/* serial_override (NULL or empty: use the ECID) is --serial, so a Mac named by hand keeps its
   board serial, UUID and model number derived from the name it was given. Same ECID and serial
   always give the same identities. */
void hv_platform_from_ecid(HvPlatformId *out, uint64_t ecid, const uint8_t mac[6], const char *serial_override);

/* The profile a chosen model identifier names: its model, product name and chip go into `out`;
   the serial, board serial, UUID and model number do not change. Returns 1 when the model is one
   this engine knows, 0 and leaves `out` alone otherwise. */
int hv_platform_model(HvPlatformId *out, const char *model);

/* The UUID as macOS writes it: 8-4-4-4-12 upper case, NUL terminated (out holds 37 bytes). */
void hv_platform_uuid_text(const uint8_t uuid[16], char out[37]);

/* 1 when mlb is 17 Apple-alphabet characters with a valid base-34 check character. */
int hv_platform_mlb_valid(const char *mlb);

#endif

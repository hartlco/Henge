#include "platform.h"

#include <stdio.h>
#include <string.h>

#include "serial.h"

/* See platform.h. One identity per machine, not five that can disagree: the serial is the one
   devices/serial.c derives (and that the config region hands the firmware), the model, product
   name and chip are one of Apple's desktop profiles picked from the same ECID, and the board
   serial, UUID, model number and MAC follow from that ECID too.

   Only the shape is Apple's, and the shape is now a Mac Apple actually shipped: a 2021-or-later
   ten-character serial on an iMac21,1 / Mac13,1 / Macmini9,1 with the board serial and part
   number that go with it. Those three are what the ECID picks from. The identity picker can also
   choose the 2026 14-inch MacBook Pro (Mac17,13); that profile is used only when chosen, and its
   model, product name and chip follow the choice. A guest checks the serial's characters and the
   board serial's check character; nothing here tries to make a serial that decodes to its model,
   and Apple's randomized serials do not either. */

static uint64_t mix(uint64_t x) {
    /* splitmix64's finaliser: neighbouring ECIDs must not give neighbouring identities, and an
       ECID's high bits are often zero. */
    x += 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}

static const char alphabet[] = "0123456789ABCDEFGHJKLMNPQRSTUVWXYZ"; /* no I, no O */

/* A character's value in that alphabet -- what macserial's FORMAT.md calls base 34. */
static size_t serial_value(char c) {
    for (size_t i = 0; i < sizeof alphabet - 1; i++)
        if (alphabet[i] == c) return i;
    return 0;
}

/* The Macs a Henge Mac can credibly claim to be: models macOS recognises, desktops only (see
   above), each with the product name and chip its System Information shows. A profile is picked
   from the ECID, so a machine keeps the same Mac across boots; the identifiers fit the firmware's
   model slot (`host/dt_fixup.c` refuses longer ones). */
typedef struct {
    const char *model, *product_name, *soc_name;
} MacProfile;

static const MacProfile profiles[] = {
    {"iMac21,1", "iMac", "Apple M1"},
    {"Mac13,1", "Mac Studio", "Apple M1 Max"},
    {"Macmini9,1", "Mac mini", "Apple M1"},
};

/* A model the user can choose in About This Mac, beyond the three the ECID picks from. The
   identity picker's 2026 14-inch MacBook Pro is a laptop; its chip is the one the model ships
   with. It is only chosen, never picked from the ECID. */
static const MacProfile chosen_profiles[] = {
    {"Mac17,3", "MacBook Air 13\" (M5)", "Apple M5"},
    {"Mac17,4", "MacBook Air 15\" (M5)", "Apple M5"},
    {"Mac17,5", "MacBook Pro 14\" (M5)", "Apple M5"},
    {"Mac17,13", "MacBook Pro 14-inch", "Apple M5 Pro"},
};

/* Apple's registered OUIs, the ones its Macs' Ethernet addresses start with. */
static const uint8_t apple_ouis[][3] = {
    {0x00, 0x03, 0x93}, {0x00, 0x1c, 0xb3}, {0x00, 0x23, 0x32},
    {0x00, 0x25, 0x4b}, {0x00, 0x61, 0x71}, {0x00, 0x86, 0x3b},
};

void hv_platform_mac_from_ecid(uint64_t ecid, uint8_t out[6]) {
    uint64_t m = mix(ecid ^ 0x4d41430000000000ull); /* "MAC" */
    const uint8_t *oui = apple_ouis[m % (sizeof apple_ouis / sizeof apple_ouis[0])];
    out[0] = oui[0], out[1] = oui[1], out[2] = oui[2];
    m /= sizeof apple_ouis / sizeof apple_ouis[0];
    out[3] = (uint8_t)m;
    out[4] = (uint8_t)(m >> 8);
    out[5] = (uint8_t)(m >> 16);
}

/* A string into a fixed slot the firmware defines, cut only if it would not fit. */
static void copy_slot(char *dst, size_t n, const char *src) {
    size_t len = strlen(src);
    if (len >= n) len = n - 1;
    memcpy(dst, src, len);
    dst[len] = 0;
}

void hv_platform_from_ecid(HvPlatformId *out, uint64_t ecid, const uint8_t mac[6], const char *serial_override) {
    memset(out, 0, sizeof *out);
    const MacProfile *p = &profiles[mix(ecid ^ 0x70726f66ull) % (sizeof profiles / sizeof profiles[0])]; /* "prof" */
    copy_slot(out->model, sizeof out->model, p->model);
    copy_slot(out->product_name, sizeof out->product_name, p->product_name);
    copy_slot(out->soc_name, sizeof out->soc_name, p->soc_name);
    if (serial_override && *serial_override) {
        copy_slot(out->serial, sizeof out->serial, serial_override);
    } else {
        char serial[32]; /* serial.c's signature takes a 32-byte buffer: size it as it asks */
        hv_serial_from_ecid(serial, ecid);
        copy_slot(out->serial, sizeof out->serial, serial);
    }
    /* The board serial: the serial's plant and its own next two characters, then twelve more from
       the same alphabet. Seventeen in all, and it follows the serial, so a serial given by hand
       (--serial) takes its board serial with it. The twelve come from their own mix of the ECID:
       taking them from the stream the serial's digits came from made the board the serial with
       three characters shifted in (C07CSCCD3LQT -> C07CSCSCCD3LQTBGD), which a guest that
       compares the two -- and a person reading the log -- sees as one value written twice. */
    uint64_t m = mix(ecid ^ 0x9e3779b97f4a7c15ull);
    memcpy(out->mlb, out->serial, 5);
    for (int i = 5; i < 16; i++) {
        out->mlb[i] = alphabet[m % (sizeof alphabet - 1)];
        m /= sizeof alphabet - 1;
    }
    /* The seventeenth character is the board serial's check character, as macserial's FORMAT.md
       reverse-engineered it for the 17-character format: each character counts as its alphabet
       value, tripled when its index has the same parity as the length, and the total must be a
       multiple of 34. Sixteen characters are made and the last is solved for; index 16 is even and
       the length is odd, so it weighs one and any value can bring the total to zero. A guest that
       checks the shape -- or a recovery server that validates an MLB -- accepts this one. */
    size_t sum = 0;
    for (int i = 0; i < 16; i++) sum += (size_t)((i & 1) ? 3 : 1) * serial_value(out->mlb[i]);
    out->mlb[16] = alphabet[(34 - sum % 34) % 34];
    out->mlb[17] = 0;
    /* The model number: the part number beside the model identifier. Apple's build-to-order part
       numbers start with Z; the ten characters after it come from their own mix of the ECID, so
       the number is stable for the machine and different between machines. Eleven characters from
       the same alphabet, and nothing here decodes them. */
    uint64_t n = mix(ecid ^ 0x4d4f44454c4e4full); /* "MODELN" */
    out->model_number[0] = 'Z';
    for (int i = 1; i < 11; i++) {
        out->model_number[i] = alphabet[n % (sizeof alphabet - 1)];
        n /= sizeof alphabet - 1;
    }
    out->model_number[11] = 0;
    /* A version 4 UUID's shape (the version and variant nibbles set) over derived bytes: a guest
       that parses it as a UUID -- every one that prints IOPlatformUUID does -- reads something
       well formed, and the same bytes come back on the next boot. */
    uint64_t a = mix(ecid ^ 0x5504000000000000ull), b = mix(a ^ 0x9e3779b97f4a7c15ull);
    for (int i = 0; i < 8; i++) out->uuid[i] = (uint8_t)(a >> (i * 8));
    for (int i = 0; i < 8; i++) out->uuid[8 + i] = (uint8_t)(b >> (i * 8));
    out->uuid[6] = (uint8_t)((out->uuid[6] & 0x0f) | 0x40); /* version 4 */
    out->uuid[8] = (uint8_t)((out->uuid[8] & 0x3f) | 0x80); /* RFC 4122 variant */
    memcpy(out->rom, mac, 6);
}

int hv_platform_model(HvPlatformId *out, const char *model) {
    if (!out || !model || !*model) return 0;
    const MacProfile *all[2] = {profiles, chosen_profiles};
    const size_t counts[2] = {sizeof profiles / sizeof profiles[0], sizeof chosen_profiles / sizeof chosen_profiles[0]};
    for (int set = 0; set < 2; set++) {
        for (size_t i = 0; i < counts[set]; i++) {
            if (strcmp(all[set][i].model, model)) continue;
            copy_slot(out->model, sizeof out->model, all[set][i].model);
            copy_slot(out->product_name, sizeof out->product_name, all[set][i].product_name);
            copy_slot(out->soc_name, sizeof out->soc_name, all[set][i].soc_name);
            return 1;
        }
    }
    return 0;
}

int hv_platform_mlb_valid(const char *mlb) {
    if (!mlb) return 0;
    size_t len = strlen(mlb), sum = 0;
    if (len != 17) return 0;
    for (size_t i = 0; i < len; i++) {
        const char *p = strchr(alphabet, mlb[i]);
        if (!p) return 0;
        sum += (size_t)(((i & 1) == (len & 1)) ? 3 : 1) * (size_t)(p - alphabet);
    }
    return sum % 34 == 0;
}

void hv_platform_uuid_text(const uint8_t uuid[16], char out[37]) {
    static const char hex[] = "0123456789ABCDEF";
    int o = 0;
    for (int i = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) out[o++] = '-';
        out[o++] = hex[uuid[i] >> 4];
        out[o++] = hex[uuid[i] & 15];
    }
    out[o] = 0;
}

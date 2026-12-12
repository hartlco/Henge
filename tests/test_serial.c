/* devices/serial.c: the serial a machine reports, derived from its ECID. */
#include "serial.h"

#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

/* Ten characters (the 2021-and-later shape), and only the ones a real serial uses (no I, no O). */
static int well_formed(const char *s) {
    static const char allowed[] = "0123456789ABCDEFGHJKLMNPQRSTUVWXYZ";
    if (strlen(s) != 10) return 0;
    for (const char *p = s; *p; p++)
        if (!strchr(allowed, *p)) return 0;
    return 1;
}

int main(void) {
    char a[32], b[32], c[32];
    memset(a, 0xff, sizeof a);
    hv_serial_from_ecid(a, 0x1234);
    CHECK(well_formed(a));
    CHECK(a[10] == 0); /* the field is read as a C string: nothing after the serial */

    hv_serial_from_ecid(b, 0x1234);
    CHECK(!strcmp(a, b)); /* the same machine keeps its serial across boots */
    hv_serial_from_ecid(c, 0x1235);
    CHECK(strcmp(a, c) != 0); /* neighbouring ECIDs do not give neighbouring serials */
    hv_serial_from_ecid(b, 0);
    CHECK(well_formed(b)); /* ECID 0 still names a machine, rather than an empty serial */

    /* A thousand ECIDs, all different: a collision would be two machines claiming one identity. */
    static char seen[1000][32];
    for (int i = 0; i < 1000; i++) hv_serial_from_ecid(seen[i], (uint64_t)i << 40 | 0xabc);
    int dup = 0;
    for (int i = 0; i < 1000; i++)
        for (int j = i + 1; j < 1000; j++)
            dup += !strcmp(seen[i], seen[j]);
    CHECK(dup == 0);

    printf("serial: %s from ECID 0x1234\n", a);
    return failures != 0;
}

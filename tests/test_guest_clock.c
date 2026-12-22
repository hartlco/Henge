/* The Mac's date after a long pause: read from its commpage, answered over NTP (host/guest_clock.c), and the late jump
   of a running machine's counter (hv_machine_jump_counter). */
#include "dispatch.h"
#include "guest_clock.h"
#include "sysreg.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int failures;
static void check(const char *what, int ok) {
    if (!ok) { fprintf(stderr, "FAIL: %s\n", what); failures++; }
}

static uint8_t got[128];
static uint32_t got_len;
static int answers;
static void answer(const uint8_t *frame, uint32_t len, int to_guest) {
    check("an answer goes to the guest", to_guest && len <= sizeof got);
    memcpy(got, frame, got_len = len);
    answers++;
}

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

static void test_ntp(void) {
    uint8_t f[90] = {0};
    for (int i = 0; i < 12; i++) f[i] = (uint8_t)(i + 1); /* the gateway's address, then the guest's */
    f[12] = 8;
    uint8_t *ip = f + 14, *udp = ip + 20, *q = udp + 8;
    ip[0] = 0x45, ip[3] = 76, ip[9] = 17;
    memcpy(ip + 12, (uint8_t[]){10, 0, 2, 15, 17, 253, 14, 37}, 8);
    udp[0] = 0xc0, udp[1] = 0x12, udp[3] = 123, udp[5] = 56;
    q[0] = 4 << 3 | 3;
    for (int i = 0; i < 8; i++) q[40 + i] = (uint8_t)(0xa0 + i);

    check("another server's request passes by default", !hv_guest_clock_take(f, sizeof f, answer));
    hv_guest_clock_serve(5);
    check("answered after a long pause", hv_guest_clock_take(f, sizeof f, answer) && answers == 1 && hv_guest_clock_served() == 1);
    uint8_t *rip = got + 14, *rudp = rip + 20, *n = rudp + 8;
    check("frame back to the guest", got_len == 90 && !memcmp(got, f + 6, 6) && !memcmp(got + 6, f, 6));
    check("from the server it asked", !memcmp(rip + 12, ip + 16, 4) && !memcmp(rip + 16, ip + 12, 4));
    check("ports swapped", !memcmp(rudp, udp + 2, 2) && !memcmp(rudp + 2, udp, 2));
    uint32_t sum = 0;
    for (int i = 0; i < 20; i += 2) sum += (uint32_t)(rip[i] << 8 | rip[i + 1]);
    check("header checksum", (sum & 0xffff) + (sum >> 16) == 0xffff);
    check("a server's answer, version 4", n[0] == (4 << 3 | 4) && n[1] == 2);
    check("the request's time back", !memcmp(n + 24, q + 40, 8));
    check("the host's time", llabs((long long)rd32(n + 40) - 2208988800ll - (long long)time(NULL)) <= 1 && !memcmp(n + 32, n + 40, 8));

    q[0] = 4 << 3 | 4;
    check("not a request", !hv_guest_clock_take(f, sizeof f, answer));
    q[0] = 4 << 3 | 3, udp[3] = 124;
    check("another port", !hv_guest_clock_take(f, sizeof f, answer));
    udp[3] = 123;
    check("a cut frame", !hv_guest_clock_take(f, sizeof f - 1, answer));
    ip[6] = 0x20;
    check("a fragment", !hv_guest_clock_take(f, sizeof f, answer));
    ip[6] = 0;
    hv_guest_clock_serve(0);
    check("over: passes again", !hv_guest_clock_take(f, sizeof f, answer));
    memcpy(ip + 16, (uint8_t[]){10, 0, 2, 2}, 4);
    check("the host itself always answers", hv_guest_clock_take(f, sizeof f, answer));
}

static HvMachine m;
static HvCpu cpus[3];

/* One process whose only page is the commpage, as macOS maps it: 16 KB pages, 47 bits. */
static void test_read(void) {
    enum { RAM = 0x40000000, PAGE = 0x4000 };
    uint8_t *ram;
    if (posix_memalign((void **)&ram, PAGE, 5 * PAGE) || hv_machine_init(&m, 4 << 20)) exit(1);
    memset(ram, 0, 5 * PAGE);
    hv_machine_add_ram(&m, RAM, 5 * PAGE, ram, 0);
    hv_cpu_reset_index(&cpus[0], &m, 0);
    const uint64_t page = 0xfffffc000ull;
    ((uint64_t *)ram)[page >> 36] = (RAM + PAGE) | 3;
    ((uint64_t *)(ram + PAGE))[page >> 25 & 2047] = (RAM + 2 * PAGE) | 3;
    ((uint64_t *)(ram + 2 * PAGE))[page >> 14 & 2047] = (RAM + 3 * PAGE) | 3ull << 53 | 1 << 11 | 1 << 10 | 3 << 8 | 3 << 6 | 3; /* read only, for EL0 too */
    uint64_t *rec = (uint64_t *)(ram + 3 * PAGE + 0x120);
    int64_t date = 0;
    hv_guest_clock_reset();
    check("no page tables yet: cannot tell", hv_guest_clock_read(&m, &date) == -1);
    cpus[0].tcr_el1 = 17 | 2ull << 14 | 17ull << 16 | 1ull << 30;
    cpus[0].sctlr_el1 |= 1;
    cpus[0].ttbr0_el1 = RAM + 4 * PAGE;
    check("no process on the CPU: cannot tell", hv_guest_clock_read(&m, &date) == -1);
    cpus[0].ttbr0_el1 = RAM;
    check("not a record: cannot tell", hv_guest_clock_read(&m, &date) == -1);
    m.cntvoff = hv_counter() - 1000 * 24000000ull; /* up for 1000 s */
    rec[0] = 990 * 24000000ull, rec[1] = 1700000000, rec[2] = 1ull << 63, rec[3] = 1, rec[4] = 24000000;
    check("read", hv_guest_clock_read(&m, &date) == 0);
    check("ten seconds and a half later", date / 100000000 == 17000000105 || date / 100000000 == 17000000106);
    rec[0] = 0; /* macOS clears it while it sets the date */
    check("being set: cannot tell", hv_guest_clock_read(&m, &date) == -1);
    rec[0] = 995 * 24000000ull, rec[1] = 1800000000, rec[2] = 0;
    cpus[0].ttbr0_el1 = RAM + 4 * PAGE;
    check("found again without a process on the CPU", hv_guest_clock_read(&m, &date) == 0 && date / 1000000000 == 1800000005);
    hv_machine_free(&m);
    memset(&cpus[0], 0, sizeof cpus[0]);
    free(ram);
}

static void *run_cpu(void *cpu) { return (void *)(intptr_t)hv_run(cpu); }

static void test_jump(void) {
    uint32_t *code = aligned_alloc(16384, 16384);
    uint64_t *data = aligned_alloc(16384, 16384);
    if (!code || !data || hv_machine_init(&m, 4 << 20)) exit(1);
    memset(data, 0, 16384);
    const uint32_t loop[] = {0xd5033fdf /* isb */, 0xd53be041 /* mrs x1, cntvct_el0 */, 0xf9000001 /* str x1, [x0] */, 0x17fffffd /* b . - 12 */};
    memcpy(code, loop, sizeof loop);
    hv_machine_add_ram(&m, 0x10000, 16384, code, 1);
    hv_machine_add_ram(&m, 0x20000, 16384, data, 0);
    m.cntvoff = hv_counter();
    pthread_t t[3];
    for (int i = 0; i < 3; i++) {
        hv_cpu_reset_index(&cpus[i], &m, (uint32_t)i);
        cpus[i].cntvoff = m.cntvoff;
        cpus[i].pc = 0x10000;
        cpus[i].x[0] = 0x20000 + 1024u * (unsigned)i;
        pthread_create(&t[i], NULL, run_cpu, &cpus[i]);
    }
    for (int i = 0; i < 3; i++) for (int n = 0; n < 2000 && !__atomic_load_n(&data[128 * i], __ATOMIC_RELAXED); n++) usleep(1000);
    uint64_t off = m.cntvoff, flushes = m.stats.block_flushes;
    const uint64_t hour = 3600 * 24000000ull;
    hv_machine_jump_counter(&m, hour);
    for (int i = 0; i < 3; i++) {
        int n = 0;
        while (n++ < 2000 && __atomic_load_n(&data[128 * i], __ATOMIC_RELAXED) < hour) usleep(1000);
        check("every CPU sees its counter an hour on", data[128 * i] >= hour && data[128 * i] < hour + 60 * 24000000ull);
        check("all by the same step", cpus[i].cntvoff == off - hour);
    }
    check("new CPUs start from it", m.cntvoff == off - hour && !m.counter_jump);
    check("no translation dropped for it", m.stats.block_flushes == flushes);
    hv_machine_halt(&m, HV_HALT_HOST);
    for (int i = 0; i < 3; i++) pthread_join(t[i], NULL);
    hv_machine_free(&m);
}

int main(void) {
    alarm(60);
    test_ntp();
    test_read();
    test_jump();
    printf("guest clock: %d failures\n", failures);
    return failures != 0;
}

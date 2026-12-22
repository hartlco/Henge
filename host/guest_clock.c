/* The Mac's date after a long pause (vm.c lets its counter go on where it stopped, so its date is behind until macOS
   sets it): what the date is, and an answer to the time request macOS makes once its network comes back, so that this
   works with the iPad offline and takes no round trip to a time server.

   The date is read where every macOS process reads it, in the commpage: gettimeofday's record (XNU's
   new_commpage_timeofday_data_t) is a counter value, the date at that moment and the counter's rate. */
#include "guest_clock.h"
#include "dns_proxy.h"
#include "mmu.h"
#include "sysreg.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define COMMPAGE_TIMEOFDAY 0xfffffc120ull
#define TICKS_PER_SEC 24000000ull
#define NTP_UNIX 2208988800ull /* 1900 to 1970 */

static _Atomic uint64_t record_pa; /* the commpage is one physical page, the same in every process */
static _Atomic int64_t serve_until_ms;
static _Atomic int served;

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* ticks, seconds, fraction (1/2^64 s), scale, ticks per second. A walk from another thread can read tables the guest is
   changing, so a record counts only if it makes sense. */
static int read_record(HvMachine *m, uint64_t pa, uint64_t counter, int64_t *unix_ns) {
    const uint64_t *p = hv_phys_ptr(m, pa, 5 * sizeof(uint64_t));
    if (!p) return -1;
    uint64_t r[5], again[5];
    for (int i = 0; i < 5; i++) r[i] = __atomic_load_n(p + i, __ATOMIC_ACQUIRE);
    for (int i = 0; i < 5; i++) again[i] = __atomic_load_n(p + i, __ATOMIC_ACQUIRE);
    if (memcmp(r, again, sizeof r) || r[4] != TICKS_PER_SEC) return -1;
    if (!r[0] || r[0] > counter || r[1] < 1000000000 || r[1] > 100000000000) return 1; /* the record, but cleared: being set */
    uint64_t since = counter - r[0];
    *unix_ns = (int64_t)(r[1] * 1000000000 + (uint64_t)(((unsigned __int128)r[2] * 1000000000) >> 64) + since / 3 * 125);
    return 0;
}

int hv_guest_clock_read(HvMachine *m, int64_t *unix_ns) {
    uint64_t counter = hv_counter() - __atomic_load_n(&m->cntvoff, __ATOMIC_RELAXED);
    uint64_t pa = atomic_load(&record_pa);
    if (pa) {
        int r = read_record(m, pa, counter, unix_ns);
        if (r >= 0) return r ? -1 : 0;
        atomic_store(&record_pa, 0);
    }
    for (int i = 0; i < m->ncpus; i++) {
        HvWalk w;
        if (!m->cpus[i] || m->cpus[i]->off || !(m->cpus[i]->sctlr_el1 & 1)) continue;
        hv_mmu_walk(m->cpus[i], COMMPAGE_TIMEOFDAY, HV_ACC_READ, 0, &w); /* faults while the CPU has no process's tables */
        if (w.fsc || !w.r) continue;
        int r = read_record(m, w.pa, counter, unix_ns);
        if (r < 0) continue;
        atomic_store(&record_pa, w.pa);
        return r ? -1 : 0;
    }
    return -1;
}

void hv_guest_clock_reset(void) {
    atomic_store(&record_pa, 0);
    hv_guest_clock_serve(0);
}

void hv_guest_clock_serve(int seconds) {
    atomic_store(&served, 0);
    atomic_store(&serve_until_ms, seconds > 0 ? now_ms() + (int64_t)seconds * 1000 : 0);
    hv_dns_proxy_time_names(seconds);
}

int hv_guest_clock_served(void) { return atomic_load(&served); }

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static void wr16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8), p[1] = (uint8_t)v; }
static void wr32(uint8_t *p, uint32_t v) { wr16(p, v >> 16), wr16(p + 2, v & 0xffff); }

static void put_time(uint8_t *p, const struct timespec *t) {
    wr32(p, (uint32_t)((uint64_t)t->tv_sec + NTP_UNIX));
    wr32(p + 4, (uint32_t)(((uint64_t)t->tv_nsec << 32) / 1000000000));
}

int hv_guest_clock_take(const uint8_t *f, uint32_t len, void (*send)(const uint8_t *frame, uint32_t len, int to_guest)) {
    enum { IP = 14, NTP_LEN = 48 };
    if (len < IP + 20 + 8 + NTP_LEN || f[12] != 0x08 || f[13] != 0x00) return 0;
    const uint8_t *ip = f + IP;
    uint32_t ihl = (uint32_t)(ip[0] & 15) * 4;
    if ((ip[0] >> 4) != 4 || ihl < 20 || ip[9] != 17 || (rd16(ip + 6) & 0x3fff)) return 0;
    uint32_t iplen = rd16(ip + 2);
    if (iplen > len - IP || iplen < ihl + 8 + NTP_LEN) return 0;
    const uint8_t *udp = ip + ihl, *q = udp + 8;
    if (rd16(udp + 2) != 123 || rd16(udp + 4) < 8 + NTP_LEN) return 0;
    if (ip[16] >= 224) return 0;
    int version = (q[0] >> 3) & 7;
    if ((q[0] & 7) != 3 || version < 3 || version > 4) return 0; /* a client's request */
    static const uint8_t host[4] = {10, 0, 2, 2};
    if (memcmp(ip + 16, host, 4) && now_ms() >= atomic_load(&serve_until_ms)) return 0;

    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    uint8_t r[IP + 20 + 8 + NTP_LEN] = {0};
    memcpy(r, f + 6, 6);
    memcpy(r + 6, f, 6);
    r[12] = 0x08;
    uint8_t *rip = r + IP, *rudp = rip + 20, *n = rudp + 8;
    rip[0] = 0x45;
    wr16(rip + 2, 20 + 8 + NTP_LEN);
    rip[8] = 64, rip[9] = 17;
    memcpy(rip + 12, ip + 16, 4); /* from the server it asked */
    memcpy(rip + 16, ip + 12, 4);
    uint32_t sum = 0;
    for (int i = 0; i < 20; i += 2) sum += rd16(rip + i);
    while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
    wr16(rip + 10, ~sum & 0xffff);
    memcpy(rudp, udp + 2, 2);
    memcpy(rudp + 2, udp, 2);
    wr16(rudp + 4, 8 + NTP_LEN); /* no UDP checksum: allowed over IPv4 */
    n[0] = (uint8_t)(version << 3 | 4); /* a server's answer, no leap second */
    n[1] = 2;                           /* a server that has its time from another */
    n[2] = q[2];
    n[3] = (uint8_t)-20;                /* read to about a microsecond */
    wr32(n + 8, 0x42);                  /* off by a millisecond at most, of 1/65536 s */
    memcpy(n + 12, host, 4);
    put_time(n + 16, &(struct timespec){now.tv_sec - 16, 0});
    memcpy(n + 24, q + 40, 8); /* the request's own time, back */
    put_time(n + 32, &now);
    put_time(n + 40, &now);
    atomic_fetch_add(&served, 1);
    send(r, sizeof r, 1);
    return 1;
}

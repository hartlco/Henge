#include "virtio_power.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define STATEQ 0
#define MSG_STATE 1
#define MSG_LEN 12
#define FILE_EVERY_NS 3000000000ull

/* The host's battery, kept apart from any machine: the app may tell it before a Mac starts, and it stays for the next. */
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static struct {
    double percent;
    uint8_t plugged, charging, full;
    uint32_t count; /* states set so far; 0 = none */
} now;
static const char *lab_file;
static uint64_t file_read_at;

static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

void hv_power_set(double percent, int plugged, int charging, int full) {
    if (isnan(percent)) return;
    percent = percent < 0 ? 0 : percent > 100 ? 100 : percent;
    pthread_mutex_lock(&mu);
    if (!now.count || now.percent != percent || now.plugged != !!plugged || now.charging != !!charging || now.full != !!full) {
        now.percent = percent;
        now.plugged = !!plugged, now.charging = !!charging, now.full = !!full;
        now.count++;
    }
    pthread_mutex_unlock(&mu);
}

/* "PERCENT[,unplugged|charging|full|plugged]" */
static int set_from_text(const char *text) {
    char *end;
    double percent = strtod(text, &end);
    if (end == text) return -1;
    const char *state = *end == ',' ? end + 1 : "unplugged";
    int charging = !strncmp(state, "charging", 8), full = !strncmp(state, "full", 4);
    int plugged = charging || full || !strncmp(state, "plugged", 7);
    hv_power_set(percent, plugged, charging, full);
    return 0;
}

int hv_power_from_env(void) {
    const char *fixed = getenv("HV_BATTERY");
    lab_file = getenv("HV_BATTERY_FILE");
    if (fixed && set_from_text(fixed)) fprintf(stderr, "hengevm: battery: HV_BATTERY=%s isn't PERCENT[,unplugged|charging|full|plugged]\n", fixed);
    return fixed || lab_file;
}

static void read_lab_file(void) {
    uint64_t t = now_ns();
    if (!lab_file || (file_read_at && t - file_read_at < FILE_EVERY_NS)) return;
    file_read_at = t;
    FILE *f = fopen(lab_file, "r");
    if (!f) return;
    char line[64];
    if (fgets(line, sizeof line, f)) set_from_text(line);
    fclose(f);
}

/* Hand the driver the newest state, in the buffer it keeps on the queue (none there: it is still reading the last
   one; the next tick tries again). */
static void deliver(HvVirtioPower *p) {
    HvVirtio *v = &p->vio;
    if (!(v->status & 4) || !v->q[STATEQ].enabled) return; /* the driver isn't running */
    pthread_mutex_lock(&mu);
    double percent = now.percent;
    uint8_t plugged = now.plugged, charging = now.charging, full = now.full;
    uint32_t count = now.count;
    pthread_mutex_unlock(&mu);
    if (!count || count == p->sent) return;
    HvVirtqElem e;
    if (hv_virtq_pop(v, STATEQ, &e) <= 0) return;
    uint8_t msg[MSG_LEN] = {MSG_STATE};
    memcpy(msg + 1, &percent, 8);
    msg[9] = plugged, msg[10] = charging, msg[11] = full;
    uint32_t n = hv_virtq_writable(&e) >= MSG_LEN ? hv_virtq_write(v, &e, 0, msg, MSG_LEN) : 0;
    hv_virtq_push(v, STATEQ, &e, n);
    hv_virtio_interrupt(v);
    if (!n) {
        fprintf(stderr, "hengevm: battery: the Mac's buffer is too small for a state (%u bytes)\n", hv_virtq_writable(&e));
        return;
    }
    p->sent = count;
    p->messages++;
    fprintf(stderr, "hengevm: battery: the Mac sees %.0f%%, %s\n", percent,
            full ? "plugged in, fully charged" : charging ? "charging" : plugged ? "plugged in, not charging" : "on battery");
}

static void notify(HvVirtio *v, int q) {
    if (q == STATEQ) deliver(v->dev);
}

static void on_reset(HvVirtio *v) {
    ((HvVirtioPower *)v->dev)->sent = 0; /* a driver that starts again has nothing yet */
}

HvVirtioPower *hv_virtio_power_create(HvMachine *m, HvPcie *bus) {
    HvVirtioPower *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    HvVirtio *v = &p->vio;
    /* Apple's IDs (vendor, device and subsystem 0x106b:0x1a07); AppleVirtIOPCITransport matches on them. */
    hv_virtio_init(v, m, 0, 0x088000, 1, 0); /* other system peripheral; VERSION_1 only */
    v->pci.config[0] = 0x6b, v->pci.config[1] = 0x10;
    v->pci.config[2] = 0x07, v->pci.config[3] = 0x1a;
    v->pci.config[0x2c] = 0x6b, v->pci.config[0x2d] = 0x10;
    v->pci.config[0x2e] = 0x07, v->pci.config[0x2f] = 0x1a;
    v->config[0] = 0; /* a battery */
    v->config_len = 1;
    v->dev = p;
    v->notify = notify;
    v->on_reset = on_reset;
    if (hv_pcie_attach(bus, &v->pci) < 0) return free(p), NULL;
    /* Nothing told yet: plugged in and full, not the driver's own start (on battery), so that no power policy for a
       battery runs on a guess. */
    pthread_mutex_lock(&mu);
    int told = now.count != 0;
    pthread_mutex_unlock(&mu);
    if (!told) hv_power_set(100, 1, 0, 1);
    return p;
}

void hv_virtio_power_poll(HvVirtioPower *p) {
    if (!p) return;
    read_lab_file();
    deliver(p);
}

void hv_virtio_power_restored(HvVirtioPower *p) {
    if (p) p->sent = 0;
}

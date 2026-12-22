/* The guest's network: user-mode NAT through libslirp (as QEMU's -netdev user),
   so it needs no root and no entitlement. 10.0.2.0/24: the host is 10.0.2.2,
   DNS 10.0.2.3, the guest gets 10.0.2.15 by DHCP. DNS over UDP is answered through the
   host's own resolver (dns_proxy.c), not libslirp's choice of name server.

   libslirp is not thread-safe, so it lives on one thread with its sockets and
   timers. Frames the guest sends are queued to it (and the thread woken through
   a pipe); frames for the guest are queued the other way and handed to the
   virtio-net device on the CPU thread (hv_net_poll), which may only take them
   when the guest has posted receive buffers. */
#include "net_slirp.h"
#include "net_wait.h"
#include "dns_proxy.h"
#include "guest_clock.h"
#include "share.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <libslirp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define QUEUE 512
#define MAX_FRAME 65550
#define MAX_TIMERS 64

typedef struct Frame {
    uint32_t len;
    uint8_t *data;
} Frame;

typedef struct Queue {
    Frame f[QUEUE];
    uint32_t head, tail;
    pthread_mutex_t mu;
} Queue;

typedef struct Timer {
    int used;
    SlirpTimerId id;
    void *cb_opaque;
    int64_t expire_ms; /* -1: not armed */
} Timer;

static Slirp *slirp;
static HvVirtioNet *net;
static HvMachine *machine;
static Queue to_guest, to_host;
static int rx_wake_pending; /* under to_guest.mu */
static int wake_pipe[2] = {-1, -1};
static pthread_t network_thread;
static int thread_started, queues_initialized;
static _Atomic int stopping;
static Timer timers[MAX_TIMERS];
static struct pollfd pfds[HV_NET_MAX_POLL];
static int npfd;
static HvNetWaitStats wait_stats;
uint64_t hv_net_tx_frames, hv_net_rx_frames;

/* What reaches the internet (issue #19): frames to and from addresses outside 10.0.2.0/24, so not the shared folder,
   the Helper's channel or DNS (counted by dns_proxy.c), and radio wakes, an internet frame after RADIO_QUIET_MS
   without one: the iPad's Wi-Fi is back in power save well within that. Multicast and broadcast are left out: they
   are the guest's Bonjour, which an iPad app can't send without the multicast entitlement. Sends are counted on the
   CPU thread, arrivals on the network thread. */
#define RADIO_QUIET_MS 2000
static _Atomic uint64_t inet_frames[2], inet_bytes[2], inet_wakes;
static _Atomic int64_t inet_last_ms = -RADIO_QUIET_MS - 1;

static char share_socket[256];

void hv_net_set_share_socket(const char *path) {
    snprintf(share_socket, sizeof share_socket, "%s", path ? path : "");
}

enum PushResult { PUSH_DROPPED, PUSH_APPENDED, PUSH_FIRST };

static enum PushResult push_locked(Queue *q, const uint8_t *data, uint32_t len) {
    uint32_t depth = q->tail - q->head;
    enum PushResult result = PUSH_DROPPED;
    if (depth < QUEUE) {
        Frame *f = &q->f[q->tail % QUEUE];
        f->data = malloc(len);
        if (f->data) {
            memcpy(f->data, data, len);
            f->len = len;
            q->tail++;
            result = depth ? PUSH_APPENDED : PUSH_FIRST;
        }
    }
    return result;
}

/* HV_NET_LOG: one line per frame (ethertype, IP protocol, ports). */
static void log_frame(const char *dir, const uint8_t *p, uint32_t len) {
    static int on = -1;
    if (on < 0) on = getenv("HV_NET_LOG") != NULL;
    if (!on || len < 14) return;
    unsigned et = p[12] << 8 | p[13];
    if (et == 0x0800 && len >= 34) {
        unsigned ihl = (p[14] & 15) * 4, proto = p[23];
        unsigned sp = 0, dp = 0;
        if ((proto == 6 || proto == 17) && len >= 14 + ihl + 4) {
            sp = p[14 + ihl] << 8 | p[15 + ihl];
            dp = p[16 + ihl] << 8 | p[17 + ihl];
        }
        fprintf(stderr, "net %s ipv4 %u.%u.%u.%u:%u -> %u.%u.%u.%u:%u proto %u len %u\n", dir, p[26], p[27], p[28],
                p[29], sp, p[30], p[31], p[32], p[33], dp, proto, len);
    } else {
        fprintf(stderr, "net %s ethertype %#06x len %u\n", dir, et, len);
    }
}

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void count_internet(const uint8_t *p, uint32_t len, int sent) {
    if (len < 34 || p[12] != 0x08 || p[13] != 0x00) return;
    const uint8_t *remote = p + (sent ? 30 : 26); /* a send's destination, an arrival's source */
    if ((remote[0] == 10 && remote[1] == 0 && remote[2] == 2) || remote[0] >= 224) return;
    atomic_fetch_add_explicit(&inet_frames[sent], 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&inet_bytes[sent], len, memory_order_relaxed);
    int64_t now = now_ms(), last = atomic_exchange_explicit(&inet_last_ms, now, memory_order_relaxed);
    if (now - last > RADIO_QUIET_MS) atomic_fetch_add_explicit(&inet_wakes, 1, memory_order_relaxed);
}

void hv_net_internet(HvNetInternet *out) {
    for (int i = 0; i < 2; i++) {
        out->frames[i] = atomic_load_explicit(&inet_frames[i], memory_order_relaxed);
        out->bytes[i] = atomic_load_explicit(&inet_bytes[i], memory_order_relaxed);
    }
    out->wakes = atomic_load_explicit(&inet_wakes, memory_order_relaxed);
}

/* The network thread wakes CPU 0 once its round is over rather than at its first frame for the guest. Woken at
   once, CPU 0 took the first few of a burst libslirp was still writing (3 to 10 frames a wake in a 73 MB/s download
   on the iPad), and each batch became a receive buffer of its own: an interrupt and a pass through the guest's
   driver and TCP. HV_NET_RX_NOW=1: wake at the first frame, as before. */
static __thread int on_net_thread;
static int rx_wake_deferred; /* network thread only */

static int rx_wake_now(void) {
    static int now = -1;
    if (now < 0) now = getenv("HV_NET_RX_NOW") != NULL;
    return now;
}

/* One outstanding wake is enough to get CPU 0 to poll the receive queue. */
static void enqueue_to_guest(const uint8_t *data, uint32_t len) {
    pthread_mutex_lock(&to_guest.mu);
    int wake = push_locked(&to_guest, data, len) && !rx_wake_pending;
    if (wake) rx_wake_pending = 1;
    pthread_mutex_unlock(&to_guest.mu);
    if (!wake) return;
    if (on_net_thread && !rx_wake_now()) rx_wake_deferred = 1;
    else hv_machine_wake(machine);
}

static void wake_for_round(void) {
    if (!rx_wake_deferred) return;
    rx_wake_deferred = 0;
    hv_machine_wake(machine);
}

/* ---- slirp callbacks (all on the network thread) ---- */

static slirp_ssize_t send_packet(const void *buf, size_t len, void *opaque) {
    (void)opaque;
    if (len > MAX_FRAME) return (slirp_ssize_t)len;
    log_frame("rx", buf, (uint32_t)len);
    count_internet(buf, (uint32_t)len, 0);
    enqueue_to_guest(buf, (uint32_t)len);
    return (slirp_ssize_t)len;
}

static void guest_error(const char *msg, void *opaque) {
    (void)opaque;
    fprintf(stderr, "hengevm: net: %s\n", msg);
}

static int64_t clock_get_ns(void *opaque) {
    (void)opaque;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static void *timer_new_opaque(SlirpTimerId id, void *cb_opaque, void *opaque) {
    (void)opaque;
    for (int i = 0; i < MAX_TIMERS; i++)
        if (!timers[i].used) {
            timers[i] = (Timer){1, id, cb_opaque, -1};
            return &timers[i];
        }
    return NULL;
}

static void timer_free(void *timer, void *opaque) {
    (void)opaque;
    if (timer) ((Timer *)timer)->used = 0;
}

static void timer_mod(void *timer, int64_t expire_ms, void *opaque) {
    (void)opaque;
    if (timer) ((Timer *)timer)->expire_ms = expire_ms;
}

static void register_poll_socket(slirp_os_socket fd, void *opaque) {
    (void)opaque;
    hv_net_wait_reset(); /* a new socket can reuse an old descriptor number */
    int buf = 1 << 20;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf, sizeof(buf));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buf, sizeof(buf));
}

static void unregister_poll_socket(slirp_os_socket fd, void *opaque) {
    (void)fd, (void)opaque;
    hv_net_wait_reset();
}

static void notify(void *opaque) {
    (void)opaque;
    char c = 0;
    while (write(wake_pipe[1], &c, 1) < 0 && errno == EINTR) {}
}

/* The worker drains to_host until empty. Its first frame wakes poll(). */
static void enqueue_to_host(const uint8_t *frame, uint32_t len) {
    pthread_mutex_lock(&to_host.mu);
    enum PushResult result = push_locked(&to_host, frame, len);
    pthread_mutex_unlock(&to_host.mu);
    if (result == PUSH_FIRST) notify(NULL);
}

static int add_poll(slirp_os_socket fd, int events, void *opaque) {
    (void)opaque;
    if (npfd == HV_NET_MAX_POLL) return -1;
    short ev = 0;
    if (events & SLIRP_POLL_IN) ev |= POLLIN;
    if (events & SLIRP_POLL_OUT) ev |= POLLOUT;
    if (events & SLIRP_POLL_PRI) ev |= POLLPRI;
    pfds[npfd] = (struct pollfd){fd, ev, 0};
    return npfd++;
}

static int get_revents(int idx, void *opaque) {
    (void)opaque;
    short r = pfds[idx].revents;
    int ev = 0;
    if (r & POLLIN) ev |= SLIRP_POLL_IN;
    if (r & POLLOUT) ev |= SLIRP_POLL_OUT;
    if (r & POLLPRI) ev |= SLIRP_POLL_PRI;
    if (r & POLLERR) ev |= SLIRP_POLL_ERR;
    if (r & POLLHUP) ev |= SLIRP_POLL_HUP;
    return ev;
}

static const SlirpCb callbacks = {
    .send_packet = send_packet,
    .guest_error = guest_error,
    .clock_get_ns = clock_get_ns,
    .timer_free = timer_free,
    .timer_mod = timer_mod,
    .notify = notify,
    .timer_new_opaque = timer_new_opaque,
    .register_poll_socket = register_poll_socket,
    .unregister_poll_socket = unregister_poll_socket,
};

/* ---- the network thread ---- */

static void *net_thread(void *unused) {
    (void)unused;
    on_net_thread = 1;
    while (!atomic_load(&stopping)) {
        uint32_t timeout = 1000;
        int64_t now = now_ms();
        for (int i = 0; i < MAX_TIMERS; i++)
            if (timers[i].used && timers[i].expire_ms >= 0) {
                int64_t left = timers[i].expire_ms - now;
                if (left < 0) left = 0;
                if ((uint64_t)left < timeout) timeout = (uint32_t)left;
            }
        npfd = 0;
        pfds[npfd++] = (struct pollfd){wake_pipe[0], POLLIN, 0};
        slirp_pollfds_fill_socket(slirp, &timeout, add_poll, NULL);
        int r = hv_net_wait(pfds, npfd, (int)timeout, &wait_stats);
        if (pfds[0].revents & POLLIN) {
            char buf[64];
            /* A short read drains the pending wakes. A later write wakes poll again. */
            ssize_t n;
            do {
                n = read(wake_pipe[0], buf, sizeof buf);
            } while (n == sizeof buf || (n < 0 && errno == EINTR));
        }
        slirp_pollfds_poll(slirp, r < 0, get_revents, NULL);
        now = now_ms();
        for (int i = 0; i < MAX_TIMERS; i++)
            if (timers[i].used && timers[i].expire_ms >= 0 && timers[i].expire_ms <= now) {
                timers[i].expire_ms = -1;
                slirp_handle_timer(slirp, timers[i].id, timers[i].cb_opaque);
            }
        /* What the guest sent since. */
        for (;;) {
            pthread_mutex_lock(&to_host.mu);
            Frame f = {0, NULL};
            if (to_host.head != to_host.tail) f = to_host.f[to_host.head++ % QUEUE];
            pthread_mutex_unlock(&to_host.mu);
            if (!f.data) break;
            slirp_input(slirp, f.data, (int)f.len);
            free(f.data);
        }
        wake_for_round();
    }
    return NULL;
}

/* A DNS lookup's thread (dns_proxy.c), or the CPU's own for a time request (guest_clock.c): the answer for the guest,
   or the query back for libslirp. */
static void dns_send(const uint8_t *frame, uint32_t len, int guest) {
    if (guest) {
        log_frame("rx dns", frame, len);
        enqueue_to_guest(frame, len);
    } else enqueue_to_host(frame, len);
}

/* CPU thread: the guest sent a frame. */
static void transmit(void *opaque, const uint8_t *frame, uint32_t len) {
    (void)opaque;
    hv_net_tx_frames++;
    log_frame("tx", frame, len);
    count_internet(frame, len, 1);
    if (hv_guest_clock_take(frame, len, dns_send) || hv_dns_proxy_take(frame, len, dns_send)) return;
    enqueue_to_host(frame, len);
}

void hv_net_poll(void) {
    if (!net) return;
    enum { BATCH = 64 }; /* more than a 64 KB receive buffer's worth of full segments, so a burst fills one */
    for (;;) {
        const uint8_t *frames[BATCH];
        uint8_t *ptrs[BATCH];
        uint32_t lens[BATCH];
        int n = 0;
        pthread_mutex_lock(&to_guest.mu);
        /* Rearm even if the guest is out of buffers. The next arrival can wake it again. */
        rx_wake_pending = 0;
        uint32_t h = to_guest.head, t = to_guest.tail;
        while (h != t && n < BATCH) {
            Frame f = to_guest.f[h % QUEUE];
            frames[n] = f.data;
            ptrs[n] = f.data;
            lens[n] = f.len;
            n++;
            h++;
        }
        pthread_mutex_unlock(&to_guest.mu);
        if (!n) return;
        int sent = hv_virtio_net_receive_batch(net, frames, lens, n);
        if (sent <= 0) return; /* no buffer posted yet: try again later */
        hv_net_rx_frames += (uint32_t)sent;
        pthread_mutex_lock(&to_guest.mu);
        to_guest.head += (uint32_t)sent;
        pthread_mutex_unlock(&to_guest.mu);
        for (int i = 0; i < sent; i++) free(ptrs[i]);
        if (sent < n) return;
    }
}

int hv_net_attach(HvMachine *m, HvVirtioNet *n, int share_enabled) {
    if (machine) return -1;
    machine = m;
    atomic_store(&stopping, 0);
    hv_dns_proxy_start();
    hv_net_tx_frames = hv_net_rx_frames = 0;
    for (int i = 0; i < 2; i++) atomic_store(&inet_frames[i], 0), atomic_store(&inet_bytes[i], 0);
    atomic_store(&inet_wakes, 0);
    atomic_store(&inet_last_ms, -RADIO_QUIET_MS - 1);
    wait_stats = (HvNetWaitStats){0};
    rx_wake_pending = 0;
    pthread_mutex_init(&to_guest.mu, NULL);
    pthread_mutex_init(&to_host.mu, NULL);
    queues_initialized = 1;
    if (pipe(wake_pipe) != 0) { hv_net_detach(); return -1; }
    fcntl(wake_pipe[0], F_SETFL, O_NONBLOCK);
    fcntl(wake_pipe[1], F_SETFL, O_NONBLOCK);
    SlirpConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.version = 6; /* below 6 it calls the old register_poll_fd, which we leave unset */
    cfg.in_enabled = true;
    inet_pton(AF_INET, "10.0.2.0", &cfg.vnetwork);
    inet_pton(AF_INET, "255.255.255.0", &cfg.vnetmask);
    inet_pton(AF_INET, "10.0.2.2", &cfg.vhost);
    inet_pton(AF_INET, "10.0.2.15", &cfg.vdhcp_start);
    inet_pton(AF_INET, "10.0.2.3", &cfg.vnameserver);
    cfg.vhostname = "hengevm";
    cfg.if_mtu = 1500;
    cfg.if_mru = 1500;
    slirp = slirp_new(&cfg, &callbacks, NULL);
    if (!slirp) { hv_net_detach(); return -1; }
    if (getenv("HV_NET_FWD")) { /* debugging: "hostport:guestport", from this Mac's loopback into the guest */
        int hp, gp;
        struct in_addr h, g;
        if (sscanf(getenv("HV_NET_FWD"), "%d:%d", &hp, &gp) == 2) {
            inet_pton(AF_INET, "127.0.0.1", &h);
            inet_pton(AF_INET, "10.0.2.15", &g);
            if (slirp_add_hostfwd(slirp, 0, h, hp, g, gp) != 0) fprintf(stderr, "hengevm: no forward for port %d\n", hp);
        }
    }
    if (share_enabled && share_socket[0]) { /* 10.0.2.4:80 is the shared folder and clipboard: see share.c */
        struct in_addr addr;
        inet_pton(AF_INET, HV_SHARE_ADDR, &addr);
        if (slirp_add_unix(slirp, share_socket, &addr, 80) != 0) fprintf(stderr, "hengevm: net: no route to the shared folder\n");
    }
    net = n;
    n->transmit = transmit;
    if (pthread_create(&network_thread, NULL, net_thread, NULL) != 0) { hv_net_detach(); return -1; }
    thread_started = 1;
    return 0;
}

void hv_net_detach(void) {
    atomic_store(&stopping, 1);
    hv_dns_proxy_stop();
    if (thread_started) {
        char byte = 0;
        (void)!write(wake_pipe[1], &byte, 1);
        pthread_join(network_thread, NULL);
        thread_started = 0;
    }
    if (net) {
        net->transmit = NULL;
        if (machine->stats_interval && net->rx_frames)
            fprintf(stderr, "hengevm: network delivered %llu Ethernet frames in %llu guest receive buffers, "
                    "peak %d host sockets, reused subscriptions for %llu of %llu waits; sent %llu frames, "
                    "%llu checksummed here, %llu of many segments\n",
                    (unsigned long long)net->rx_frames, (unsigned long long)net->rx_buffers, wait_stats.peak_sockets,
                    (unsigned long long)wait_stats.reused, (unsigned long long)wait_stats.waits,
                    (unsigned long long)net->tx_frames, (unsigned long long)net->tx_checksums,
                    (unsigned long long)net->tx_joined);
        if (machine->stats_interval) {
            HvNetInternet in;
            hv_net_internet(&in);
            fprintf(stderr, "hengevm: internet: %llu frames sent (%llu bytes), %llu received (%llu bytes), %llu radio wakes\n",
                    (unsigned long long)in.frames[1], (unsigned long long)in.bytes[1], (unsigned long long)in.frames[0],
                    (unsigned long long)in.bytes[0], (unsigned long long)in.wakes);
        }
    }
    if (slirp) slirp_cleanup(slirp);
    slirp = NULL;
    hv_net_wait_reset();
    if (queues_initialized) {
        Queue *queues[] = {&to_guest, &to_host};
        for (int i = 0; i < 2; i++) {
            Queue *q = queues[i];
            while (q->head != q->tail) free(q->f[q->head++ % QUEUE].data);
            pthread_mutex_destroy(&q->mu);
            memset(q, 0, sizeof *q);
        }
        queues_initialized = 0;
    }
    for (int i = 0; i < 2; i++) {
        if (wake_pipe[i] >= 0) close(wake_pipe[i]);
        wake_pipe[i] = -1;
    }
    memset(timers, 0, sizeof timers);
    net = NULL;
    machine = NULL;
}

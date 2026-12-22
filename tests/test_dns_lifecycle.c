#include "dns_proxy.h"
#include "machine.h"
#include <dns_sd.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* A controllable host resolver: exercise cancellation and callback ordering
   without depending on DNS servers or their response times. */
typedef struct {
    int pipe[2];
    DNSServiceQueryRecordReply callback;
    void *context;
} Resolver;
static atomic_int immediate, active, started, sent, block_send, release_send, stopped;
static atomic_int fail_lookup;
static int failures;
/* The standalone resolver test supplies the engine's runtime settings. */
int hv_knob[HV_K_COUNT];

DNSServiceErrorType DNSServiceQueryRecord(DNSServiceRef *ref, DNSServiceFlags flags,
        uint32_t interface, const char *name, uint16_t type, uint16_t cls,
        DNSServiceQueryRecordReply callback, void *context) {
    (void)flags; (void)interface; (void)name; (void)type; (void)cls;
    Resolver *r = calloc(1, sizeof *r);
    if (!r || pipe(r->pipe)) exit(1);
    r->callback = callback;
    r->context = context;
    *ref = (DNSServiceRef)r;
    atomic_fetch_add(&active, 1);
    if (atomic_load(&immediate)) (void)!write(r->pipe[1], "x", 1);
    atomic_fetch_add(&started, 1);
    return kDNSServiceErr_NoError;
}
int DNSServiceRefSockFD(DNSServiceRef ref) { return ((Resolver *)ref)->pipe[0]; }
DNSServiceErrorType DNSServiceProcessResult(DNSServiceRef ref) {
    Resolver *r = (Resolver *)ref;
    char byte;
    (void)!read(r->pipe[0], &byte, 1);
    if (atomic_load(&fail_lookup)) return kDNSServiceErr_Unknown;
    uint8_t address[] = {127, 0, 0, 1};
    r->callback(ref, kDNSServiceFlagsAdd, 0, kDNSServiceErr_NoError,
                "shutdown.test.", 1, 1, sizeof address, address, 60, r->context);
    return kDNSServiceErr_NoError;
}
void DNSServiceRefDeallocate(DNSServiceRef ref) {
    Resolver *r = (Resolver *)ref;
    close(r->pipe[0]); close(r->pipe[1]); free(r);
    atomic_fetch_sub(&active, 1);
}
static uint8_t last[256];
static uint32_t last_len;
static void send_frame(const uint8_t *frame, uint32_t len, int to_guest) {
    if (!to_guest || len < 54 || !(frame[44] & 0x80)) exit(1);
    if (len <= sizeof last) memcpy(last, frame, last_len = len);
    atomic_fetch_add(&sent, 1);
    while (atomic_load(&block_send) && !atomic_load(&release_send)) usleep(1000);
}
static void check(const char *what, int ok) {
    if (!ok) { fprintf(stderr, "FAIL: %s\n", what); failures++; }
}
static void wait_for(atomic_int *value, int target) {
    for (int i = 0; i < 2000 && atomic_load(value) < target; i++) usleep(1000);
    if (atomic_load(value) < target) { fprintf(stderr, "Timed out waiting for resolver\n"); exit(1); }
}
static void query_reply(const uint8_t *packet, uint32_t len) {
    int target = atomic_load(&sent) + 1;
    int accepted = hv_dns_proxy_take(packet, len, send_frame);
    check("resolver accepts query", accepted);
    if (accepted) wait_for(&sent, target);
}
static void *stop(void *unused) {
    (void)unused;
    hv_dns_proxy_stop();
    atomic_store(&stopped, 1);
    return NULL;
}
int main(void) {
    alarm(10);
    uint8_t packet[96] = {0};
    uint8_t *ip = packet + 14, *udp = ip + 20, *dns = udp + 8;
    const uint8_t question[] = {8,'s','h','u','t','d','o','w','n',4,'t','e','s','t',0,0,1,0,1};
    unsigned dnslen = 12 + sizeof question, iplen = 20 + 8 + dnslen;
    packet[12] = 8;
    ip[0] = 0x45; ip[3] = iplen; ip[9] = 17;
    ip[12] = 10; ip[14] = 2; ip[15] = 15;
    ip[16] = 10; ip[18] = 2; ip[19] = 3;
    udp[0] = 0x80; udp[3] = 53; udp[5] = 8 + dnslen;
    dns[0] = 1; dns[2] = 1; dns[5] = 1;
    memcpy(dns + 12, question, sizeof question);

    check("disabled DNS proxy passes queries through", !hv_dns_proxy_take(packet, 14 + iplen, send_frame));
    hv_knob[HV_K_DNSPROXY] = 1;
    hv_dns_proxy_start();
    check("pending query accepted", hv_dns_proxy_take(packet, 14 + iplen, send_frame));
    wait_for(&started, 1);
    hv_dns_proxy_stop();
    check("pending resolver released", atomic_load(&active) == 0);
    check("cancelled reply not delivered", atomic_load(&sent) == 0);
    check("stopped session rejects queries", !hv_dns_proxy_take(packet, 14 + iplen, send_frame));
    uint64_t answered, handed_back, timed_out;
    hv_dns_proxy_stats(&answered, &handed_back, &timed_out);
    check("shutdown cancellation is not a resolver failure", timed_out == 0 && hv_dns_proxy_on());

    hv_dns_proxy_start();
    atomic_store(&immediate, 1);
    atomic_store(&block_send, 1);
    check("new session accepts query", hv_dns_proxy_take(packet, 14 + iplen, send_frame));
    wait_for(&sent, 1);
    pthread_t thread;
    if (pthread_create(&thread, NULL, stop, NULL)) return 1;
    usleep(20000);
    check("stop waits for callback to finish", !atomic_load(&stopped));
    atomic_store(&release_send, 1);
    pthread_join(thread, NULL);
    check("callback drained", atomic_load(&stopped) && atomic_load(&active) == 0);

    hv_dns_proxy_start();
    atomic_store(&block_send, 0);
    check("DNS works after restart", hv_dns_proxy_take(packet, 14 + iplen, send_frame));
    wait_for(&sent, 2);
    hv_dns_proxy_stop();
    check("new resolver released", atomic_load(&active) == 0);

    hv_dns_proxy_start();
    atomic_store(&fail_lookup, 1);
    for (int i = 0; i < 7; i++) query_reply(packet, 14 + iplen);
    check("resolver stays on before fallback threshold", hv_dns_proxy_on());
    hv_dns_proxy_stop();

    hv_dns_proxy_start();
    query_reply(packet, 14 + iplen);
    check("new session clears the previous failure streak", hv_dns_proxy_on());
    atomic_store(&fail_lookup, 0);
    query_reply(packet, 14 + iplen);
    atomic_store(&fail_lookup, 1);
    for (int i = 0; i < 7; i++) query_reply(packet, 14 + iplen);
    check("successful lookup clears the failure streak", hv_dns_proxy_on());
    query_reply(packet, 14 + iplen);
    check("resolver falls back after consecutive failures", !hv_dns_proxy_on());
    check("fallback passes queries to libslirp", !hv_dns_proxy_take(packet, 14 + iplen, send_frame));
    hv_dns_proxy_stop();

    /* Apple's time servers are the host for a moment after a long pause, with the resolver off too. */
    uint8_t ask[96];
    memcpy(ask, packet, sizeof ask);
    const uint8_t apple[] = {4,'t','i','m','e',5,'a','p','p','l','e',3,'c','o','m',0,0,1,0,1};
    ask[14 + 3] = 20 + 8 + 12 + sizeof apple;
    ask[14 + 20 + 5] = 8 + 12 + sizeof apple;
    memcpy(ask + 14 + 28 + 12, apple, sizeof apple);
    uint32_t asklen = 14 + 28 + 12 + sizeof apple;
    int looked_up = atomic_load(&started);
    hv_dns_proxy_start();
    check("time servers looked up as any name", !hv_dns_proxy_take(ask, asklen, send_frame));
    hv_dns_proxy_time_names(5);
    query_reply(ask, asklen);
    const uint8_t here[] = {10, 0, 2, 2};
    check("time server is the host", last_len == asklen + 16 && last[14 + 28 + 7] == 1 && !memcmp(last + last_len - 4, here, 4));
    check("nothing looked up for it", atomic_load(&started) == looked_up);
    check("other names not taken with the resolver off", !hv_dns_proxy_take(packet, 14 + iplen, send_frame));
    ask[asklen - 3] = 28; /* AAAA */
    query_reply(ask, asklen);
    check("time server has no IPv6 address", last_len == asklen && last[14 + 28 + 7] == 0 && !(last[14 + 28 + 3] & 15));
    uint8_t sign[96]; /* code signing's server is not one of them */
    const uint8_t stamp[] = {9,'t','i','m','e','s','t','a','m','p',5,'a','p','p','l','e',3,'c','o','m',0,0,1,0,1};
    memcpy(sign, ask, sizeof sign);
    sign[14 + 3] = 20 + 8 + 12 + sizeof stamp;
    sign[14 + 20 + 5] = 8 + 12 + sizeof stamp;
    memcpy(sign + 14 + 28 + 12, stamp, sizeof stamp);
    check("timestamp.apple.com is itself", !hv_dns_proxy_take(sign, 14 + 28 + 12 + sizeof stamp, send_frame));
    hv_dns_proxy_time_names(0);
    check("over: as before", !hv_dns_proxy_take(ask, asklen, send_frame));
    hv_dns_proxy_stop();

    /* Machine initialization restores the configured knob before network attach. */
    hv_knob[HV_K_DNSPROXY] = 1;
    hv_dns_proxy_start();
    query_reply(packet, 14 + iplen);
    check("restart after fallback gets a fresh failure streak", hv_dns_proxy_on());
    hv_dns_proxy_stop();
    check("fallback session releases every resolver", atomic_load(&active) == 0);
    printf("DNS lifecycle: %d failures\n", failures);
    return failures != 0;
}

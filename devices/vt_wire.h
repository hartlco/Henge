#ifndef HENGEVM_VT_WIRE_H
#define HENGEVM_VT_WIRE_H

/* Internal reader and writer for the paravirtual VideoToolbox messages described in vt_host.h. */
#include <CoreFoundation/CoreFoundation.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ASKS 1           /* the Mac asks */
#define ANSWERS 4        /* the host answers it */
#define ONE_WAY 0
#define HOST_ASKS 2      /* the host asks the Mac */
#define MAC_ANSWERS 8    /* the Mac answers that */

static inline uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static inline uint64_t be64(const uint8_t *p) { return (uint64_t)be32(p) << 32 | be32(p + 4); }

/* ---- messages ---- */

typedef struct {
    char type[5];
    uint32_t flags;
    const uint8_t *uuid;
    uint64_t seq;
    const uint8_t *p; /* the entries */
    size_t n;
} Msg;

static inline int parse(const uint8_t *b, size_t n, Msg *m) {
    if (n >= 0x30 && be32(b) == 0x30 && !memcmp(b + 4, "subs", 4)) b += 0x30, n -= 0x30;
    if (n < 0x30 || be32(b) != 0x30 || memcmp(b + 4, "vtpv", 4)) return -1;
    memcpy(m->type, b + 8, 4);
    m->type[4] = 0;
    m->flags = be32(b + 12);
    m->uuid = b + 16;
    m->seq = be64(b + 32);
    m->p = b + 0x30;
    m->n = n - 0x30;
    return 0;
}

/* An entry's value ("para,KEY=TYP"), or NULL. */
static inline const uint8_t *entry(const Msg *m, const char *key, const char *typ, size_t *len) {
    char want[40];
    int wl = snprintf(want, sizeof want, "para,%s=%s", key, typ);
    for (size_t at = 0; at + 4 <= m->n;) {
        uint32_t size = be32(m->p + at);
        if (size < 4 || at + size > m->n) break;
        if (size >= 4 + (uint32_t)wl && !memcmp(m->p + at + 4, want, (size_t)wl)) {
            *len = size - 4 - (size_t)wl;
            return m->p + at + 4 + wl;
        }
        at += size;
    }
    return NULL;
}

static inline int has32(const Msg *m, const char *key, const char *typ, uint32_t *v) {
    size_t n = 0;
    const uint8_t *p = entry(m, key, typ, &n);
    if (!p || n < 4) return 0;
    *v = be32(p);
    return 1;
}

static inline int has64(const Msg *m, const char *key, uint64_t *v) {
    size_t n = 0;
    const uint8_t *p = entry(m, key, "s64", &n);
    if (!p || n < 8) return 0;
    *v = be64(p);
    return 1;
}

static inline CFPropertyListRef plist_of(const Msg *m, const char *key) {
    size_t n = 0;
    const uint8_t *p = entry(m, key, "pls", &n);
    if (!p) return NULL;
    CFDataRef d = CFDataCreate(NULL, p, (CFIndex)n);
    CFPropertyListRef pl = d ? CFPropertyListCreateWithData(NULL, d, 0, NULL, NULL) : NULL;
    if (d) CFRelease(d);
    return pl;
}

typedef struct {
    uint8_t *b;
    size_t n, cap;
    int bad;
} Out;

static inline void put(Out *o, const void *p, size_t n) {
    if (o->bad) return;
    if (o->n + n > o->cap) {
        size_t cap = (o->n + n) * 2 + 256;
        uint8_t *b = realloc(o->b, cap);
        if (!b) {
            o->bad = 1;
            return;
        }
        o->b = b, o->cap = cap;
    }
    memcpy(o->b + o->n, p, n);
    o->n += n;
}

static inline void put32(Out *o, uint32_t v) {
    uint8_t b[4] = {(uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v};
    put(o, b, 4);
}

static inline void put64(Out *o, uint64_t v) {
    put32(o, (uint32_t)(v >> 32));
    put32(o, (uint32_t)v);
}

static inline Out start(const char *type, uint32_t flags, const uint8_t uuid[16], uint64_t seq) {
    Out o = {0};
    static const uint8_t zero[16];
    put32(&o, 0x30);
    put(&o, "vtpv", 4);
    put(&o, type, 4);
    put32(&o, flags);
    put(&o, uuid ? uuid : zero, 16);
    put64(&o, seq);
    put(&o, zero, 8);
    return o;
}

static inline void para(Out *o, const char *key, const char *typ, const void *v, size_t n) {
    char head[40];
    int k = snprintf(head, sizeof head, "para,%s=%s", key, typ);
    put32(o, (uint32_t)(4 + k + n));
    put(o, head, (size_t)k);
    put(o, v, n);
}

static inline void para32(Out *o, const char *key, const char *typ, uint32_t v) {
    uint8_t b[4] = {(uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v};
    para(o, key, typ, b, 4);
}

static inline void para64(Out *o, const char *key, uint64_t v) {
    uint8_t b[8];
    for (int i = 0; i < 8; i++) b[i] = (uint8_t)(v >> (56 - 8 * i));
    para(o, key, "s64", b, 8);
}

static inline void para_plist(Out *o, const char *key, CFPropertyListRef pl) {
    CFDataRef d = pl ? CFPropertyListCreateData(NULL, pl, kCFPropertyListBinaryFormat_v1_0, 0, NULL) : NULL;
    if (!d) {
        o->bad = 1;
        return;
    }
    para(o, key, "pls", CFDataGetBytePtr(d), (size_t)CFDataGetLength(d));
    CFRelease(d);
}

#endif

/* On a machine with VideoToolbox hardware, encode, decode, transcode
   without a download, then verify the decoded NV12 luma. */
#include "arch_video.h"
#include "../tools/arch/video-wire.h"
#include <arpa/inet.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { W = 640, H = 360 };
static struct hvv_message *m;
static HvArchVideo *video;

static void start(unsigned op, uint64_t session) {
    *m = (struct hvv_message){.version = HVV_MAGIC, .operation = op, .status = UINT32_MAX,
        .session = session, .width = W, .height = H, .fps_num = 30, .fps_den = 1, .bitrate = 1500000};
}

static int submit(void) {
    hv_arch_video_write(video, 0, HVV_MAGIC, 4);
    return (int32_t)m->status;
}

static uint64_t open_session(unsigned mode) {
    start(HVV_OPEN, 0);
    m->mode = mode;
    assert(!submit() && m->session);
    return m->session;
}

static int marker(const uint8_t *p) {
    return p[0] == 0 && p[1] == 0 && p[2] == 0 && p[3] == 1;
}

static void test_scale_and_reclaim(void) {
    start(HVV_OPEN, 0);
    m->mode = HVV_VPP;
    m->params[0] = HVV_MAX_SESSIONS + 1;
    assert(submit());
    m->params[0] = HVV_MAX_SESSIONS;
    assert(!submit());
    uint64_t slot = m->session;
    start(HVV_SCALE, slot);
    m->params[0] = W;
    m->params[1] = H;
    m->width = W / 2;
    m->height = H / 2;
    m->bytes = W * H * 3 / 2;
    memset(m->data, 70, W * H);
    for (unsigned i = W * H; i < m->bytes; i += 2) {
        m->data[i] = 92;
        m->data[i + 1] = 143;
    }
    assert(!submit() && m->surface);
    uint64_t scaled = m->surface;
    start(HVV_DOWNLOAD, 0);
    m->width = W / 2;
    m->height = H / 2;
    m->surface = scaled;
    assert(!submit() && m->bytes == W * H * 3 / 8);
    for (unsigned i = 0; i < m->bytes; i++)
        assert(m->data[i] == (i < W * H / 4 ? 70 : (i & 1) ? 143 : 92));

    /* A replacement lease after process death must also free its surfaces. */
    start(HVV_OPEN, 0);
    m->mode = HVV_VPP;
    m->params[0] = HVV_MAX_SESSIONS;
    assert(!submit() && m->session && m->session != slot);
    uint64_t next = m->session;
    start(HVV_CLOSE, slot); assert(submit());
    start(HVV_RELEASE, 0);
    m->surface = scaled;
    assert(submit());
    start(HVV_CLOSE, next); assert(!submit());
}

static void test(int hevc) {
    uint64_t enc = open_session(hevc ? HVV_ENC_HEVC : HVV_ENC_AVC);
    uint64_t dec = open_session(hevc ? HVV_DEC_HEVC : HVV_DEC_AVC);
    uint64_t transcode = open_session(hevc ? HVV_ENC_AVC : HVV_ENC_HEVC);
    for (unsigned frame = 0; frame < 5; ++frame) {
        uint8_t level = 40 + frame * 35;
        start(HVV_ENCODE, enc);
        m->bytes = W * H * 3 / 2;
        if (!frame) m->flags = HVV_KEY;
        memset(m->data, level, W * H);
        memset(m->data + W * H, 128, W * H / 2);
        assert(!submit() && m->bytes > 8 && marker(m->data));
        if (!frame) assert(m->flags & HVV_KEY);
        size_t bytes = m->bytes;
        uint8_t *packet = malloc(bytes);
        assert(packet);
        memcpy(packet, m->data, bytes);
        start(HVV_DECODE, dec);
        for (size_t i = 0; i < bytes;) {
            assert(i + 4 < bytes && marker(packet + i));
            i += 4;
            size_t j = i;
            while (j < bytes && (j + 4 > bytes || !marker(packet + j))) ++j;
            unsigned type = hevc ? (packet[i] >> 1) & 63 : packet[i] & 31;
            int param = (int)type - (hevc ? 32 : 7);
            uint32_t size = (uint32_t)(j - i);
            if (param >= 0 && param < (hevc ? 3 : 2)) {
                m->params[param] = size;
            } else {
                uint32_t n = htonl(size);
                memcpy(m->data + m->bytes, &n, sizeof n);
                m->bytes += 4;
            }
            memcpy(m->data + m->bytes, packet + i, size);
            m->bytes += size;
            i = j;
        }
        free(packet);
        assert(!submit() && m->surface);
        uint64_t surface = m->surface;
        start(HVV_ENCODE, transcode);
        m->surface = surface;
        assert(!submit() && marker(m->data));
        start(HVV_DOWNLOAD, 0);
        m->surface = surface;
        assert(!submit() && m->bytes == W * H * 3 / 2);
        assert(abs((int)m->data[W * H / 2] - level) < 6);
        start(HVV_RELEASE, 0);
        m->surface = surface;
        assert(!submit());
        start(HVV_DOWNLOAD, 0);
        m->surface = surface;
        assert(submit());
    }
    start(HVV_ENCODE, enc);
    m->width = UINT32_MAX;
    assert(submit());
    start(HVV_DECODE, dec);
    m->params[0] = UINT32_MAX;
    m->bytes = 9;
    assert(submit());
    start(HVV_CLOSE, enc); assert(!submit());
    start(HVV_CLOSE, dec); assert(!submit());
    start(HVV_CLOSE, transcode); assert(!submit());
}

int main(void) {
    m = calloc(1, HVV_CAPACITY);
    assert(m);
    video = hv_arch_video_create((uint8_t *)m);
    assert(video && hv_arch_video_read(video, 0, 4) == HVV_MAGIC);
    assert(!hv_arch_video_read(video, 0, 8) && !hv_arch_video_read(video, 8, 4));
    uint32_t caps = (uint32_t)hv_arch_video_read(video, 4, 4);
    assert((caps & 15) == 15 && (caps & HVV_VPP));
    start(HVV_OPEN, 0);
    m->mode = 3;
    assert(submit());
    test(0);
    test(1);
    test_scale_and_reclaim();
    hv_arch_video_destroy(video);
    free(m);
    puts("Omarchy H.264 and HEVC round trips, Metal scaling, lease recovery and invalid request checks passed");
}

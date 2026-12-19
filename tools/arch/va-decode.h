/* Included by va-driver.c. VA-API provides parsed picture parameters,
   not the original sequence headers. Write equivalent parameter sets
   and retain the actual compressed slice data. Support progressive
   8-bit 4:2:0 and reject syntax we cannot represent. */
#include <arpa/inet.h>

typedef struct {
    uint8_t bytes[8192];
    unsigned bit, size;
    int bad;
} Bits;

typedef struct {
    uint8_t *bytes;
    size_t size;
    int bad;
} Packet;

static void put_bits(Bits *b, unsigned n, unsigned v) {
    if (n > 32 || b->bit + n > sizeof b->bytes * 8) { b->bad = 1; return; }
    while (n--) {
        if (!(b->bit & 7)) b->bytes[b->bit / 8] = 0;
        b->bytes[b->bit / 8] |= ((v >> n) & 1) << (7 - (b->bit & 7));
        b->bit++;
    }
}

static void flag(Bits *b, unsigned v) { put_bits(b, 1, !!v); }

static void ue(Bits *b, unsigned v) {
    if (v >= INT_MAX) { b->bad = 1; return; }
    unsigned n = 31 - __builtin_clz(v + 1);
    put_bits(b, n, 0);
    put_bits(b, n + 1, v + 1);
}

static void se(Bits *b, int v) { ue(b, v > 0 ? 2 * v - 1 : -2 * v); }

static void trailing(Bits *b) {
    flag(b, 1);
    while (!b->bad && (b->bit & 7)) flag(b, 0);
}

static unsigned get_bits(Bits *b, unsigned n) {
    if (n > 32 || b->bit + n > b->size) { b->bad = 1; return 0; }
    unsigned v = 0;
    while (n--) {
        v = (v << 1) | ((b->bytes[b->bit / 8] >> (7 - (b->bit & 7))) & 1);
        b->bit++;
    }
    return v;
}

static unsigned get_ue(Bits *b) {
    unsigned n = 0;
    while (!get_bits(b, 1)) if (b->bad || ++n > 30) { b->bad = 1; return 0; }
    return (1u << n) - 1 + get_bits(b, n);
}

static void copy_bits(Bits *dst, const Bits *src, unsigned begin, unsigned end) {
    if (begin > end || end > src->size) { dst->bad = 1; return; }
    for (unsigned i = begin; i < end; ++i)
        put_bits(dst, 1, src->bytes[i / 8] >> (7 - (i & 7)));
}

/* Remove emulation prevention only for the header. Keep the payload
   byte-for-byte, including any escape bytes needed inside it. */
static size_t read_header(Bits *b, const uint8_t *data, size_t size, unsigned bytes) {
    b->bit = b->size = b->bad = 0;
    if (bytes > sizeof b->bytes || bytes > size) { b->bad = 1; return 0; }
    unsigned zeros = 0, made = 0;
    size_t i = 0;
    while (made < bytes && i < size) {
        uint8_t v = data[i++];
        if (zeros >= 2 && v == 3) { zeros = 0; continue; }
        b->bytes[made++] = v;
        zeros = v ? 0 : zeros + 1;
    }
    if (made != bytes) b->bad = 1;
    b->size = made * 8;
    return i;
}

static void append(Packet *p, const void *bytes, size_t size) {
    if (size > HVV_MAX_CODED - p->size) { p->bad = 1; return; }
    memcpy(p->bytes + p->size, bytes, size);
    p->size += size;
}

static void escaped_byte(Packet *p, unsigned *zeros, uint8_t v) {
    if (*zeros == 2 && v <= 3) { append(p, "\3", 1); *zeros = 0; }
    append(p, &v, 1);
    *zeros = v ? 0 : *zeros + 1;
}

static unsigned escape_header(Packet *p, const Bits *b) {
    size_t start = p->size;
    if (b->bad || b->bit & 7) { p->bad = 1; return 0; }
    unsigned zeros = 0;
    for (unsigned i = 0; i < b->bit / 8; ++i) escaped_byte(p, &zeros, b->bytes[i]);
    return (unsigned)(p->size - start);
}

static void h264_scaling_list(Bits *b, const uint8_t *list, unsigned count) {
    static const uint8_t zigzag4[] = {0,1,4,8,5,2,3,6,9,12,13,10,7,11,14,15};
    static const uint8_t zigzag8[] = {
        0,1,8,16,9,2,3,10,17,24,32,25,18,11,4,5,12,19,26,33,40,48,41,34,27,20,13,6,7,14,21,28,
        35,42,49,56,57,50,43,36,29,22,15,23,30,37,44,51,58,59,52,45,38,31,39,46,53,60,61,54,47,55,62,63
    };
    flag(b, 1);
    int last = 8;
    for (unsigned j = 0; j < count; ++j) {
        int value = list[count == 16 ? zigzag4[j] : zigzag8[j]];
        if (!value) { b->bad = 1; return; }
        se(b, (int8_t)(value - last));
        last = value;
    }
}

static int h264_parameters(Packet *pkt, struct hvv_message *m, VAPictureParameterBufferH264 *p,
                           VAIQMatrixBufferH264 *iq, unsigned pps_id) {
    const typeof(p->seq_fields.bits) seq = p->seq_fields.bits;
    const typeof(p->pic_fields.bits) pic = p->pic_fields.bits;
    if (seq.chroma_format_idc != 1 || !seq.frame_mbs_only_flag || seq.pic_order_cnt_type == 1 ||
        seq.pic_order_cnt_type > 2 || p->bit_depth_luma_minus8 || p->bit_depth_chroma_minus8 ||
        pps_id > 255 || p->num_ref_frames > 16) return -1;
    Bits b = {0};
    put_bits(&b, 8, 0x67);
    put_bits(&b, 8, 100); /* High profile carries optional 8x8 transform and scaling lists. */
    put_bits(&b, 8, 0);
    put_bits(&b, 8, 51);
    ue(&b, 0); ue(&b, 1); ue(&b, 0); ue(&b, 0);
    flag(&b, 0); flag(&b, 0);
    ue(&b, seq.log2_max_frame_num_minus4);
    ue(&b, seq.pic_order_cnt_type);
    if (!seq.pic_order_cnt_type) ue(&b, seq.log2_max_pic_order_cnt_lsb_minus4);
    ue(&b, p->num_ref_frames);
    flag(&b, seq.gaps_in_frame_num_value_allowed_flag);
    ue(&b, p->picture_width_in_mbs_minus1);
    ue(&b, p->picture_height_in_mbs_minus1);
    flag(&b, 1); flag(&b, seq.direct_8x8_inference_flag);
    flag(&b, 0); flag(&b, 0); /* Surface includes macroblock padding. */
    trailing(&b);
    m->params[0] = escape_header(pkt, &b);
    b.bit = 0;
    put_bits(&b, 8, 0x68);
    ue(&b, pps_id); ue(&b, 0);
    flag(&b, pic.entropy_coding_mode_flag); flag(&b, pic.pic_order_present_flag);
    ue(&b, 0);
    /* The original default reference counts aren't in a VA picture.
       Slices using more than one implicit reference are expanded below. */
    ue(&b, 0); ue(&b, 0);
    flag(&b, pic.weighted_pred_flag);
    put_bits(&b, 2, pic.weighted_bipred_idc);
    se(&b, p->pic_init_qp_minus26); se(&b, p->pic_init_qs_minus26); se(&b, p->chroma_qp_index_offset);
    flag(&b, pic.deblocking_filter_control_present_flag);
    flag(&b, pic.constrained_intra_pred_flag);
    flag(&b, pic.redundant_pic_cnt_present_flag);
    flag(&b, pic.transform_8x8_mode_flag);
    int custom = 0;
    if (iq) {
        for (int i = 0; i < 6; ++i)
            for (int j = 0; j < 16; ++j) custom |= iq->ScalingList4x4[i][j] != 16;
        if (pic.transform_8x8_mode_flag) for (int i = 0; i < 2; ++i)
            for (int j = 0; j < 64; ++j) custom |= iq->ScalingList8x8[i][j] != 16;
    }
    flag(&b, custom);
    if (custom) {
        for (int i = 0; i < 6; ++i) h264_scaling_list(&b, iq->ScalingList4x4[i], 16);
        if (pic.transform_8x8_mode_flag)
            for (int i = 0; i < 2; ++i) h264_scaling_list(&b, iq->ScalingList8x8[i], 64);
    }
    se(&b, p->second_chroma_qp_index_offset);
    trailing(&b);
    m->params[1] = escape_header(pkt, &b);
    return pkt->bad ? -1 : 0;
}

/* CAVLC residual bits follow the header with no byte alignment. Join
   the new prefix and the rest of the original RBSP, regenerating
   emulation prevention bytes and padding after the stop bit. */
static int cavlc_slice(Packet *pkt, const Bits *prefix, const uint8_t *nal, size_t size, unsigned skip) {
    if (prefix->bad) return -1;
    unsigned zeros = 0;
    for (unsigned i = 0; i < prefix->bit / 8; ++i) escaped_byte(pkt, &zeros, prefix->bytes[i]);
    unsigned bits = prefix->bit & 7;
    unsigned carry = bits ? prefix->bytes[prefix->bit / 8] >> (8 - bits) : 0;
    unsigned in_zeros = 0;
    while (size && !nal[size - 1]) --size;
    for (size_t i = 0; i < size; ++i) {
        unsigned v = nal[i];
        if (in_zeros == 2 && v == 3) { in_zeros = 0; continue; }
        in_zeros = v ? 0 : in_zeros + 1;
        if (skip >= 8) { skip -= 8; continue; }
        unsigned n = 8 - skip;
        skip = 0;
        v &= (1u << n) - 1;
        if (i + 1 == size) {
            if (!v) return -1;
            unsigned pad = __builtin_ctz(v);
            n -= pad;
            v >>= pad;
        }
        carry = (carry << n) | v;
        bits += n;
        if (bits >= 8) {
            bits -= 8;
            escaped_byte(pkt, &zeros, carry >> bits);
            carry &= (1u << bits) - 1;
        }
    }
    if (bits) escaped_byte(pkt, &zeros, carry << (8 - bits));
    return skip || pkt->bad ? -1 : 0;
}

/* Insert explicit reference counts if the source PPS supplied them. */
static int h264_slice(Packet *pkt, VAPictureParameterBufferH264 *p, VASliceParameterBufferH264 *sp,
                      const uint8_t *nal, size_t size) {
    if (sp->slice_type != 0 && sp->slice_type != 1) { append(pkt, nal, size); return 0; }
    int is_b = sp->slice_type == 1;
    if (!sp->num_ref_idx_l0_active_minus1 && (!is_b || !sp->num_ref_idx_l1_active_minus1)) {
        append(pkt, nal, size);
        return 0;
    }
    unsigned end = sp->slice_data_bit_offset;
    Bits src, dst = {0};
    size_t payload = read_header(&src, nal, size, (end + 7) / 8);
    get_bits(&src, 8);
    get_ue(&src); get_ue(&src); get_ue(&src);
    get_bits(&src, p->seq_fields.bits.log2_max_frame_num_minus4 + 4);
    if ((nal[0] & 31) == 5) get_ue(&src);
    if (!p->seq_fields.bits.pic_order_cnt_type) {
        get_bits(&src, p->seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4 + 4);
        if (p->pic_fields.bits.pic_order_present_flag) get_ue(&src);
    }
    if (p->pic_fields.bits.redundant_pic_cnt_present_flag) get_ue(&src);
    if (is_b) get_bits(&src, 1);
    unsigned override = get_bits(&src, 1);
    if (src.bad) return -1;
    if (override) { append(pkt, nal, size); return 0; }
    copy_bits(&dst, &src, 0, src.bit - 1);
    flag(&dst, 1);
    ue(&dst, sp->num_ref_idx_l0_active_minus1);
    if (is_b) ue(&dst, sp->num_ref_idx_l1_active_minus1);
    if (!p->pic_fields.bits.entropy_coding_mode_flag) return cavlc_slice(pkt, &dst, nal, size, src.bit);
    /* CABAC starts at the next byte, so only its header changes. */
    copy_bits(&dst, &src, src.bit, end);
    while (!dst.bad && (dst.bit & 7)) flag(&dst, 1);
    escape_header(pkt, &dst);
    append(pkt, nal + payload, size - payload);
    return pkt->bad ? -1 : 0;
}

#include "va-hevc.h"

static VAStatus decode_picture(Driver *d, Context *c, Surface *s) {
    int hevc = c->config.mode == HVV_DEC_HEVC;
    Buffer *param = parameter(d, c, VAPictureParameterBufferType,
        hevc ? sizeof(VAPictureParameterBufferHEVC) : sizeof(VAPictureParameterBufferH264));
    Buffer *iq = parameter(d, c, VAIQMatrixBufferType,
        hevc ? sizeof(VAIQMatrixBufferHEVC) : sizeof(VAIQMatrixBufferH264));
    if (!param) return INVALID;
    VAPictureParameterBufferH264 *p = (void *)param->data;
    VAPictureParameterBufferHEVC *ph = (void *)param->data;
    if (!hevc && (p->seq_fields.bits.chroma_format_idc != 1 || !p->seq_fields.bits.frame_mbs_only_flag ||
        p->bit_depth_luma_minus8 || p->bit_depth_chroma_minus8)) return UNSUPPORTED;
    if (!c->packet) c->packet = malloc(HVV_MAX_CODED);
    if (!c->packet) return NOMEM;
    Packet pkt = {.bytes = c->packet};
    struct hvv_message m = {.operation = HVV_DECODE, .session = c->session, .width = s->width, .height = s->height};
    Buffer *info = NULL;
    unsigned slices = 0;
    for (unsigned i = 0; i < c->count; ++i) {
        Buffer *b = &d->buffers[c->params[i] - 1];
        if (b->type == VASliceParameterBufferType) info = b;
        if (b->type != VASliceDataBufferType) continue;
        if (!info || !info->data || !b->data ||
            info->size < (hevc ? sizeof(VASliceParameterBufferHEVC) : sizeof(VASliceParameterBufferH264))) return INVALID;
        for (unsigned j = 0; j < info->elements; ++j) {
            VASliceParameterBufferH264 *sp = (void *)(info->data + j * info->size);
            VASliceParameterBufferHEVC *sh = (void *)sp;
            unsigned off = hevc ? sh->slice_data_offset : sp->slice_data_offset;
            unsigned size = hevc ? sh->slice_data_size : sp->slice_data_size;
            if ((hevc ? sh->slice_data_flag : sp->slice_data_flag) != VA_SLICE_DATA_FLAG_ALL ||
                size < 3 || off > b->capacity || size > b->capacity - off)
                return INVALID;
            const uint8_t *nal = b->data + off;
            unsigned type = (nal[0] >> 1) & 63;
            int random_access = hevc ? type >= 16 && type <= 23 : (nal[0] & 31) == 5;
            if (!slices++ && (!c->configured || random_access)) {
                Bits src;
                read_header(&src, nal, size, size < 32 ? size : 32);
                if (hevc) get_bits(&src, 17 + random_access);
                else { get_bits(&src, 8); get_ue(&src); get_ue(&src); }
                unsigned id = get_ue(&src);
                void *matrix = iq ? iq->data : NULL;
                if (src.bad || (hevc ? hevc_parameters(&pkt, &m, ph, matrix, id)
                                     : h264_parameters(&pkt, &m, p, matrix, id))) return UNSUPPORTED;
            }
            size_t prefix = pkt.size;
            append(&pkt, "\0\0\0\0", 4);
            if ((hevc ? hevc_slice(&pkt, ph, sh, nal, size) : h264_slice(&pkt, p, sp, nal, size)) || pkt.bad)
                return VA_STATUS_ERROR_DECODING_ERROR;
            uint32_t length = htonl(pkt.size - prefix - 4);
            memcpy(pkt.bytes + prefix, &length, 4);
        }
        info = NULL;
    }
    if (!slices || pkt.bad) return INVALID;
    if (!c->configured && getenv("HENGE_VA_DEBUG"))
        fprintf(stderr, "Henge VA-API surface %u x %u, %u slices, sequence %u + %u\n",
                m.width, m.height, slices, m.params[0], m.params[1]);
    release_host(d, s);
    m.bytes = pkt.size;
    if (request(d, &m, pkt.bytes, NULL, 0) || !m.surface) return VA_STATUS_ERROR_DECODING_ERROR;
    s->host = m.surface;
    s->owner = c->session;
    ++c->outstanding;
    c->configured = 1;
    return OK;
}

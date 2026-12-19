/* HEVC Main video, sequence and picture parameters. The VA picture
   describes the active reference pictures but omits their SPS table.
   Express those references explicitly in each affected slice instead. */
static void hevc_profile(Bits *b) {
    put_bits(b, 8, 1);          /* Main, main tier */
    put_bits(b, 32, 0x60000000);
    put_bits(b, 4, 9);          /* progressive, frame-only */
    put_bits(b, 32, 0); put_bits(b, 12, 0);
    put_bits(b, 8, 153);        /* level 5.1 */
}

static void hevc_order(Bits *b, VAPictureParameterBufferHEVC *p) {
    flag(b, 0);
    ue(b, p->sps_max_dec_pic_buffering_minus1);
    ue(b, p->sps_max_dec_pic_buffering_minus1);
    ue(b, 0);
}

/* HEVC coefficient lists are in raster order in VA and diagonal order
   on the wire. Encode the supplied matrices, including their DC terms. */
static void hevc_scaling(Bits *b, VAIQMatrixBufferHEVC *iq) {
    for (unsigned sz = 0; sz < 4; ++sz) {
        unsigned n = sz ? 8 : 4;
        for (unsigned i = 0; i < (sz == 3 ? 2u : 6u); ++i) {
            const uint8_t *list = sz == 0 ? iq->ScalingList4x4[i] : sz == 1 ? iq->ScalingList8x8[i] :
                                  sz == 2 ? iq->ScalingList16x16[i] : iq->ScalingList32x32[i];
            flag(b, 1);
            int last = 8;
            if (sz >= 2) {
                last = sz == 2 ? iq->ScalingListDC16x16[i] : iq->ScalingListDC32x32[i];
                se(b, last - 8);
            }
            for (unsigned sum = 0; sum < 2 * n - 1; ++sum) {
                for (unsigned x = 0; x <= sum && x < n; ++x) {
                    unsigned y = sum - x;
                    if (y >= n) continue;
                    int next = list[y * n + x];
                    se(b, (int8_t)(next - last));
                    last = next;
                }
            }
        }
    }
}

static int hevc_parameters(Packet *pkt, struct hvv_message *m, VAPictureParameterBufferHEVC *p,
                           VAIQMatrixBufferHEVC *iq, unsigned pps_id) {
    const typeof(p->pic_fields.bits) f = p->pic_fields.bits;
    const typeof(p->slice_parsing_fields.bits) g = p->slice_parsing_fields.bits;
    if (f.chroma_format_idc != 1 || p->bit_depth_luma_minus8 || p->bit_depth_chroma_minus8 ||
        p->num_long_term_ref_pic_sps || f.separate_colour_plane_flag || pps_id > 63 ||
        p->sps_max_dec_pic_buffering_minus1 > 15 || p->num_extra_slice_header_bits > 7 ||
        p->num_tile_columns_minus1 > LEN(p->column_width_minus1) ||
        p->num_tile_rows_minus1 > LEN(p->row_height_minus1)) return -1;

    Bits b = {0};
    put_bits(&b, 16, 0x4001);   /* VPS, one layer */
    put_bits(&b, 4, 0); put_bits(&b, 2, 3); put_bits(&b, 6, 0);
    put_bits(&b, 3, 0); flag(&b, 1); put_bits(&b, 16, 65535);
    hevc_profile(&b);
    hevc_order(&b, p);
    put_bits(&b, 6, 0); ue(&b, 0); flag(&b, 0); flag(&b, 0);
    trailing(&b);
    m->params[0] = escape_header(pkt, &b);

    b.bit = 0;
    put_bits(&b, 16, 0x4201);   /* SPS */
    put_bits(&b, 4, 0); put_bits(&b, 3, 0); flag(&b, 1);
    hevc_profile(&b);
    ue(&b, 0); ue(&b, 1);
    ue(&b, p->pic_width_in_luma_samples); ue(&b, p->pic_height_in_luma_samples);
    flag(&b, 0);
    ue(&b, 0); ue(&b, 0);
    ue(&b, p->log2_max_pic_order_cnt_lsb_minus4);
    hevc_order(&b, p);
    ue(&b, p->log2_min_luma_coding_block_size_minus3);
    ue(&b, p->log2_diff_max_min_luma_coding_block_size);
    ue(&b, p->log2_min_transform_block_size_minus2);
    ue(&b, p->log2_diff_max_min_transform_block_size);
    ue(&b, p->max_transform_hierarchy_depth_inter);
    ue(&b, p->max_transform_hierarchy_depth_intra);
    flag(&b, f.scaling_list_enabled_flag);
    if (f.scaling_list_enabled_flag) {
        flag(&b, iq != NULL);
        if (iq) hevc_scaling(&b, iq);
    }
    flag(&b, f.amp_enabled_flag);
    flag(&b, g.sample_adaptive_offset_enabled_flag);
    flag(&b, f.pcm_enabled_flag);
    if (f.pcm_enabled_flag) {
        put_bits(&b, 4, p->pcm_sample_bit_depth_luma_minus1);
        put_bits(&b, 4, p->pcm_sample_bit_depth_chroma_minus1);
        ue(&b, p->log2_min_pcm_luma_coding_block_size_minus3);
        ue(&b, p->log2_diff_max_min_pcm_luma_coding_block_size);
        flag(&b, f.pcm_loop_filter_disabled_flag);
    }
    ue(&b, 0); /* no indexed short-term reference sets */
    flag(&b, g.long_term_ref_pics_present_flag);
    if (g.long_term_ref_pics_present_flag) ue(&b, 0);
    flag(&b, g.sps_temporal_mvp_enabled_flag);
    flag(&b, f.strong_intra_smoothing_enabled_flag);
    flag(&b, 0); flag(&b, 0);
    trailing(&b);
    m->params[1] = escape_header(pkt, &b);

    b.bit = 0;
    put_bits(&b, 16, 0x4401);   /* PPS */
    ue(&b, pps_id); ue(&b, 0);
    flag(&b, g.dependent_slice_segments_enabled_flag); flag(&b, g.output_flag_present_flag);
    put_bits(&b, 3, p->num_extra_slice_header_bits);
    flag(&b, f.sign_data_hiding_enabled_flag); flag(&b, g.cabac_init_present_flag);
    ue(&b, p->num_ref_idx_l0_default_active_minus1); ue(&b, p->num_ref_idx_l1_default_active_minus1);
    se(&b, p->init_qp_minus26);
    flag(&b, f.constrained_intra_pred_flag); flag(&b, f.transform_skip_enabled_flag);
    flag(&b, f.cu_qp_delta_enabled_flag);
    if (f.cu_qp_delta_enabled_flag) ue(&b, p->diff_cu_qp_delta_depth);
    se(&b, p->pps_cb_qp_offset); se(&b, p->pps_cr_qp_offset);
    flag(&b, g.pps_slice_chroma_qp_offsets_present_flag);
    flag(&b, f.weighted_pred_flag); flag(&b, f.weighted_bipred_flag);
    flag(&b, f.transquant_bypass_enabled_flag);
    flag(&b, f.tiles_enabled_flag); flag(&b, f.entropy_coding_sync_enabled_flag);
    if (f.tiles_enabled_flag) {
        ue(&b, p->num_tile_columns_minus1); ue(&b, p->num_tile_rows_minus1);
        flag(&b, 0);
        for (unsigned i = 0; i < p->num_tile_columns_minus1; ++i) ue(&b, p->column_width_minus1[i]);
        for (unsigned i = 0; i < p->num_tile_rows_minus1; ++i) ue(&b, p->row_height_minus1[i]);
        flag(&b, f.loop_filter_across_tiles_enabled_flag);
    }
    flag(&b, f.pps_loop_filter_across_slices_enabled_flag);
    flag(&b, 1);
    flag(&b, g.deblocking_filter_override_enabled_flag);
    flag(&b, g.pps_disable_deblocking_filter_flag);
    if (!g.pps_disable_deblocking_filter_flag) {
        se(&b, p->pps_beta_offset_div2); se(&b, p->pps_tc_offset_div2);
    }
    flag(&b, 0);
    flag(&b, g.lists_modification_present_flag);
    ue(&b, p->log2_parallel_merge_level_minus2);
    flag(&b, g.slice_segment_header_extension_present_flag);
    flag(&b, 0);
    trailing(&b);
    m->params[2] = escape_header(pkt, &b);
    return pkt->bad ? -1 : 0;
}

static unsigned ceil_log2(unsigned n) { return n > 1 ? 32 - __builtin_clz(n - 1) : 0; }

static int explicit_refs(Bits *out, VAPictureParameterBufferHEVC *p) {
    struct Ref { unsigned delta; int used; } refs[2][15];
    unsigned count[2] = {0};
    for (unsigned i = 0; i < LEN(p->ReferenceFrames); ++i) {
        const VAPictureHEVC *f = &p->ReferenceFrames[i];
        if (f->flags & (VA_PICTURE_HEVC_INVALID | VA_PICTURE_HEVC_LONG_TERM_REFERENCE)) continue;
        int64_t delta = (int64_t)f->pic_order_cnt - p->CurrPic.pic_order_cnt;
        if (!delta || delta < -32768 || delta > 32768) return -1;
        unsigned side = delta > 0;
        struct Ref ref = {.delta = (unsigned)(side ? delta : -delta),
            .used = !!(f->flags & (VA_PICTURE_HEVC_RPS_ST_CURR_BEFORE | VA_PICTURE_HEVC_RPS_ST_CURR_AFTER))};
        unsigned j = count[side]++;
        while (j && refs[side][j - 1].delta > ref.delta) {
            refs[side][j] = refs[side][j - 1];
            --j;
        }
        refs[side][j] = ref;
    }
    ue(out, count[0]); ue(out, count[1]);
    for (unsigned side = 0; side < 2; ++side) {
        unsigned prev = 0;
        for (unsigned i = 0; i < count[side]; ++i) {
            if (refs[side][i].delta <= prev) return -1;
            ue(out, refs[side][i].delta - prev - 1);
            flag(out, refs[side][i].used);
            prev = refs[side][i].delta;
        }
    }
    return out->bad ? -1 : 0;
}

static int hevc_slice(Packet *pkt, VAPictureParameterBufferHEVC *p, VASliceParameterBufferHEVC *sp,
                      const uint8_t *nal, size_t size) {
    unsigned type = (nal[0] >> 1) & 63;
    if (type == 19 || type == 20 || !p->num_short_term_ref_pic_sets) {
        append(pkt, nal, size);
        return 0;
    }
    Bits src, dst = {0};
    size_t payload = read_header(&src, nal, size, sp->slice_data_byte_offset);
    get_bits(&src, 16);
    unsigned first = get_bits(&src, 1);
    if (type >= 16 && type <= 23) get_bits(&src, 1);
    get_ue(&src);
    const typeof(p->slice_parsing_fields.bits) g = p->slice_parsing_fields.bits;
    if (!first) {
        if (g.dependent_slice_segments_enabled_flag && get_bits(&src, 1)) {
            append(pkt, nal, size);
            return 0;
        }
        unsigned shift = 3 + p->log2_min_luma_coding_block_size_minus3 + p->log2_diff_max_min_luma_coding_block_size;
        if (shift > 6) return -1;
        unsigned ctb = 1u << shift;
        unsigned cols = (p->pic_width_in_luma_samples + ctb - 1) / ctb;
        unsigned rows = (p->pic_height_in_luma_samples + ctb - 1) / ctb;
        get_bits(&src, ceil_log2(cols * rows));
    }
    get_bits(&src, p->num_extra_slice_header_bits);
    get_ue(&src);
    if (g.output_flag_present_flag) get_bits(&src, 1);
    get_bits(&src, 4 + p->log2_max_pic_order_cnt_lsb_minus4);
    copy_bits(&dst, &src, 0, src.bit);
    unsigned indexed = get_bits(&src, 1);
    if (indexed) get_bits(&src, ceil_log2(p->num_short_term_ref_pic_sets));
    else if (p->st_rps_bits > src.size - src.bit) return -1;
    else src.bit += p->st_rps_bits;
    if (src.bad) return -1;
    flag(&dst, 0);
    if (explicit_refs(&dst, p)) return -1;
    unsigned end = src.size;
    while (end && !(src.bytes[(end - 1) / 8] & (1u << (7 - ((end - 1) & 7))))) --end;
    if (!end || end <= src.bit) return -1;
    copy_bits(&dst, &src, src.bit, end - 1);
    trailing(&dst);
    escape_header(pkt, &dst);
    append(pkt, nal + payload, size - payload);
    return pkt->bad ? -1 : 0;
}

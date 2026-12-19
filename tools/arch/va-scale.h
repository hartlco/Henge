/* VAEntrypointVideoProc. Scaling and removal of right/bottom padding
   only. Unsupported processing must fail instead of silently passing
   through frames with the wrong colour, orientation or composition. */
static VAStatus query_filters(VADriverContextP ctx, VAContextID id, VAProcFilterType *filters, unsigned *n) {
    (void)ctx; (void)id; (void)filters;
    *n = 0;
    return OK;
}

static VAStatus filter_caps(VADriverContextP ctx, VAContextID id, VAProcFilterType type, void *caps, unsigned *n) {
    (void)ctx; (void)id; (void)type; (void)caps;
    *n = 0;
    return VA_STATUS_ERROR_UNSUPPORTED_FILTER;
}

static VAStatus pipeline_caps(VADriverContextP ctx, VAContextID id, VABufferID *ids, unsigned n, VAProcPipelineCaps *out) {
    (void)ctx; (void)id; (void)ids;
    if (n) return VA_STATUS_ERROR_UNSUPPORTED_FILTER;
    static VAProcColorStandardType colors[] = {VAProcColorStandardBT601, VAProcColorStandardBT709};
    static uint32_t formats[] = {VA_FOURCC_NV12};
    *out = (VAProcPipelineCaps){
        .input_color_standards = colors, .num_input_color_standards = LEN(colors),
        .output_color_standards = colors, .num_output_color_standards = LEN(colors),
        .num_input_pixel_formats = 1, .input_pixel_format = formats,
        .num_output_pixel_formats = 1, .output_pixel_format = formats,
        .max_input_width = HVV_MAX_WIDTH, .max_input_height = HVV_MAX_HEIGHT, .min_input_width = 16, .min_input_height = 16,
        .max_output_width = HVV_MAX_WIDTH, .max_output_height = HVV_MAX_HEIGHT, .min_output_width = 16, .min_output_height = 16
    };
    return OK;
}

static VAStatus scale_picture(Driver *d, Context *c, Surface *out) {
    Buffer *b = parameter(d, c, VAProcPipelineParameterBufferType, sizeof(VAProcPipelineParameterBuffer));
    if (!b || c->count != 1) return INVALID;
    VAProcPipelineParameterBuffer *p = (void *)b->data;
    Surface *in = GET(d->surfaces, p->surface);
    if (!in || !in->width || in == out || (!in->host && !in->pixels)) return VA_STATUS_ERROR_INVALID_SURFACE;
    if (p->num_filters || p->rotation_state || p->mirror_state || p->blend_state || p->num_additional_outputs ||
        (p->surface_color_standard && p->output_color_standard && p->surface_color_standard != p->output_color_standard))
        return UNSUPPORTED;
    if (p->output_region && (p->output_region->x || p->output_region->y ||
        p->output_region->width != out->width || p->output_region->height != out->height)) return UNSUPPORTED;
    unsigned w = in->width, h = in->height;
    if (p->surface_region) {
        if (p->surface_region->x || p->surface_region->y) return UNSUPPORTED;
        w = p->surface_region->width;
        h = p->surface_region->height;
    }
    if (!hvv_dimensions(w,h) || w > in->width || h > in->height) return INVALID;
    if (!in->host && (w != in->width || h != in->height)) return UNSUPPORTED;
    struct hvv_message m = {.operation = HVV_SCALE, .session = c->session, .surface = in->host,
        .width = out->width, .height = out->height, .params = {w, h}, .bytes = in->host ? 0 : w * h * 3 / 2};
    release_host(d, out);
    if (request(d, &m, in->host ? NULL : in->pixels->bytes, NULL, 0) || !m.surface)
        return VA_STATUS_ERROR_OPERATION_FAILED;
    out->host = m.surface;
    out->owner = c->session;
    ++c->outstanding;
    return OK;
}

// Small C layer over FFmpeg's decoders for VP9 and AV1 (core/src/ffvid.rs).
// Decodes with the laptop's GPU (D3D11VA) when it can, and with the CPU otherwise,
// and hands every picture over as 8-bit YUV 4:2:0, planes one after the other.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/frame.h>
#include <libavutil/log.h>
#include <libavutil/mem.h>
#include <libswscale/swscale.h>

typedef struct Ff {
    AVCodecContext *ctx;
    AVFrame *fr, *sw;
    AVPacket *pkt;
    struct SwsContext *sws;
    int sws_w, sws_h, sws_fmt;
    int codec;
    int hw;       // the GPU decoded the last picture
    int native;   // AV1 is on FFmpeg's own decoder, which wants the GPU
    int fell;     // AV1 already moved to the CPU decoder
    int offered;  // D3D11 was offered to the decoder once
    int want_hw;
    int opened;
    uint8_t *extra;
    int extra_n;
    uint8_t *last; // the last packet, to repeat it after a change of decoder
    int last_n;
    int64_t last_pts;
    uint8_t *out;
    int out_cap;
    int w, h;
    int64_t pts;
} Ff;

static int is_hw(enum AVPixelFormat p) {
    return p == AV_PIX_FMT_D3D11 || p == AV_PIX_FMT_D3D11VA_VLD || p == AV_PIX_FMT_DXVA2_VLD || p == AV_PIX_FMT_D3D12 ||
           p == AV_PIX_FMT_CUDA || p == AV_PIX_FMT_CUARRAY || p == AV_PIX_FMT_VAAPI || p == AV_PIX_FMT_VDPAU ||
           p == AV_PIX_FMT_VULKAN || p == AV_PIX_FMT_VIDEOTOOLBOX;
}

// The decoder asks which formats it may use. Offer the GPU once; if that fails it asks
// again, and then it gets a software format.
static enum AVPixelFormat pick(AVCodecContext *ctx, const enum AVPixelFormat *fmts) {
    Ff *f = ctx->opaque;
    if (f && f->want_hw && !f->offered) {
        f->offered = 1;
        for (const enum AVPixelFormat *p = fmts; *p != AV_PIX_FMT_NONE; p++) if (*p == AV_PIX_FMT_D3D11) return *p;
    }
    for (const enum AVPixelFormat *p = fmts; *p != AV_PIX_FMT_NONE; p++) if (!is_hw(*p)) return *p;
    return fmts[0];
}

static int has_hw(const AVCodec *c) {
    for (int i = 0;; i++) {
        const AVCodecHWConfig *cfg = avcodec_get_hw_config(c, i);
        if (!cfg) return 0;
        if (cfg->device_type == AV_HWDEVICE_TYPE_D3D11VA && (cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX)) return 1;
    }
}

static int close_ctx(Ff *f) {
    if (f->ctx) avcodec_free_context(&f->ctx);
    f->opened = 0;
    f->offered = 0;
    f->want_hw = 0;
    return 0;
}

static int open_ctx(Ff *f, const char *name, int hw) {
    const AVCodec *c = avcodec_find_decoder_by_name(name);
    if (!c) return -1;
    if (hw && !has_hw(c)) return -1;
    f->ctx = avcodec_alloc_context3(c);
    if (!f->ctx) return -1;
    f->ctx->pkt_timebase = (AVRational){1, 1000000};
    f->ctx->thread_count = hw ? 1 : 0;
    f->ctx->opaque = f;
    f->ctx->get_format = pick;
    if (f->extra && f->extra_n > 0) {
        f->ctx->extradata = av_mallocz((size_t)f->extra_n + AV_INPUT_BUFFER_PADDING_SIZE);
        if (!f->ctx->extradata) { avcodec_free_context(&f->ctx); return -1; }
        memcpy(f->ctx->extradata, f->extra, (size_t)f->extra_n);
        f->ctx->extradata_size = f->extra_n;
    }
    if (hw) {
        AVBufferRef *dev = NULL;
        if (av_hwdevice_ctx_create(&dev, AV_HWDEVICE_TYPE_D3D11VA, NULL, NULL, 0) < 0) { avcodec_free_context(&f->ctx); return -1; }
        f->ctx->hw_device_ctx = av_buffer_ref(dev);
        av_buffer_unref(&dev);
        f->ctx->extra_hw_frames = 4;
        f->want_hw = 1;
    }
    int r = avcodec_open2(f->ctx, c, NULL);
    if (r < 0) { avcodec_free_context(&f->ctx); return r; }
    f->opened = 1;
    return 0;
}

void ff_close(Ff *f) {
    if (!f) return;
    if (f->sws) sws_freeContext(f->sws);
    if (f->fr) av_frame_free(&f->fr);
    if (f->sw) av_frame_free(&f->sw);
    if (f->pkt) av_packet_free(&f->pkt);
    if (f->ctx) avcodec_free_context(&f->ctx);
    free(f->extra);
    free(f->last);
    free(f->out);
    free(f);
}

// codec: 0 VP9, 1 AV1.  extra: av1C for AV1 (may be NULL).
Ff *ff_open(int codec, const uint8_t *extra, int extra_n) {
    av_log_set_level(getenv("FF_LOG") ? AV_LOG_WARNING : AV_LOG_PANIC);
    Ff *f = calloc(1, sizeof(Ff));
    if (!f) return NULL;
    f->codec = codec;
    f->pkt = av_packet_alloc();
    f->fr = av_frame_alloc();
    f->sw = av_frame_alloc();
    if (!f->pkt || !f->fr || !f->sw) { ff_close(f); return NULL; }
    if (extra && extra_n > 0) {
        f->extra = malloc((size_t)extra_n);
        if (!f->extra) { ff_close(f); return NULL; }
        memcpy(f->extra, extra, (size_t)extra_n);
        f->extra_n = extra_n;
    }
    int ok = -1;
    if (codec == 0) {
        if (!getenv("FF_NOHW")) ok = open_ctx(f, "vp9", 1);
        if (ok < 0) ok = open_ctx(f, "vp9", 0);
    } else {
        // FFmpeg's own AV1 decoder only works with the GPU; libdav1d only with the CPU
        if (!getenv("FF_NOHW") && open_ctx(f, "av1", 1) == 0) { f->native = 1; ok = 0; }
        else { close_ctx(f); ok = open_ctx(f, "libdav1d", 0); }
    }
    if (ok < 0) { ff_close(f); return NULL; }
    return f;
}

int ff_hw(Ff *f) { return f ? f->hw : 0; }

int ff_push(Ff *f, const uint8_t *d, int n, int64_t pts) {
    if (!f || !f->opened) return -1;
    if (n > 0) {
        uint8_t *m = realloc(f->last, (size_t)n);
        if (m) { f->last = m; memcpy(f->last, d, (size_t)n); }
        f->last_n = m ? n : 0;
        f->last_pts = pts;
    }
    av_packet_unref(f->pkt);
    if (av_new_packet(f->pkt, n) < 0) return -1;
    memcpy(f->pkt->data, d, (size_t)n);
    f->pkt->pts = pts;
    f->pkt->dts = pts;
    int r = avcodec_send_packet(f->ctx, f->pkt);
    av_packet_unref(f->pkt);
    if (r < 0 && f->native && !f->fell) {
        // the GPU cannot decode AV1 here: go on with the CPU
        f->fell = 1;
        f->native = 0;
        close_ctx(f);
        if (open_ctx(f, "libdav1d", 0) < 0) return -1;
        return resend(f);
    }
    return r;
}

int ff_drain(Ff *f) {
    if (!f || !f->opened) return -1;
    return avcodec_send_packet(f->ctx, NULL);
}

static int receive(Ff *f, AVFrame *got) {
    av_frame_unref(got);
    int r = avcodec_receive_frame(f->ctx, got);
    if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) return 0;
    if (r < 0) return -1;
    return 1;
}

static int resend(Ff *f) {
    if (f->last_n <= 0) return 0;
    av_packet_unref(f->pkt);
    if (av_new_packet(f->pkt, f->last_n) < 0) return -1;
    memcpy(f->pkt->data, f->last, (size_t)f->last_n);
    f->pkt->pts = f->last_pts;
    f->pkt->dts = f->last_pts;
    int r = avcodec_send_packet(f->ctx, f->pkt);
    av_packet_unref(f->pkt);
    return r;
}

// 1: a picture is ready in ff_out; 0: nothing more for now; <0: error
int ff_recv(Ff *f) {
    if (!f || !f->opened) return -1;
    int r = receive(f, f->fr);
    if (r < 0 && f->native && !f->fell) {
        // the GPU cannot decode AV1 here: go on with the CPU
        f->fell = 1;
        f->native = 0;
        close_ctx(f);
        if (open_ctx(f, "libdav1d", 0) < 0) return -1;
        resend(f);
        r = receive(f, f->fr);
    }
    if (r <= 0) return r;
    AVFrame *src = f->fr;
    int64_t pts = src->pts != AV_NOPTS_VALUE ? src->pts : src->best_effort_timestamp;
    int from_gpu = src->format == AV_PIX_FMT_D3D11;
    if (from_gpu) {
        av_frame_unref(f->sw);
        if (av_hwframe_transfer_data(f->sw, src, 0) < 0) return -2;
        // the visible part is marked on the picture from the GPU
        f->sw->crop_top = src->crop_top; f->sw->crop_bottom = src->crop_bottom;
        f->sw->crop_left = src->crop_left; f->sw->crop_right = src->crop_right;
        src = f->sw;
    }
    if (src->crop_top || src->crop_bottom || src->crop_left || src->crop_right) {
        if (av_frame_apply_cropping(src, AV_FRAME_CROP_UNALIGNED) < 0) return -3;
    }
    int W = src->width, H = src->height;
    if (W < 2 || H < 2) return -4;
    int ww = W & ~1, hh = H & ~1;
    int cw = ww / 2, ch = hh / 2;
    int need = ww * hh + 2 * cw * ch;
    if (need > f->out_cap) {
        free(f->out);
        f->out = malloc((size_t)need);
        if (!f->out) { f->out_cap = 0; return -1; }
        f->out_cap = need;
    }
    uint8_t *dst = f->out;
    if (src->format == AV_PIX_FMT_YUV420P) {
        for (int y = 0; y < hh; y++) memcpy(dst + (size_t)y * ww, src->data[0] + (size_t)y * src->linesize[0], (size_t)ww);
        dst += (size_t)ww * hh;
        for (int y = 0; y < ch; y++) memcpy(dst + (size_t)y * cw, src->data[1] + (size_t)y * src->linesize[1], (size_t)cw);
        dst += (size_t)cw * ch;
        for (int y = 0; y < ch; y++) memcpy(dst + (size_t)y * cw, src->data[2] + (size_t)y * src->linesize[2], (size_t)cw);
    } else {
        if (!f->sws || f->sws_w != ww || f->sws_h != hh || f->sws_fmt != src->format) {
            if (f->sws) sws_freeContext(f->sws);
            f->sws = sws_getContext(W, H, src->format, ww, hh, AV_PIX_FMT_YUV420P, SWS_BILINEAR, NULL, NULL, NULL);
            f->sws_w = ww; f->sws_h = hh; f->sws_fmt = src->format;
            if (!f->sws) return -1;
        }
        uint8_t *dp[4] = { f->out, f->out + (size_t)ww * hh, f->out + (size_t)ww * hh + (size_t)cw * ch, NULL };
        int dl[4] = { ww, cw, cw, 0 };
        sws_scale(f->sws, (const uint8_t * const *)src->data, src->linesize, 0, H, dp, dl);
    }
    f->w = ww; f->h = hh; f->pts = pts;
    f->hw = from_gpu;
    return 1;
}

const uint8_t *ff_out(Ff *f, int *w, int *h, int64_t *pts) {
    *w = f->w; *h = f->h; *pts = f->pts;
    return f->out;
}

void ff_flush(Ff *f) {
    if (!f || !f->opened) return;
    avcodec_flush_buffers(f->ctx);
}

// ---- sound: opus, AAC, AC-3, E-AC-3, DTS (core/src/ffaud.rs) ----
#include <libavutil/channel_layout.h>
#include <libavutil/samplefmt.h>

typedef struct Ffa {
    AVCodecContext *ctx;
    AVFrame *fr;
    AVPacket *pkt;
    int codec;
    int rate, ch;
    int16_t *pcm;
    int n, cap;
} Ffa;

static const char *aname(int codec) {
    switch (codec) {
        case 0: return "opus";
        case 1: return "aac";
        case 2: return "ac3";
        case 3: return "eac3";
        case 4: return "dca";
        default: return NULL;
    }
}

void ff_aclose(Ffa *f) {
    if (!f) return;
    if (f->fr) av_frame_free(&f->fr);
    if (f->pkt) av_packet_free(&f->pkt);
    if (f->ctx) avcodec_free_context(&f->ctx);
    free(f->pcm);
    free(f);
}

// codec: 0 Opus, 1 AAC, 2 AC-3, 3 E-AC-3, 4 DTS.  extra: csd-0 (AudioSpecificConfig, OpusHead), may be NULL.
Ffa *ff_aopen(int codec, const uint8_t *extra, int extra_n) {
    const char *name = aname(codec);
    if (!name) return NULL;
    Ffa *f = calloc(1, sizeof(Ffa));
    if (!f) return NULL;
    f->codec = codec;
    f->pkt = av_packet_alloc();
    f->fr = av_frame_alloc();
    const AVCodec *c = f->pkt && f->fr ? avcodec_find_decoder_by_name(name) : NULL;
    if (!c) { ff_aclose(f); return NULL; }
    f->ctx = avcodec_alloc_context3(c);
    if (!f->ctx) { ff_aclose(f); return NULL; }
    if (extra && extra_n > 0) {
        f->ctx->extradata = av_mallocz((size_t)extra_n + AV_INPUT_BUFFER_PADDING_SIZE);
        if (!f->ctx->extradata) { ff_aclose(f); return NULL; }
        memcpy(f->ctx->extradata, extra, (size_t)extra_n);
        f->ctx->extradata_size = extra_n;
    }
    int or_ = avcodec_open2(f->ctx, c, NULL);
    if (getenv("FFA_LOG")) fprintf(stderr, "ffa: open %s (codec %s) extra %d -> %d, lavc %u.%u.%u\n", name, c->name, extra_n, or_, (avcodec_version() >> 16) & 255, (avcodec_version() >> 8) & 255, avcodec_version() & 255);
    if (or_ < 0) { ff_aclose(f); return NULL; }
    return f;
}

int ff_apush(Ffa *f, const uint8_t *d, int n) {
    if (!f || !f->ctx) return -1;
    av_packet_unref(f->pkt);
    if (n <= 0 || av_new_packet(f->pkt, n) < 0) return -1;
    memcpy(f->pkt->data, d, (size_t)n);
    int r = avcodec_send_packet(f->ctx, f->pkt);
    av_packet_unref(f->pkt);
    if (getenv("FFA_LOG")) fprintf(stderr, "ffa: send %d (codec_id %d) [%02x %02x %02x %02x %02x %02x] -> %d\n", n, f->ctx->codec_id, d[0], d[1], d[2], d[3], d[4], d[5], r);
    return r;
}

int ff_adrain(Ffa *f) { return f && f->ctx ? avcodec_send_packet(f->ctx, NULL) : -1; }
void ff_aflush(Ffa *f) { if (f && f->ctx) avcodec_flush_buffers(f->ctx); }

static float sval(const uint8_t *p, enum AVSampleFormat fmt) {
    switch (fmt) {
        case AV_SAMPLE_FMT_FLT: case AV_SAMPLE_FMT_FLTP: { float v; memcpy(&v, p, sizeof v); return v; }
        case AV_SAMPLE_FMT_DBL: case AV_SAMPLE_FMT_DBLP: { double v; memcpy(&v, p, sizeof v); return (float)v; }
        case AV_SAMPLE_FMT_S16: case AV_SAMPLE_FMT_S16P: { int16_t v; memcpy(&v, p, sizeof v); return v / 32768.0f; }
        case AV_SAMPLE_FMT_S32: case AV_SAMPLE_FMT_S32P: { int32_t v; memcpy(&v, p, sizeof v); return (float)(v / 2147483648.0); }
        case AV_SAMPLE_FMT_U8: case AV_SAMPLE_FMT_U8P: return ((int)p[0] - 128) / 128.0f;
        default: return 0;
    }
}

static int16_t c16(float v) {
    float s = v * 32768.0f;
    if (s > 32767.0f) s = 32767.0f;
    if (s < -32768.0f) s = -32768.0f;
    return (int16_t)(s >= 0 ? s + 0.5f : s - 0.5f);
}

// 1: sound is ready in ff_apcm; 0: nothing more for now; <0: error.  More than two channels come out as two.
int ff_arecv(Ffa *f) {
    if (!f || !f->ctx) return -1;
    av_frame_unref(f->fr);
    int r = avcodec_receive_frame(f->ctx, f->fr);
    if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) return 0;
    if (r < 0) return -1;
    int ch = f->fr->ch_layout.nb_channels;
    int n = f->fr->nb_samples;
    if (ch < 1 || n < 1) return 0;
    int out_ch = ch > 2 ? 2 : ch;
    if (n > f->cap) {
        free(f->pcm);
        f->pcm = malloc((size_t)n * 2 * sizeof(int16_t));
        if (!f->pcm) { f->cap = 0; return -1; }
        f->cap = n;
    }
    enum AVSampleFormat fmt = (enum AVSampleFormat)f->fr->format;
    int planar = av_sample_fmt_is_planar(fmt), bytes = av_get_bytes_per_sample(fmt);
    int k = ch > 8 ? 8 : ch;
    for (int i = 0; i < n; i++) {
        float x[8];
        for (int c = 0; c < k; c++) {
            const uint8_t *p = planar ? f->fr->data[c] + (size_t)i * bytes : f->fr->data[0] + ((size_t)i * ch + c) * bytes;
            x[c] = sval(p, fmt);
        }
        if (out_ch == 1) { f->pcm[i] = c16(x[0]); continue; }
        if (ch <= 2) { f->pcm[i * 2] = c16(x[0]); f->pcm[i * 2 + 1] = c16(x[1]); continue; }
        // the middle on both sides, what is behind a little less, no bass of its own
        float l, rr;
        if (ch == 3) { l = x[0]; rr = x[1]; }
        else if (ch == 4) { l = x[0] + 0.7f * x[2]; rr = x[1] + 0.7f * x[3]; }
        else { float mid = x[2], bl = ch == 5 ? x[3] : x[4], br = ch == 5 ? x[4] : x[5]; l = x[0] + 0.7f * (mid + bl); rr = x[1] + 0.7f * (mid + br); }
        f->pcm[i * 2] = c16(l * 0.6f);
        f->pcm[i * 2 + 1] = c16(rr * 0.6f);
    }
    f->n = n;
    f->rate = f->fr->sample_rate;
    f->ch = out_ch;
    if (getenv("FFA_LOG")) fprintf(stderr, "ffa: recv n=%d ch=%d out_ch=%d fmt=%d rate=%d\n", n, ch, out_ch, (int)fmt, f->rate);
    return 1;
}

const int16_t *ff_apcm(Ffa *f, int *n, int *rate, int *ch) {
    *n = f->n; *rate = f->rate; *ch = f->ch;
    return f->pcm;
}

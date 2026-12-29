// hwopus: the Switch's Opus decoder. The game's sound engine (Wwise) gives it every sound stored as "hardware Opus": in
// Pokémon Legends: Z-A all of the environment's sounds (water, wind, rain, crowds). The packets are standard Opus behind an
// 8 byte header; FFmpeg decodes them (the libavcodec the movies use already).
// LARECOMP_HWOPUS=0: no decoder is opened, as before (those sounds stay silent). LARECOMP_HWOPUS_LOG=1: every decoder.
#include "../hle.h"
#include "../ipc.h"
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <math.h>

#define HWOPUS_ERR(n) (111u | (uint32_t)(n) << 9)
enum { ERR_BUFFER_SMALL = HWOPUS_ERR(3), ERR_PACKET = HWOPUS_ERR(6), ERR_RATE = HWOPUS_ERR(1001), ERR_CHANNELS = HWOPUS_ERR(1002) };
enum { MAX_FRAME = 5760, MAX_CH = 8 };  // (120 ms at 48 kHz, the longest an Opus packet can be)

typedef struct {
    AVCodecContext *ctx;
    AVPacket *pkt;
    AVFrame *frame;
    uint32_t rate, channels;
    // What FFmpeg made and the game hasn't got yet, interleaved at 48 kHz. Its speech modes put out a packet's last few samples
    // with the next one, and the game's buffer has room for exactly this packet's.
    float *fifo;
    uint32_t have;  // (samples per channel)
    uint64_t packets, bad;
    uint8_t toc;    // (the first packet's first byte: its mode, for the log)
} OpusDec;

static _Atomic int g_open;
static _Atomic unsigned g_opened;

static bool logging(void) {
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_HWOPUS_LOG") && atoi(getenv("LARECOMP_HWOPUS_LOG"));
    return on;
}

static void dec_free(OpusDec *d) {
    if (!d) return;
    avcodec_free_context(&d->ctx);
    av_packet_free(&d->pkt);
    av_frame_free(&d->frame);
    free(d->fifo);
    free(d);
}

// map: NULL for the plain decoder (one stream), else which decoded channel each output channel takes
static OpusDec *dec_new(uint32_t rate, uint32_t channels, uint32_t streams, uint32_t coupled, const uint8_t *map) {
    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_OPUS);
    OpusDec *d = calloc(1, sizeof *d);
    if (!codec || !d) { dec_free(d); return NULL; }
    d->rate = rate, d->channels = channels;
    d->ctx = avcodec_alloc_context3(codec);
    d->pkt = av_packet_alloc();
    d->frame = av_frame_alloc();
    d->fifo = calloc((size_t)MAX_FRAME * 3 * channels, sizeof(float));
    uint8_t *x = av_mallocz(21 + MAX_CH + AV_INPUT_BUFFER_PADDING_SIZE);
    if (!d->ctx || !d->pkt || !d->frame || !d->fifo || !x) { av_free(x); dec_free(d); return NULL; }
    // An Ogg Opus header (RFC 7845) says the same to FFmpeg. No pre-skip: the game cuts it off itself. Mapping 255 keeps the
    // channels in the game's order (1 would sort them as Vorbis does)
    memcpy(x, "OpusHead", 8);
    x[8] = 1, x[9] = (uint8_t)channels;
    x[12] = 0x80, x[13] = 0xbb;  // 48000
    if (map) {
        x[18] = 255, x[19] = (uint8_t)streams, x[20] = (uint8_t)coupled;
        memcpy(x + 21, map, channels);
    }
    d->ctx->extradata = x, d->ctx->extradata_size = map ? 21 + (int)channels : 19;
    d->ctx->sample_rate = 48000;
    d->ctx->thread_count = 1;
    av_channel_layout_default(&d->ctx->ch_layout, (int)channels);
    if (avcodec_open2(d->ctx, codec, NULL) < 0) { dec_free(d); return NULL; }
    return d;
}

// How long a packet plays, in 48 kHz samples (RFC 6716, 3.1); 0: not a valid one
static uint32_t packet_samples(const uint8_t *p, uint32_t n) {
    if (!n) return 0;
    const uint32_t c = p[0] >> 3, frames = (p[0] & 3) == 0 ? 1 : (p[0] & 3) < 3 ? 2 : n > 1 ? p[1] & 63 : 0;
    const uint32_t len = c < 12 ? (uint32_t[]){480, 960, 1920, 2880}[c & 3] : c < 16 ? (c & 1 ? 960 : 480) : 120u << (c & 3);
    return frames * len <= MAX_FRAME ? frames * len : 0;
}

// One packet, header and all -> 16 bit samples. The result: 0 or the Switch's error
static uint32_t decode(OpusDec *d, const uint8_t *in, uint64_t in_size, int16_t *out, uint64_t out_size, bool reset, uint32_t *used,
                       uint32_t *made) {
    *used = *made = 0;
    if (!in || in_size < 8) return ERR_BUFFER_SMALL;
    const uint32_t size = (uint32_t)in[0] << 24 | (uint32_t)in[1] << 16 | (uint32_t)in[2] << 8 | in[3];  // (then the encoder's final range, unused)
    if (size > in_size - 8) return ERR_BUFFER_SMALL;
    const uint32_t want = packet_samples(in + 8, size), step = 48000 / d->rate, n = want / step, ch = d->channels;
    if (!want) { d->bad++; return ERR_PACKET; }
    if (!out || out_size < (uint64_t)n * ch * 2) return ERR_BUFFER_SMALL;
    if (reset) avcodec_flush_buffers(d->ctx), d->have = 0;

    if (av_new_packet(d->pkt, (int)size) < 0) return ERR_PACKET;
    memcpy(d->pkt->data, in + 8, size);
    const bool sent = avcodec_send_packet(d->ctx, d->pkt) >= 0;
    av_packet_unref(d->pkt);
    if (!sent) { d->bad++; return ERR_PACKET; }
    while (avcodec_receive_frame(d->ctx, d->frame) >= 0) {
        const AVFrame *f = d->frame;
        const uint32_t room = MAX_FRAME * 3 - d->have, k = (uint32_t)f->nb_samples < room ? (uint32_t)f->nb_samples : room;
        if (f->format == AV_SAMPLE_FMT_FLTP && (uint32_t)f->ch_layout.nb_channels == ch)
            for (uint32_t c = 0; c < ch; c++) {
                const float *s = (const float *)f->extended_data[c];
                for (uint32_t i = 0; i < k; i++) d->fifo[(d->have + i) * ch + c] = s[i];
            }
        else memset(d->fifo + d->have * ch, 0, (size_t)k * ch * sizeof(float));
        d->have += k;
        av_frame_unref(d->frame);
    }
    // (short by the few samples above: silence in front, once, and the later packets are then complete)
    const uint32_t gap = d->have < want ? want - d->have : 0;
    if (gap) {
        memmove(d->fifo + gap * ch, d->fifo, (size_t)d->have * ch * sizeof(float));
        memset(d->fifo, 0, (size_t)gap * ch * sizeof(float));
        d->have = want;
    }
    for (uint32_t i = 0; i < n; i++)
        for (uint32_t c = 0; c < ch; c++) {
            // (a lower rate: every step-th sample. A sound stored at that rate has nothing above it to fold back)
            const float v = d->fifo[i * step * ch + c] * 32768.0f;
            out[i * ch + c] = (int16_t)(v >= 32767.0f ? 32767 : v <= -32768.0f ? -32768 : lrintf(v));
        }
    d->have -= want;
    memmove(d->fifo, d->fifo + want * ch, (size_t)d->have * ch * sizeof(float));
    if (!d->packets++) d->toc = in[8];
    *used = size + 8, *made = n;
    return 0;
}

static void opus_decoder(Service *s, IpcReq *req, IpcResp *resp) {
    OpusDec *d = s->state;
    switch (req->cmd) {
    case 1: case 3: break;  // SetContext, ...ForMultiStream
    // DecodeInterleaved, by age: 0 2 plain, 4 5 with the time it took, 6 7 also with "start anew", 8 9 the same for longer
    // packets (the odd ones, and 2, are the multi stream decoder's)
    case 0: case 2: case 4: case 5: case 6: case 7: case 8: case 9: {
        const IpcBuf *in = in_buf(req, 0), *out = out_buf(req, 0);
        const uint64_t t0 = plat_now_ns();
        uint32_t used, made;
        resp->result = decode(d, in ? (const uint8_t *)(uintptr_t)in->addr : NULL, in ? in->size : 0,
                              out ? (int16_t *)(uintptr_t)out->addr : NULL, out ? out->size : 0,
                              req->cmd >= 6 && req->data_size && IN(uint8_t, 0), &used, &made);
        if (resp->result) {
            static _Atomic int said;
            if (said++ < 10) LOG("[hwopus] packet not decoded (%#x, %llu bytes in, %llu out)\n", resp->result,
                                 (unsigned long long)(in ? in->size : 0), (unsigned long long)(out ? out->size : 0));
        }
        OUT(uint32_t, 0) = used;
        OUT(uint32_t, 4) = made;
        if (req->cmd >= 4) OUT(uint64_t, 8) = (plat_now_ns() - t0) / 1000;
        resp_size(resp, req->cmd >= 4 ? 16 : 8);
        break;
    }
    default: LOG("[hwopus] IHardwareOpusDecoder cmd %u (ok)\n", req->cmd);
    }
}
static void decoder_close(Service *s) {
    OpusDec *d = s->state;
    const int left = --g_open;
    if (logging()) LOG("[hwopus] closed: %u Hz, %u ch, mode %u, %llu packets (%llu bad), %d still open\n", d->rate, d->channels, d->toc >> 3, (unsigned long long)d->packets, (unsigned long long)d->bad, left);
    dec_free(d);
    s->state = NULL;
}

static uint32_t check(uint32_t rate, uint32_t channels, uint32_t most) {
    if (rate != 48000 && rate != 24000 && rate != 16000 && rate != 12000 && rate != 8000) return ERR_RATE;
    return channels < 1 || channels > most ? ERR_CHANNELS : 0;
}
// The memory a game sets aside for a decoder (ours don't use it): about what the Switch asks for
static uint32_t work_size(uint32_t streams, uint32_t coupled, uint32_t channels) {
    return 0x4000 + streams * 0x4800 + coupled * 0x2800 + channels * 0x3000;
}

SERVICE("hwopus", hwopus) {
    (void)s;
    static _Atomic int known = -1;
    int off = known;
    if (off < 0) {
        off = getenv("LARECOMP_HWOPUS") && !atoi(getenv("LARECOMP_HWOPUS"));
        // (an FFmpeg built without swresample has none, and says nothing: the game stops at a decoder that won't open, so it is
        // told there is no such thing, and only its Opus sounds stay silent)
        if (!off && !avcodec_find_decoder(AV_CODEC_ID_OPUS)) off = 1, LOG("[hwopus] this FFmpeg has no Opus decoder: the environment's sounds stay silent\n");
        known = off;
    }
    const bool multi = req->cmd == 2 || req->cmd == 3 || req->cmd == 6 || req->cmd == 7 || req->cmd == 9;
    if (req->cmd > 9) { LOG("[hwopus] cmd %u (ok)\n", req->cmd); return; }
    // {rate, channels, ...} in the message; for several streams {rate, channels, streams, coupled ones, ..., mapping} in a buffer,
    // the mapping at 0x10, or at 0x18 in the later form (which says first whether packets longer than 20 ms come)
    uint32_t rate = 0, channels = 0, streams = 1, coupled = 0;
    const uint8_t *map = NULL;
    if (multi) {
        const IpcBuf *b = in_buf(req, 0);
        const uint32_t at = req->cmd >= 6 ? 0x18 : 0x10;
        if (!b || b->size < at + MAX_CH) { resp->result = ERR_BUFFER_SMALL; return; }
        const uint32_t *p = (const uint32_t *)(uintptr_t)b->addr;
        rate = p[0], channels = p[1], streams = p[2], coupled = p[3];
        map = (const uint8_t *)p + at;
    } else if (req->data_size >= 8) rate = IN(uint32_t, 0), channels = IN(uint32_t, 4), coupled = channels == 2;
    resp->result = check(rate, channels, multi ? MAX_CH : 2);
    if (!resp->result && multi && (!streams || streams > 255 || coupled > streams || streams + coupled > 255)) resp->result = ERR_CHANNELS;
    if (resp->result) { LOG("[hwopus] cmd %u: %u Hz, %u channels, %u + %u streams: not supported\n", req->cmd, rate, channels, streams, coupled); return; }
    if (req->cmd == 1 || req->cmd == 3 || req->cmd == 5 || req->cmd >= 7) {  // GetWorkBufferSize...
        OUT(uint32_t, 0) = off ? 0 : work_size(streams, coupled, channels);
        resp_size(resp, 4);
        return;
    }
    // 0 2 4 6: OpenHardwareOpusDecoder...
    OpusDec *d = off ? NULL : dec_new(rate, channels, streams, coupled, map);
    if (!d) { resp->result = ERR_PACKET; if (!off) LOG("[hwopus] FFmpeg has no Opus decoder for %u channels\n", channels); return; }
    const unsigned nth = ++g_opened;
    const int open = ++g_open;
    if (nth == 1 || logging()) LOG("[hwopus] decoder %u opened: %u Hz, %u ch, %u + %u streams (%d open)\n", nth, rate, channels, streams, coupled, open);
    Service *svc = service_new("IHardwareOpusDecoder", opus_decoder, d);
    svc->on_close = decoder_close;
    ipc_return_object(resp, svc);
}

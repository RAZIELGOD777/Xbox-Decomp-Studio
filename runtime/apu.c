/* The audio processor (MCPX APU), from the game's side: its registers at 0xFE800000, the voice
 * processor's command window at 0xFE820000 and its two DSPs' command mailboxes. Written for this
 * project from how the games' DirectSound drivers use the hardware; the voice lists, the idle-voice
 * trap and the voice-off notifier follow xemu's hw/xbox/mcpx/apu/vp/vp.c (LGPL-2.1-or-later,
 * (c) 2012 espes, 2018-2019 Jannik Vogel, 2019-2025 Matt Borgerson), here under GPL-2.0 as the
 * LGPL allows. */
#define _GNU_SOURCE
#include "xbox.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>

typedef int16_t i16;
typedef int8_t i8;
volatile u32 *apu;              /* our untrapped view of the registers */
#define AREG(o) apu[(o) / 4]
static inline volatile u32 *ram(u32 phys) { return hw_ram(phys); }

static int trace = -1;
/* "voice went idle" traps (method 0x8000, parameter = voice handle), which the driver asks for with
 * FETFORCE1 bit 15. As in xemu (hw/xbox/mcpx/apu/vp/vp.c, LGPL-2.1+): the voice processor walks its
 * three voice lists (2D, 3D, multipass: top-of-list registers 0x2054, 0x2060, 0x206C, linked through
 * the low half of each record's +0x7C) every frame, and reports a voice that is on a list but no
 * longer active (state bit 21). A voice is only reported while the driver still has it on a list. */
static u32 idle_sent;
/* reported already: the driver unlinks the voice in its own time (a DPC after the trap), and must
 * not hear about it twice (it frees the voice the first time). Cleared by the next VOICE_ON. */
static u8 idle_told[0x10000 / 8];
static const u32 list_top[3] = {0x2054, 0x2060, 0x206C};
static u16 idle_q[256];
static volatile u32 idle_head, idle_tail;
static int list_walk = -1;   /* XR_APU_LISTWALK=1: find idle voices by walking the lists every frame */
static u32 vp_methods, vp_counts[0x4000];

/* ---- the voice processor. A voice (handle 0…255) has a 128-byte record in memory (VPVADDR, 0x202C)
 * that the driver also reads: +0x04 format, +0x54 state, +0x58 play position (samples), +0x7C pitch
 * (high half) and next voice (low half). Streams (format bit 24) play from scatter lists: each voice
 * owns two lists, A and B (list numbers handle*2 and handle*2+1), of up to 16 segments; a segment is an
 * address and a sample count. When a list has played, the driver's notifier for it (16 bytes at
 * FENADDR (0x115C) + (2 + handle*4 + list)*16) gets status 1 at byte 15, and interrupt bit 6 fires. */
typedef struct { u32 addr, len; } Segment;
static Segment segs[256 * 2 * 16];
typedef struct {
    u8 on, paused, cur;          /* playing; paused; list now playing (0 A, 1 B) */
    u8 count[2];                 /* segments queued in each list (0: empty) */
    u16 first[2];                /* first segment of each list */
    u32 seg, pos;                /* segment within the list; samples played in it */
    u32 list_pos;                /* samples played in the list (the record's +0x58) */
    double frac;
} Voice;
static Voice voices[256];
static u32 cur_voice, ssl_base, notifies, lists_done;
/* buffer voices read their samples through the scatter-gather table: entry i maps bytes
 * [i*4096, i*4096+4096) of the voice processor's buffer space to a physical page */
static u32 sge[0x10000], cur_sge, nsge;
static pthread_mutex_t vp_lock = PTHREAD_MUTEX_INITIALIZER;

static volatile u32 *voice_rec(u32 h) {
    u32 base = AREG(0x202C);
    return base ? ram(base + (h & 0xFF) * 0x80) : NULL;
}
static int voice_is_stream(u32 h) {
    volatile u32 *r = voice_rec(h);
    return r && (r[1] & 0x01000000);
}
/* a list has played: mark its notifier done and tell the driver */
static u32 notify_pending;
static void list_done(u32 h, u32 list) {
    u32 base = AREG(0x115C);
    if (base) {
        volatile u8 *n = (volatile u8 *)ram(base + (2 + h * 4 + list) * 16);
        n[14] = 1;   /* envelope state (xemu sets 1 too) */
        n[15] = 1;   /* done, success */
        notifies++;
    }
    lists_done++;
    notify_pending = 1;
}

/* SET_VOICE_* methods that the front end copies into the current voice's record: method, record
 * offset, bits taken */
static const struct { u16 m, off; u32 mask; } rec_fields[] = {
    {0x300, 0x00, ~0u}, {0x304, 0x04, ~0u}, {0x308, 0x08, ~0u}, {0x30C, 0x0C, ~0u}, {0x310, 0x10, ~0u},
    {0x314, 0x14, ~0u}, {0x318, 0x18, ~0u}, {0x31C, 0x1C, ~0u}, {0x360, 0x60, ~0u}, {0x364, 0x64, ~0u},
    {0x368, 0x68, ~0u}, {0x36C, 0x6C, ~0u}, {0x370, 0x70, ~0u}, {0x374, 0x74, ~0u}, {0x378, 0x78, ~0u},
    {0x37C, 0x7C, 0xFFFF0000u},                     /* pitch; the low half links the voice lists */
    {0x3A0, 0x20, 0x00FFFFFFu}, {0x3A4, 0x24, 0x00FFFFFFu}, {0x3D8, 0x58, 0x00FFFFFFu}, {0x3DC, 0x5C, 0x00FFFFFFu},
};

static void vp_method(u32 m, u32 v) {
    Voice *vc;
    volatile u32 *r;
    for (unsigned i = 0; i < sizeof rec_fields / sizeof rec_fields[0]; i++)
        if (rec_fields[i].m == m && (r = voice_rec(cur_voice))) {
            u32 k = rec_fields[i].off / 4, mk = rec_fields[i].mask;
            r[k] = (r[k] & ~mk) | (v & mk);
            return;
        }
    switch (m) {
    case 0x120: AREG(0x1118) = v; break;            /* SET_ANTECEDENT_VOICE: FEAV, list (bits 16-17) or voice */
    case 0x124:                                     /* VOICE_ON: active (state bit 21) */
        vc = &voices[v & 0xFF];
        vc->on = 1; vc->paused = 0; vc->cur = 0; vc->seg = vc->pos = vc->list_pos = 0; vc->frac = 0;
        idle_told[(v & 0xFFFF) / 8] &= (u8)~(1u << (v & 7));
        if ((r = voice_rec(v))) {
            r[0x54 / 4] = (r[0x54 / 4] & ~0x00140000u) | 0x00200000u;
            /* onto a list: at the top of the one FEAV names, or after its antecedent voice (as xemu) */
            u32 feav = AREG(0x1118), lst = (feav >> 16) & 3, h = v & 0xFFFF;
            if (lst) {
                u32 top = list_top[lst - 1];
                r[0x7C / 4] = (r[0x7C / 4] & 0xFFFF0000u) | (AREG(top) & 0xFFFF);
                AREG(top) = h;
            } else if ((feav & 0xFFFF) != 0xFFFF) {
                volatile u32 *a = voice_rec(feav & 0xFFFF);
                if (a) {
                    r[0x7C / 4] = (r[0x7C / 4] & 0xFFFF0000u) | (a[0x7C / 4] & 0xFFFF);
                    a[0x7C / 4] = (a[0x7C / 4] & 0xFFFF0000u) | h;
                }
            }
        }
        break;
    case 0x128: case 0x12C:                         /* VOICE_OFF, VOICE_RELEASE (no envelopes yet: off now) */
        voices[v & 0xFF].on = 0;
        if ((r = voice_rec(v))) r[0x54 / 4] &= ~0x00340000u;
        if ((AREG(0x1504) & 0x8000) && idle_tail - idle_head < 256) idle_q[idle_tail++ & 255] = (u16)(v & 0xFFFF);
        /* as xemu's voice_off: the voice's notifier says done (a stream's: the list it was playing) */
        list_done(v & 0xFF, voice_is_stream(v) ? (voices[v & 0xFF].cur & 1) : 0);
        lists_done--;
        break;
    case 0x140:                                     /* VOICE_PAUSE: bit 18 pauses, clear resumes */
        voices[v & 0xFF].paused = (v >> 18) & 1;
        if ((r = voice_rec(v))) r[0x54 / 4] = (r[0x54 / 4] & ~0x00040000u) | (v & 0x00040000u);
        break;
    case 0x190: ssl_base = v & 0x3FFFC0; break;     /* SET_CURRENT_SSL: which 64 segments 0x600… address */
    case 0x804: cur_sge = v & 0xFFFF; break;        /* SET_CURRENT_INBUF_SGE */
    case 0x808: if (!sge[cur_sge]) nsge++; sge[cur_sge] = v; break;   /* SET_CURRENT_INBUF_SGE_OFFSET: the page */
    case 0x2F8: cur_voice = v & 0xFF; break;        /* SET_CURRENT_VOICE */
    case 0x320: case 0x35C: {                       /* SET_VOICE_SSL_A / _B: first segment << 8 | count */
        int l = m == 0x35C;
        vc = &voices[cur_voice];
        vc->first[l] = (u16)((v >> 8) & 0xFFFF);
        vc->count[l] = (u8)(v & 0xFF);
        break;
    }
    default:
        if (m >= 0x600 && m < 0x800) {              /* SET_SSL_SEGMENT_OFFSET / _LENGTH */
            u32 i = (ssl_base + (m - 0x600) / 8) % (sizeof segs / sizeof segs[0]);
            if (m & 4) segs[i].len = v & 0xFFFF; else segs[i].addr = v;
        }
    }
}

/* 2 to the power x, for pitches and volumes (no maths library needed) */
static double pow2(double x) {
    int i = (int)x;
    if (x < i) i--;
    double f = (x - i) * 0.6931471805599453, term = 1, sum = 1;
    for (int k = 1; k < 12; k++) { term *= f / k; sum += term; }
    while (i > 0) { sum *= 2; i--; }
    while (i < 0) { sum /= 2; i++; }
    return sum;
}

/* ---- reading samples. The voice format (record +0x04): bits 30-31 container (0 8-bit, 1 16-bit,
 * 2 ADPCM, 3 32-bit), 28-29 sample size (0 unsigned 8, 1 signed 16, 2 signed 24, 3 signed 32), 27
 * stereo, 25 loop, 24 stream. Streams read from their segments' physical addresses; buffer voices
 * from the voice processor's buffer space, mapped to memory page by page by the scatter-gather table.
 * ADPCM is the IMA kind in blocks of 36 bytes per channel (a 4-byte header: first sample and step
 * index, then 4-byte groups of 8 samples, channels taking turns), 64 samples a block. */
static u8 rd8(int buffer_space, u32 a) {
    if (buffer_space) {
        u32 page = sge[(a >> 12) & 0xFFFF];
        if (!page) return 0;
        a = page + (a & 0xFFF);
    }
    return *((volatile u8 *)ram(a & ~3u) + (a & 3));
}
static const i16 ima_step[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88,
    97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658,
    724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660,
    4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818,
    18500, 20350, 22385, 24623, 27086, 29794, 32767};
static const i8 ima_index[8] = {-1, -1, -1, -1, 2, 4, 6, 8};
typedef struct { u32 key; int valid; i16 s[64][2]; } AdpcmCache;
static AdpcmCache acache[256];
static void adpcm_block(AdpcmCache *c, int bs, u32 a, int ch) {
    for (int k = 0; k < ch; k++) {
        int pred = (i16)(rd8(bs, a + k * 4) | rd8(bs, a + k * 4 + 1) << 8), idx = rd8(bs, a + k * 4 + 2);
        if (idx > 88) idx = 88;
        c->s[0][k] = (i16)pred;
        int n = 1;
        for (int g = 0; g < 8 && n < 64; g++)
            for (int b = 0; b < 4 && n < 64; b++) {
                u8 byte = rd8(bs, a + ch * 4 + (g * ch + k) * 4 + b);
                for (int h = 0; h < 2 && n < 64; h++) {
                    int nib = h ? byte >> 4 : byte & 15, step = ima_step[idx], d = step >> 3;
                    if (nib & 1) d += step >> 2;
                    if (nib & 2) d += step >> 1;
                    if (nib & 4) d += step;
                    pred += (nib & 8) ? -d : d;
                    if (pred > 32767) pred = 32767;
                    if (pred < -32768) pred = -32768;
                    idx += ima_index[nib & 7];
                    if (idx < 0) idx = 0;
                    if (idx > 88) idx = 88;
                    c->s[n++][k] = (i16)pred;
                }
            }
    }
    if (ch == 1) for (int i = 0; i < 64; i++) c->s[i][1] = c->s[i][0];
}
/* sample number i of the data at a (in buffer space or physical memory): left and right */
static void fetch(u32 h, u32 fmt, int bs, u32 a, u32 i, int *l, int *r) {
    int ch = (fmt >> 27) & 1 ? 2 : 1, cont = fmt >> 30, size = (fmt >> 28) & 3;
    if (cont == 2) {
        u32 blk = a + (i / 64) * 36 * ch;
        AdpcmCache *c = &acache[h];
        if (!c->valid || c->key != blk) { adpcm_block(c, bs, blk, ch); c->key = blk; c->valid = 1; }
        *l = c->s[i % 64][0]; *r = c->s[i % 64][1];
        return;
    }
    int w = cont == 0 ? 1 : cont == 1 ? 2 : 4;
    int v[2];
    for (int k = 0; k < ch; k++) {
        u32 p = a + (i * ch + k) * w;
        if (w == 1) v[k] = size == 0 ? (rd8(bs, p) - 128) << 8 : (i8)rd8(bs, p) << 8;
        else if (w == 2) v[k] = (i16)(rd8(bs, p) | rd8(bs, p + 1) << 8);
        else v[k] = (int32_t)(rd8(bs, p) | rd8(bs, p + 1) << 8 | rd8(bs, p + 2) << 16 | (u32)rd8(bs, p + 3) << 24) >> 16;
    }
    *l = v[0]; *r = ch == 2 ? v[1] : v[0];
}

/* ---- volumes. Each voice feeds up to 8 mix bins (record +0x00 bins 0-5, 5 bits each, +0x04 bins 6
 * and 7) with an attenuation each (12 bits, 1/64 dB steps; 0xFFF is silence) packed in +0x60/64/68.
 * Bins 0-5 are the speakers (front left, front right, centre, low frequency, back left, back right);
 * the rest feed the effects processor, which is not emulated. Stereo voices send the left channel to
 * the even slots and the right to the odd ones. */
static float atten[4096];
static void voice_gains(volatile u32 *r, float g[4]) {        /* left->L, left->R, right->L, right->R */
    u32 vb = r[0], fmt = r[1], va = r[0x60 / 4], vbv = r[0x64 / 4], vc = r[0x68 / 4];
    u32 bin[8] = {vb & 31, (vb >> 5) & 31, (vb >> 10) & 31, (vb >> 16) & 31, (vb >> 21) & 31, (vb >> 26) & 31, fmt & 31, (fmt >> 5) & 31};
    u32 vol[8] = {(va >> 4) & 0xFFF, va >> 20, (vbv >> 4) & 0xFFF, vbv >> 20, (vc >> 4) & 0xFFF, vc >> 20,
                  (va & 15) | (vbv & 15) << 4 | (vc & 15) << 8, ((va >> 16) & 15) | ((vbv >> 16) & 15) << 4 | ((vc >> 16) & 15) << 8};
    int stereo = (fmt >> 27) & 1;
    g[0] = g[1] = g[2] = g[3] = 0;
    for (int k = 0; k < 8; k++) {
        float a = atten[vol[k]], gl, gr;
        switch (bin[k]) {
        case 0: case 4: gl = a; gr = 0; break;
        case 1: case 5: gl = 0; gr = a; break;
        case 2: gl = gr = a * 0.7071f; break;
        default: continue;                                  /* LFE and effects sends */
        }
        int from = stereo ? (k & 1) : -1;                   /* -1: both channels (mono) */
        if (from != 1) { g[0] += gl; g[1] += gr; }
        if (from != 0 && stereo) { g[2] += gl; g[3] += gr; }
    }
    if (!stereo) { g[2] = g[0]; g[3] = g[1]; g[0] *= 0.5f; g[1] *= 0.5f; g[2] *= 0.5f; g[3] *= 0.5f; }
}

/* ---- mixing: every voice plays on by n output frames (48 kHz) at its own pitch, into out (stereo) */
static float mixbuf[2 * 4800];
static float master = 1.0f;                     /* XR_VOLUME=0…1 */
static u32 voices_heard;
static void stream_advance(u32 h, Voice *vc) {
    vc->pos++; vc->list_pos++;
    Segment *s = &segs[(vc->first[vc->cur] + vc->seg) % (sizeof segs / sizeof segs[0])];
    if (vc->pos < (s->len ? s->len : 1)) return;
    vc->pos = 0;
    if (++vc->seg < vc->count[vc->cur]) return;
    list_done(h, vc->cur);                                  /* the list has played: on to the other */
    vc->count[vc->cur] = 0;
    vc->seg = 0; vc->list_pos = 0;
    vc->cur ^= 1;
}
static void mix(u32 n, i16 *out) {
    if (n > 4800) n = 4800;
    memset(mixbuf, 0, n * 2 * sizeof(float));
    u32 heard = 0;
    for (u32 h = 0; h < 256; h++) {
        Voice *vc = &voices[h];
        volatile u32 *r;
        if (!vc->on || vc->paused || !(r = voice_rec(h))) continue;
        u32 fmt = r[1];
        int stream = (fmt >> 24) & 1;
        if (stream && !vc->count[vc->cur]) continue;
        double step = pow2((int16_t)(r[0x7C / 4] >> 16) / 4096.0);
        float g[4];
        voice_gains(r, g);
        int audible = g[0] + g[1] + g[2] + g[3] > 0.0001f;
        heard += audible;
        u32 cbo = r[0x58 / 4] & 0xFFFFFF, lbo = r[0x24 / 4] & 0xFFFFFF, ebo = r[0x5C / 4] & 0xFFFFFF, base = r[0x20 / 4] & 0xFFFFFF;
        for (u32 i = 0; i < n; i++) {
            if (stream && !vc->count[vc->cur]) break;       /* ran dry: wait for the next list */
            if (audible) {                                  /* between this sample and the next */
                int l, rr, l2, r2;
                if (stream) {
                    Segment *s = &segs[(vc->first[vc->cur] + vc->seg) % (sizeof segs / sizeof segs[0])];
                    fetch(h, fmt, 0, s->addr, vc->pos, &l, &rr);
                    if (vc->pos + 1 < s->len) fetch(h, fmt, 0, s->addr, vc->pos + 1, &l2, &r2);
                    else { l2 = l; r2 = rr; }
                } else {
                    fetch(h, fmt, 1, base, cbo, &l, &rr);
                    u32 nx = cbo + 1 <= ebo ? cbo + 1 : ((fmt >> 25) & 1) ? lbo : cbo;
                    fetch(h, fmt, 1, base, nx, &l2, &r2);
                }
                float t = (float)vc->frac, fl = l + (l2 - l) * t, fr = rr + (r2 - rr) * t;
                mixbuf[i * 2] += fl * g[0] + fr * g[2];
                mixbuf[i * 2 + 1] += fl * g[1] + fr * g[3];
            }
            vc->frac += step;
            while (vc->frac >= 1.0) {
                vc->frac -= 1.0;
                if (stream) { stream_advance(h, vc); if (!vc->count[vc->cur]) break; continue; }
                if (++cbo <= ebo) continue;
                if ((fmt >> 25) & 1) { cbo = lbo; continue; }  /* loops */
                vc->on = 0;                                     /* played to the end */
                r[0x54 / 4] &= ~0x00200000u;
                break;
            }
            if (!vc->on) break;
        }
        if (stream) r[0x58 / 4] = (r[0x58 / 4] & 0xFF000000u) | (vc->list_pos & 0xFFFFFF);
        else r[0x58 / 4] = (r[0x58 / 4] & 0xFF000000u) | (cbo & 0xFFFFFF);
    }
    voices_heard = heard;
    for (u32 i = 0; i < n * 2; i++) {
        float v = mixbuf[i] * master;
        out[i] = v > 32767 ? 32767 : v < -32768 ? -32768 : (i16)v;
    }
}

/* ---- sound out: mixed frames go into a ring that a writer thread feeds to the desktop's sound
 * server (pw-cat, pacat or aplay, raw 48 kHz 16-bit stereo through a pipe). XR_AUDIO=0: silent;
 * XR_WAV=file also records what was played. */
#define RING 16384
static i16 ring[RING * 2];
static volatile u32 ring_in, ring_out;
static u32 dropped;
static FILE *player, *wav;
static u32 wav_frames;
static void *writer_thread(void *arg) {
    (void)arg;
    while (!quitting) {
        u32 in = ring_in, out = ring_out;
        if (in == out) { usleep(2000); continue; }
        u32 n = in - out, at = out % RING;
        if (n > RING - at) n = RING - at;
        if (fwrite(&ring[at * 2], 4, n, player) != n) { rt_log("apu: the sound player stopped"); return NULL; }
        fflush(player);
        ring_out = out + n;
    }
    return NULL;
}
static void sound_open(void) {
    signal(SIGPIPE, SIG_IGN);
    if (getenv("XR_VOLUME")) master = (float)atof(getenv("XR_VOLUME"));
    const char *w = getenv("XR_WAV");
    if (w && (wav = fopen(w, "wb"))) {
        static const u8 hdr[44] = {'R','I','F','F',0,0,0,0,'W','A','V','E','f','m','t',' ',16,0,0,0,1,0,2,0,
                                   0x80,0xBB,0,0,0,0xEE,2,0,4,0,16,0,'d','a','t','a',0,0,0,0};
        fwrite(hdr, 1, 44, wav);
    }
    const char *a = getenv("XR_AUDIO");
    if (a && !strcmp(a, "0")) return;
    static const char *cmds[] = {
        "exec env -u LD_LIBRARY_PATH -u LD_PRELOAD pw-cat --playback --raw --format s16 --rate 48000 --channels 2 --latency 60ms - 2>/dev/null",
        "exec env -u LD_LIBRARY_PATH -u LD_PRELOAD pacat --raw --format s16le --rate 48000 --channels 2 --latency-msec 60 2>/dev/null",
        "exec env -u LD_LIBRARY_PATH -u LD_PRELOAD aplay -q -t raw -f S16_LE -r 48000 -c 2 2>/dev/null"};
    static const char *names[] = {"pw-cat", "pacat", "aplay"};
    for (int i = 0; i < 3; i++) {
        char probe[64];
        snprintf(probe, sizeof probe, "command -v %s >/dev/null 2>&1", names[i]);
        if (system(probe) != 0) continue;
        if (!(player = popen(cmds[i], "w"))) continue;
        fcntl(fileno(player), F_SETPIPE_SZ, 8192);
        rt_log("apu: sound plays through %s", names[i]);
        pthread_t t;
        pthread_create(&t, NULL, writer_thread, NULL);
        return;
    }
    rt_log("apu: no sound player found (pw-cat, pacat, aplay): silent");
}
static u32 frames_mixed;
static void sound_out(const i16 *f, u32 n) {
    frames_mixed += n;
    if (wav) {
        fwrite(f, 4, n, wav);
        wav_frames += n;
        if ((wav_frames & ~4095u) != ((wav_frames - n) & ~4095u)) {   /* keep the header's sizes current */
            long at = ftell(wav);
            u32 d = wav_frames * 4, rf = d + 36;
            fseek(wav, 4, SEEK_SET); fwrite(&rf, 4, 1, wav);
            fseek(wav, 40, SEEK_SET); fwrite(&d, 4, 1, wav);
            fseek(wav, at, SEEK_SET);
            fflush(wav);
        }
    }
    if (!player) return;
    for (u32 i = 0; i < n; i++) {
        if (ring_in - ring_out >= RING) { dropped += n - i; return; }
        ring[(ring_in % RING) * 2] = f[i * 2];
        ring[(ring_in % RING) * 2 + 1] = f[i * 2 + 1];
        ring_in++;
    }
}

/* a register or method the game wrote (addr: offset in the APU window; old: the value before) */
void apu_write(u32 off, u32 old) {
    u32 v = AREG(off);
    if (trace < 0) trace = getenv("XR_TRACE_APU") ? atoi(getenv("XR_TRACE_APU")) : 0;
    if (off == 0x1000) { AREG(0x1000) = old & ~v; return; }          /* interrupt status: write 1 to clear */
    if (off == 0x1100 && getenv("XR_TRACE_FECTL")) rt_log("apu: FECTL %08X -> %08X", old, v);
    if (off == 0x1100 && !(v & 0xE0) && (v & 0xF00) == 0xF00)        /* front end running again: trap over */
        AREG(0x1100) = v & ~0xF00u;
    if (off >= 0x20000 && off < 0x30000) {                            /* voice processor methods */
        u32 m = off - 0x20000;
        vp_methods++;
        vp_counts[(m / 4) & 0x3FFF]++;
        if (trace > 0) { trace--; rt_log("apu: vp method %04X = %08X", m, v); }
        pthread_mutex_lock(&vp_lock);
        vp_method(m, v);
        pthread_mutex_unlock(&vp_lock);
        return;
    }
    if (trace > 0) { trace--; rt_log("apu: reg %05X = %08X (was %08X)", off, v, old); }
}

/* ---- the DSPs' command mailbox: DirectSound posts a command (e.g. "load this effects image") at
 * offset 0x810 of the DSP's first scratch page and waits for the DSP's loader to clear it. Until the
 * DSPs are emulated, commands are acknowledged straight away. */
void apu_tick(void) {
    static u32 acks[2];
    if (!apu) return;
    for (int d = 0; d < 2; d++) {                     /* GP (scratch table at 0x2040), EP (0x2048) */
        u32 tbl = AREG(0x2040 + d * 8);
        if (!tbl || tbl >= 0x04000000u) continue;
        u32 page = *ram(tbl);
        if (!page || page >= 0x04000000u) continue;
        volatile u32 *box = ram(page + 0x810);
        if (*box && *box < 0x100) {                   /* a command number, not other data */
            if (acks[d]++ < 4) rt_log("apu: %s DSP command %u acknowledged", d ? "EP" : "GP", *box);
            *box = 0;
        }
    }
}

void apu_summary(void) {
    if (!apu) return;
    char b[1000]; int n = 0;
    for (int k = 0; k < 40; k++) {
        u32 best = 0, bi = 0;
        for (u32 i = 0; i < 0x4000; i++) if (vp_counts[i] > best) { best = vp_counts[i]; bi = i; }
        if (!best) break;
        n += snprintf(b + n, sizeof b - n, " %04X×%u", bi * 4, best);
        vp_counts[bi] = 0;
    }
    rt_log("apu: %u voice processor methods:%s", vp_methods, b);
    int shown = 0;
    for (u32 h = 0; h < 256 && shown < 24; h++) {
        volatile u32 *r = voice_rec(h);
        if (!voices[h].on || !r) continue;
        shown++;
        rt_log("apu: voice %u%s: format %08X base %06X loop %06X end %06X pos %06X pitch %d vol %08X %08X%s", h,
               voices[h].paused ? " (paused)" : "", r[1], r[0x20 / 4] & 0xFFFFFF, r[0x24 / 4] & 0xFFFFFF, r[0x5C / 4] & 0xFFFFFF,
               r[0x58 / 4] & 0xFFFFFF, (int16_t)(r[0x7C / 4] >> 16), r[0x60 / 4], r[0x64 / 4], (r[1] & 0x01000000) ? " stream" : "");
    }
    rt_log("apu: %u scatter-gather pages set (entry 0 = %08X, 1 = %08X)", nsge, sge[0], sge[1]);
    rt_log("apu: %u frames of sound mixed, %u played (%u dropped), %u voices audible at the end%s", frames_mixed, ring_out, dropped, voices_heard,
           player ? "" : " (no player)");
    rt_log("apu: %u voice-idle traps delivered; %u stream lists played, %u notifiers written", idle_sent, lists_done, notifies);
}

/* ---- the audio interrupt (IRQ 5): front-end traps (a voice went idle: bit 4) and notifiers (bit 6).
 * Bit 0 is the summary bit the handler checks first. */
static void raise_irq(KThreadInfo *t) {
    u8 old = *(u8 *)(t->kpcr + 0x24);
    *(u8 *)(t->kpcr + 0x24) = 0x1C - 5;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    KThreadInfo *was = cpu_owner_info;
    cpu_take();
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double ms = (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
    if (ms > 50 && getenv("XR_TRACE_FECTL"))
        rt_log("apu: interrupt waited %.0f ms for the CPU (status %08X); thread %d had it, in call %d from %08X, last seen at %08X", ms, AREG(0x1000),
               was ? (int)was->id : -1, was ? was->in_call : -2, was ? was->call_from : 0, was ? was->last_eip : 0);
    kernel_interrupt(0x35);
    cpu_give();
    *(u8 *)(t->kpcr + 0x24) = old;
}

static u64 mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u64)ts.tv_sec * 1000000000ull + (u64)ts.tv_nsec;
}

/* the audio processor's own thread: every millisecond the voices play on, then any trap or
 * notification is handed to the game's interrupt handler */
void *apu_thread(void *arg) {
    /* Launch the host player before installing Xbox segment state on this thread. */
    sound_open();
    (void)arg;
    KThreadInfo *t = calloc(1, sizeof *t);
    thread_setup_current(t, 0, 0);
    for (int i = 0; i < 4096; i++) atten[i] = i >= 0xFFF ? 0 : (float)pow2(-(i / 64.0) / 6.0206);
    static i16 frames[2 * 4800];
    u64 start = mono_ns(), made = 0;                  /* frames mixed since the start */
    u32 raised = 0;
    while (!quitting) {
        usleep(1000);
        u64 want = (mono_ns() - start) * 48 / 1000000;
        if (want > made + 2400) made = want - 2400;   /* after a stall, don't race to catch up */
        u32 n = (u32)(want - made);
        made = want;
        apu_tick();
        pthread_mutex_lock(&vp_lock);
        mix(n, frames);
        pthread_mutex_unlock(&vp_lock);
        sound_out(frames, n);
        u32 ien = AREG(0x1004);
        if (!(ien & 1)) continue;
        u32 bits = 0;
        /* a front-end trap waiting, and the front end free to take it */
        u32 h = 0xFFFF;
        if (list_walk < 0) list_walk = getenv("XR_APU_LISTWALK") ? atoi(getenv("XR_APU_LISTWALK")) : 0;
        int fe_free = (AREG(0x1504) & 0x8000) && !(AREG(0x1100) & 0xF00) && (ien & 0x10) && !(AREG(0x1000) & 0x10);
        /* a voice turned off: reported once, if it is still off (not started again meanwhile) */
        while (fe_free && !list_walk && h == 0xFFFF && idle_head != idle_tail) {
            u32 x = idle_q[idle_head++ & 255];
            volatile u32 *r = voice_rec(x);
            if (r && !(r[0x54 / 4] & 0x00200000u) && !(idle_told[x / 8] & (1u << (x & 7)))) h = x;
        }
        if (fe_free && list_walk)
            for (int l = 0; l < 3 && h == 0xFFFF; l++)
                for (u32 x = AREG(list_top[l]) & 0xFFFF, k = 0; x != 0xFFFF && k < 256; k++) {
                    volatile u32 *r = voice_rec(x);
                    if (!r) break;
                    if (!(r[0x54 / 4] & 0x00200000u) && !(idle_told[x / 8] & (1u << (x & 7)))) { h = x; break; }
                    x = r[0x7C / 4] & 0xFFFF;
                }
        if (h != 0xFFFF) {
            idle_told[h / 8] |= (u8)(1u << (h & 7));
            AREG(0x1300) = 0x8000;
            AREG(0x1304) = h;
            AREG(0x1100) = (AREG(0x1100) & ~0xE0u) | 0xF00 | 0x80;   /* reason: requested; front end halted */
            bits |= 0x10;
            if (idle_sent++ < 4) rt_log("apu: voice %u is idle", h);
        }
        if (notify_pending && (ien & 0x60)) { notify_pending = 0; bits |= ien & 0x60; }   /* FENINTSTS, FEVINTSTS */
        if (!bits) continue;
        AREG(0x1000) |= bits | 1;
        if (raised++ == 0) rt_log("apu: first audio interrupt (enabled %08X)", ien);
        raise_irq(t);
    }
    return NULL;
}

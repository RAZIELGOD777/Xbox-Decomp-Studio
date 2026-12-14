/* The audio processor (MCPX APU), from the game's side: its registers at 0xFE800000, the voice
 * processor's command window at 0xFE820000 and its two DSPs' command mailboxes. Written from scratch
 * from how the games' DirectSound drivers use the hardware. */
#define _GNU_SOURCE
#include "xbox.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

volatile u32 *apu;              /* our untrapped view of the registers */
#define AREG(o) apu[(o) / 4]
static inline volatile u32 *ram(u32 phys) { return (volatile u32 *)(uintptr_t)(0x80000000u + (phys & 0x03FFFFFFu)); }

static int trace = -1;
/* the front end's trap queue: "voice went idle" messages (method 0x8000, parameter = voice handle)
 * the driver asked to see (FETFORCE1 bit 15) */
static u16 idle_q[256];
static volatile u32 idle_head, idle_tail;
static u32 idle_sent;
static void voice_idle(u32 handle) {
    if (!(AREG(0x1504) & 0x8000)) return;
    if (idle_tail - idle_head < 256) idle_q[idle_tail++ & 255] = (u16)handle;
}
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
        n[14] = 0;
        n[15] = 1;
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
    case 0x124:                                     /* VOICE_ON: active (state bit 21) */
        vc = &voices[v & 0xFF];
        vc->on = 1; vc->paused = 0; vc->cur = 0; vc->seg = vc->pos = vc->list_pos = 0; vc->frac = 0;
        if ((r = voice_rec(v))) r[0x54 / 4] = (r[0x54 / 4] & ~0x00140000u) | 0x00200000u;
        break;
    case 0x128: case 0x12C:                         /* VOICE_OFF, VOICE_RELEASE */
        voices[v & 0xFF].on = 0;
        if ((r = voice_rec(v))) r[0x54 / 4] &= ~0x00340000u;
        voice_idle(v & 0xFFFF);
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

/* 2 to the power x, for pitches (no maths library needed) */
static double pow2(double x) {
    int i = (int)x;
    if (x < i) i--;
    double f = (x - i) * 0.6931471805599453, term = 1, sum = 1;
    for (int k = 1; k < 12; k++) { term *= f / k; sum += term; }
    while (i > 0) { sum *= 2; i--; }
    while (i < 0) { sum /= 2; i++; }
    return sum;
}

/* play every stream voice forward by dt seconds */
static void vp_run(double dt) {
    for (u32 h = 0; h < 256; h++) {
        Voice *vc = &voices[h];
        if (!vc->on || vc->paused || !vc->count[vc->cur] || !voice_is_stream(h)) continue;
        volatile u32 *r = voice_rec(h);
        int16_t pitch = (int16_t)(r[0x7C / 4] >> 16);
        double rate = 48000.0 * pow2(pitch / 4096.0);
        vc->frac += rate * dt;
        u32 n = (u32)vc->frac;
        vc->frac -= n;
        while (n && vc->count[vc->cur]) {
            Segment *s = &segs[(vc->first[vc->cur] + vc->seg) % (sizeof segs / sizeof segs[0])];
            u32 len = s->len ? s->len : 1, left = len - vc->pos < n ? len - vc->pos : n;
            vc->pos += left; vc->list_pos += left; n -= left;
            if (vc->pos < len) break;
            vc->pos = 0;
            if (++vc->seg < vc->count[vc->cur]) continue;
            /* the list has played: notify, and go on to the other one */
            list_done(h, vc->cur);
            vc->count[vc->cur] = 0;
            vc->seg = 0; vc->list_pos = 0;
            vc->cur ^= 1;
        }
        r[0x58 / 4] = (r[0x58 / 4] & 0xFF000000u) | (vc->list_pos & 0xFFFFFF);
    }
}

/* a register or method the game wrote (addr: offset in the APU window; old: the value before) */
void apu_write(u32 off, u32 old) {
    u32 v = AREG(off);
    if (trace < 0) trace = getenv("XR_TRACE_APU") ? atoi(getenv("XR_TRACE_APU")) : 0;
    if (off == 0x1000) { AREG(0x1000) = old & ~v; return; }          /* interrupt status: write 1 to clear */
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
    rt_log("apu: %u voice-idle traps delivered, %u waiting; %u stream lists played, %u notifiers written", idle_sent,
           idle_tail - idle_head, lists_done, notifies);
}

/* ---- the audio interrupt (IRQ 5): front-end traps (a voice went idle: bit 4) and notifiers (bit 6).
 * Bit 0 is the summary bit the handler checks first. */
static void raise_irq(KThreadInfo *t) {
    u8 old = *(u8 *)(t->kpcr + 0x24);
    *(u8 *)(t->kpcr + 0x24) = 0x1C - 5;
    cpu_take();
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
    (void)arg;
    KThreadInfo *t = calloc(1, sizeof *t);
    thread_setup_current(t, 0, 0);
    u64 last = mono_ns();
    u32 raised = 0;
    while (!quitting) {
        usleep(1000);
        u64 now = mono_ns();
        double dt = (now - last) / 1e9;
        last = now;
        if (dt > 0.05) dt = 0.05;                     /* after a stall, don't race to catch up */
        apu_tick();
        pthread_mutex_lock(&vp_lock);
        vp_run(dt);
        pthread_mutex_unlock(&vp_lock);
        u32 ien = AREG(0x1004);
        if (!(ien & 1)) continue;
        u32 bits = 0;
        /* a front-end trap waiting, and the front end free to take it */
        if (idle_head != idle_tail && !(AREG(0x1100) & 0xF00) && (ien & 0x10) && !(AREG(0x1000) & 0x10)) {
            u32 h = idle_q[idle_head++ & 255];
            AREG(0x1300) = 0x8000;
            AREG(0x1304) = h;
            AREG(0x1100) = (AREG(0x1100) & ~0xE0u) | 0xF00 | 0x80;   /* reason: requested; front end halted */
            bits |= 0x10;
            if (idle_sent++ < 4) rt_log("apu: voice %u is idle", h);
        }
        if (notify_pending && (ien & 0x40)) { notify_pending = 0; bits |= 0x40; }
        if (!bits) continue;
        AREG(0x1000) |= bits | 1;
        if (raised++ == 0) rt_log("apu: first audio interrupt (enabled %08X)", ien);
        raise_irq(t);
    }
    return NULL;
}

/* The audio processor (MCPX APU), from the game's side: its registers at 0xFE800000, the voice
 * processor's command window at 0xFE820000 and its two DSPs' command mailboxes. Written from scratch
 * from how the games' DirectSound drivers use the hardware. */
#define _GNU_SOURCE
#include "xbox.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
        if (m == 0x128 || m == 0x12C) voice_idle(v & 0xFFFF);        /* VOICE_OFF, VOICE_RELEASE */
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
    rt_log("apu: %u voice-idle traps delivered, %u waiting", idle_sent, idle_tail - idle_head);
}

/* ---- the audio interrupt (IRQ 5): raised for front-end traps (a voice went idle). A periodic one
 * with bits 3 and 6 can be tried with XR_APU_IRQ_US=<microseconds>; off by default, as no game here
 * needs it yet and it costs time (each one runs DirectSound's deferred routine). */
static void raise_irq(KThreadInfo *t) {
    u8 old = *(u8 *)(t->kpcr + 0x24);
    *(u8 *)(t->kpcr + 0x24) = 0x1C - 5;
    cpu_take();
    kernel_interrupt(0x35);
    cpu_give();
    *(u8 *)(t->kpcr + 0x24) = old;
}

void apu_interrupts(KThreadInfo *t, u64 ns) {
    static long period = -1;
    static u64 next;
    static u32 raised;
    if (!apu) return;
    u32 ien = AREG(0x1004);
    /* a front-end trap waiting, and the front end free to take it */
    if (idle_head != idle_tail && !(AREG(0x1100) & 0xF00) && (ien & 0x11) == 0x11 && !(AREG(0x1000) & 0x10)) {
        u32 h = idle_q[idle_head++ & 255];
        AREG(0x1300) = 0x8000;
        AREG(0x1304) = h;
        AREG(0x1100) = (AREG(0x1100) & ~0xE0u) | 0xF00 | 0x80;   /* reason: requested; front end halted */
        AREG(0x1000) |= 0x11;
        if (idle_sent++ < 4) rt_log("apu: voice %u is idle", h);
        raise_irq(t);
    }
    if (period < 0) period = getenv("XR_APU_IRQ_US") ? atol(getenv("XR_APU_IRQ_US")) : 0;
    if (!period || ns < next) return;
    next = ns + (u64)period * 1000u;
    u32 bits = 0x48 & ien;
    if (!bits || !(ien & 1)) return;
    AREG(0x1000) |= bits | 1;
    if (raised++ == 0) rt_log("apu: first audio interrupt (enabled %08X)", ien);
    raise_irq(t);
}

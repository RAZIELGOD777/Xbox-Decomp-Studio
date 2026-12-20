/* The graphics chip (NV2A), as far as it goes so far: it reads the game's command stream (the push
 * buffer) and does what the game waits on: semaphore releases (fences in memory), the reference
 * counter, flips, the timer and the 60 Hz vertical blank interrupt. Drawing comes later; the method
 * counts in the log say what the game asks for. */
#define _GNU_SOURCE
#include "xbox.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <stdio.h>
#include <fcntl.h>
#include <sys/mman.h>

volatile u32 gpu_bytes;
static volatile u32 flips, semas, vblanks, words, odd_cmds, overlay_frames;
static u32 counts[8][2048];
static u32 subch_obj[8];
static u32 sema_off, ch_sema_off, ch_sema_ctx;
static u32 sema_seen[6];
static int nsema_seen;

#define REG(o) gpu[(o) / 4]
static inline volatile u32 *ram(u32 phys) { return hw_ram(phys); }
void patches_vblank(void);

/* NV_PMC_INTR_0: which units have an interrupt waiting (and enabled) */
void gpu_update_pmc(void) {
    if (!gpu) return;
    u32 v = 0;
    if (REG(0x2100) & REG(0x2140)) v |= 0x00000100;     /* PFIFO */
    if (REG(0x400100) & REG(0x400140)) v |= 0x00001000; /* PGRAPH */
    if (REG(0x600100) & REG(0x600140)) v |= 0x01000000; /* PCRTC: vertical blank */
    REG(0x100) = v;
}

/* objects: a handle is found in the hash table (RAMHT) in instance memory (PRAMIN, the GPU's
 * window at +0x700000); its entry gives the object's place in PRAMIN. A DMA object's words:
 * [0] class and the low 12 bits of the base (bits 20-31), [1] limit, [2] the base's page. */
static u32 ctx_dma[16];   /* kelvin SET_CONTEXT_DMA_* (0x180 + 4n): handles */
static u32 object_inst(u32 handle) {
    u32 ht = ((REG(0x2210) >> 4) & 0x1F) << 12;          /* NV_PFIFO_RAMHT base */
    u32 bits = ((REG(0x2210) >> 16) & 3) + 12;           /* size: 4K << n bytes */
    u32 size = 1u << bits;
    if (!ht && !size) return 0;
    volatile u32 *pr = gpu + 0x700000 / 4;
    /* a straight scan of the table: small, and no hash to get wrong */
    for (u32 o = ht; o < ht + size && o < 0x100000; o += 8)
        if (pr[o / 4] == handle && (pr[o / 4 + 1] & 0x80000000u)) return (pr[o / 4 + 1] & 0xFFFF) << 4;
    for (u32 o = 0; o < 0x100000; o += 8)                 /* not where RAMHT says: look everywhere */
        if (pr[o / 4] == handle && (pr[o / 4 + 1] & 0x80000000u)) return (pr[o / 4 + 1] & 0xFFFF) << 4;
    return 0xFFFFFFFFu;
}
static u32 dma_base(u32 handle) {
    static u32 last_h = 0xFFFFFFFFu, last_b;
    if (handle == last_h) return last_b;
    u32 inst = object_inst(handle);
    u32 b = 0;
    if (inst != 0xFFFFFFFFu) {
        volatile u32 *o = gpu + (0x700000 + inst) / 4;
        b = (o[2] & 0xFFFFF000u) | (o[0] >> 20);
        static unsigned logged;
        if (logged++ < 32 || getenv("XR_TRACE_DMA"))
            rt_log("gpu: DMA object %08X at PRAMIN+%05X: class %03X, base %08X, limit %08X", handle, inst, o[0] & 0xFFF, b, o[1]);
    } else {
        static unsigned missing;
        if (missing++ < 16 || getenv("XR_TRACE_DMA")) rt_log("gpu: DMA object %08X not found", handle);
    }
    last_h = handle;
    last_b = b;
    return b;
}

/* ---- render target and clears (kelvin) */
static u32 surf_clip_h, surf_clip_v, surf_format, surf_pitch, surf_color_off, surf_zeta_off, clear_color, clear_h, clear_v, clear_z;
static volatile u32 clears;
static u32 done_fb, done_pitch, done_bpp, done_w, done_h, done_ax = 1, done_ay = 1, done_555;   /* the last finished frame */
static int surf_555(void) { u32 f = surf_format & 0xF; return f == 1 || f == 2; }
static int surf_bpp(void) { u32 f = surf_format & 0xF; return (f >= 1 && f <= 3) ? 2 : (f == 9 ? 1 : (f == 0xA ? 2 : 4)); }
static void clear_surface(u32 flags) {
    nv2a_flush();                                      /* triangles queued before it are drawn first */
    if (flags & 3) {                                   /* depth (bit 0) and stencil (bit 1) */
        Target t;
        gpu_target(&t);
        u32 aa = (surf_format >> 12) & 0xF, ax = aa ? 2 : 1, ay = aa == 2 ? 2 : 1;
        u32 x1 = (clear_h & 0xFFFF) * ax, x2 = ((clear_h >> 16) + 1) * ax - 1, y1 = (clear_v & 0xFFFF) * ay, y2 = ((clear_v >> 16) + 1) * ay - 1;
        if (t.zbase && x2 >= x1 && y2 >= y1 && x2 < 4096 && y2 < 4096) {
            u32 mask = t.zfmt == 2 ? ((flags & 1 ? 0xFFFFFF00u : 0) | (flags & 2 ? 0xFFu : 0)) : 0xFFFF;
            for (u32 y = y1; y <= y2; y++) {
                u8 *row = (u8 *)ram(t.zbase + y * t.zpitch);
                if (t.zfmt == 2) for (u32 x = x1; x <= x2; x++) ((u32 *)row)[x] = (((u32 *)row)[x] & ~mask) | (clear_z & mask);
                else if (flags & 1) for (u32 x = x1; x <= x2; x++) ((u16 *)row)[x] = (u16)clear_z;
            }
        }
    }
    if (!(flags & 0xF0)) return;                       /* depth/stencil only */
    { static u32 seen[8]; static int ns; int k; for (k = 0; k < ns && seen[k] != clear_color; k++) ;
      if (k == ns && ns < 8) { seen[ns++] = clear_color; rt_log("gpu: clear to colour %08X (flags %02X, %ux%u, format %X)", clear_color, flags, (clear_h >> 16) + 1, (clear_v >> 16) + 1, surf_format); } }
    if (((surf_format >> 8) & 0xF) == 2) return;      /* swizzled targets: not yet */
    u32 pitch = surf_pitch & 0xFFFF;
    if (!pitch) return;
    u32 base = dma_base(ctx_dma[(0x194 - 0x180) / 4]) + surf_color_off;
    u32 aa = (surf_format >> 12) & 0xF, ax = aa ? 2 : 1, ay = aa == 2 ? 2 : 1;
    u32 x1 = (clear_h & 0xFFFF) * ax, x2 = ((clear_h >> 16) + 1) * ax - 1, y1 = (clear_v & 0xFFFF) * ay, y2 = ((clear_v >> 16) + 1) * ay - 1;
    if (x2 < x1 || y2 < y1 || x2 > 4096 || y2 > 4096) return;
    int bpp = surf_bpp();
    u32 mask = (flags & 0x10 ? 0x00FF0000u : 0) | (flags & 0x20 ? 0x0000FF00u : 0) | (flags & 0x40 ? 0x000000FFu : 0) | (flags & 0x80 ? 0xFF000000u : 0);
    for (u32 y = y1; y <= y2; y++) {
        u8 *row = (u8 *)ram(base + y * pitch);
        if (bpp == 4) {
            u32 *px = (u32 *)row;
            for (u32 x = x1; x <= x2; x++) px[x] = (px[x] & ~mask) | (clear_color & mask);
        } else if (bpp == 2) {
            /* 16-bit surfaces: the clear value is already a pixel of the surface's format */
            u16 c = (u16)clear_color, m16 = surf_555()
                ? (u16)((flags & 0x10 ? 0x7C00 : 0) | (flags & 0x20 ? 0x03E0 : 0) | (flags & 0x40 ? 0x001F : 0) | (flags & 0x80 ? 0x8000 : 0))
                : (u16)((flags & 0x10 ? 0xF800 : 0) | (flags & 0x20 ? 0x07E0 : 0) | (flags & 0x40 ? 0x001F : 0));
            u16 *px = (u16 *)row;
            for (u32 x = x1; x <= x2; x++) px[x] = (u16)((px[x] & ~m16) | (c & m16));
        }
    }
    clears++;
}

/* NO_OPERATION with a parameter is a "software method": PGRAPH stops, latches the method and its
 * data in the TRAPPED registers and raises its error/notify interrupt; the driver's interrupt
 * handler acts on it and clears the interrupt, and only then does the command stream go on. */
static volatile int nop_wait;
static u32 reports, callbacks;
static u64 now_ns(void);
static void software_method(int sc, u32 m, u32 v) {
    REG(0x400704) = (m & 0x1FFC) | ((u32)sc << 16);   /* NV_PGRAPH_TRAPPED_ADDR (channel 0) */
    REG(0x400708) = v;                                  /* NV_PGRAPH_TRAPPED_DATA_LOW */
    REG(0x400108) |= 1;                                 /* NV_PGRAPH_NSOURCE: notification */
    REG(0x400100) |= 0x00100000;                        /* NV_PGRAPH_INTR: error */
    REG(0x400720) |= 1;                                 /* PGRAPH takes methods until the driver says not */
    gpu_update_pmc();
    nop_wait = 1;
}

/* Software methods are on for Direct3D builds before 4627 (Halo's 3925 needs them). Later builds go on
 * to use the NV2A's flip counters once they run, and those are not modelled yet, so for them the
 * methods are skipped for now. XR_SWMETHOD=1/0 overrides. */
static int swmethods(void) {
    static int on = -1;
    if (on < 0) on = getenv("XR_SWMETHOD") ? atoi(getenv("XR_SWMETHOD")) : (xbe.d3d_build && xbe.d3d_build < 4627);
    return on;
}

u32 gpu_dma_base(u32 method) { return dma_base(ctx_dma[((method - 0x180) / 4) & 15]); }
void gpu_target(Target *t) {
    t->base = (surf_pitch & 0xFFFF) ? dma_base(ctx_dma[(0x194 - 0x180) / 4]) + surf_color_off : 0;
    t->pitch = surf_pitch & 0xFFFF;
    t->bpp = (u32)surf_bpp();
    t->r555 = (u32)surf_555();
    /* anti-aliased surfaces are bigger than the clip says: 2 samples across, or 2 × 2 */
    u32 aa = (surf_format >> 12) & 0xF, ax = aa ? 2 : 1, ay = aa == 2 ? 2 : 1;
    t->ax = ax; t->ay = ay;
    t->x0 = (surf_clip_h & 0xFFFF) * ax; t->w = (surf_clip_h >> 16) * ax;
    t->y0 = (surf_clip_v & 0xFFFF) * ay; t->h = (surf_clip_v >> 16) * ay;
    t->swizzled = ((surf_format >> 8) & 0xF) == 2;
    t->sw = 1u << ((surf_format >> 16) & 0xFF & 15);
    t->sh = 1u << ((surf_format >> 24) & 15);
    t->zfmt = (surf_format >> 4) & 0xF;
    t->zpitch = surf_pitch >> 16;
    t->zbase = (t->zfmt && t->zpitch && !t->swizzled) ? dma_base(ctx_dma[(0x198 - 0x180) / 4]) + surf_zeta_off : 0;
    if (t->zfmt > 2) t->zbase = 0;
}
static u32 subch_class[8];
/* ---- 2D: class 0x62 (two surfaces: where a blit reads and writes) and class 0x9F (image blit: a
 * rectangle copied from the source surface to the destination), class 0x39 (memory to memory copy) */
static u32 s2d_dma_src, s2d_dma_dst, s2d_format, s2d_pitch, s2d_off_src, s2d_off_dst;
static u32 blit_in, blit_out;
static u32 m2m_dma_in, m2m_dma_out, m2m_off_in, m2m_off_out, m2m_pitch_in, m2m_pitch_out, m2m_len, m2m_lines;
static u32 blits;
static void twod_method(u32 cls, u32 m, u32 v) {
    if (cls == 0x62) {
        switch (m) {
        case 0x0184: s2d_dma_src = v; break;
        case 0x0188: s2d_dma_dst = v; break;
        case 0x0300: s2d_format = v; break;
        case 0x0304: s2d_pitch = v; break;
        case 0x0308: s2d_off_src = v; break;
        case 0x030C: s2d_off_dst = v; break;
        }
    } else if (cls == 0x9F) {
        switch (m) {
        case 0x0300: blit_in = v; break;
        case 0x0304: blit_out = v; break;
        case 0x0308: {
            nv2a_flush();                              /* triangles drawn before are copied */
            u32 w = v & 0xFFFF, h = v >> 16;
            u32 f = s2d_format & 0xFF;                 /* 1 Y8, 4/5 R5G6B5…, 0xA/0xB 32-bit */
            u32 bpp = f == 1 ? 1 : (f >= 2 && f <= 5) ? 2 : 4;
            u32 sp = s2d_pitch & 0xFFFF, dp = s2d_pitch >> 16;
            u32 src = dma_base(s2d_dma_src) + s2d_off_src, dst = dma_base(s2d_dma_dst) + s2d_off_dst;
            u32 sx = blit_in & 0xFFFF, sy = blit_in >> 16, dx = blit_out & 0xFFFF, dy = blit_out >> 16;
            if (!w || !h || w > 4096 || h > 4096 || !sp || !dp) break;
            for (u32 y = 0; y < h; y++)
                memmove((u8 *)ram(dst + (dy + y) * dp + dx * bpp), (const u8 *)ram(src + (sy + y) * sp + sx * bpp), (size_t)w * bpp);
            if (blits++ < 4) rt_log("gpu: blit %ux%u (%u bytes a pixel) from %08X (%u,%u) to %08X (%u,%u)", w, h, bpp, src, sx, sy, dst, dx, dy);
            break;
        }
        }
    } else if (cls == 0x39) {
        switch (m) {
        case 0x0184: m2m_dma_in = v; break;
        case 0x0188: m2m_dma_out = v; break;
        case 0x030C: m2m_off_in = v; break;
        case 0x0310: m2m_off_out = v; break;
        case 0x0314: m2m_pitch_in = v; break;
        case 0x0318: m2m_pitch_out = v; break;
        case 0x031C: m2m_len = v; break;
        case 0x0320: m2m_lines = v; break;
        case 0x0328: {                                  /* BUFFER_NOTIFY: the copy starts */
            nv2a_flush();
            u32 in = dma_base(m2m_dma_in) + m2m_off_in, out = dma_base(m2m_dma_out) + m2m_off_out;
            if (m2m_len && m2m_len <= 0x400000 && m2m_lines <= 4096)
                for (u32 y = 0; y < m2m_lines; y++) memmove((u8 *)ram(out + y * m2m_pitch_out), (const u8 *)ram(in + y * m2m_pitch_in), m2m_len);
            break;
        }
        }
    }
}
static void method(int sc, u32 m, u32 v) {
    { static int k = -1; if (k < 0) k = getenv("XR_TRACE_METHODS") ? 60 : 0;
      if (k > 0) { k--; rt_log("gpu: method %04X = %08X", m, v); } }
    u32 cls = subch_class[sc];
    if (cls && cls != 0x97 && m >= 0x180) {            /* the 2D objects: their own state */
        counts[sc][(m >> 2) & 2047]++;
        twod_method(cls, m, v);
        return;
    }
    if (m >= 0x180 && m < 0x1C0) ctx_dma[(m - 0x180) / 4] = v;
    if (m == 0) {                                   /* which class the object is: the 3D engine (0x97)? */
        u32 inst = object_inst(v);
        subch_class[sc] = inst != 0xFFFFFFFFu ? gpu[(0x700000 + inst) / 4] & 0xFF : 0;
        { static u32 seen[16]; static int ns; int k;
          for (k = 0; k < ns && seen[k] != (subch_class[sc] | (u32)sc << 8); k++) ;
          if (k == ns && ns < 16) { seen[ns++] = subch_class[sc] | (u32)sc << 8; rt_log("gpu: subchannel %d: class %02X (object %08X)", sc, subch_class[sc], v); } }
    }
    { static int k = -1; if (k < 0) k = getenv("XR_TRACE_2D") ? atoi(getenv("XR_TRACE_2D")) : 0;
      if (k > 0 && subch_class[sc] != 0x97 && m) { k--; rt_log("gpu: class %02X method %04X = %08X", subch_class[sc], m, v); } }
    static int draw = -1;
    if (draw < 0) draw = !getenv("XR_NO_DRAW");
    if (draw && subch_class[sc] == 0x97 && m >= 0x100) nv2a_method(m, v);
    counts[sc][(m >> 2) & 2047]++;
    switch (m) {
    case 0x0000: subch_obj[sc] = v; break;                          /* bind an object to the subchannel */
    case 0x0050: REG(0x800048) = v; break;                          /* SET_REFERENCE: the channel's REF */
    case 0x0064: ch_sema_off = v; break;                            /* channel semaphore offset */
    case 0x0060: ch_sema_ctx = v; break;                            /* channel semaphore DMA object */
    case 0x006C: nv2a_flush(); *ram(dma_base(ch_sema_ctx) + ch_sema_off) = v; semas++; break;   /* … release */
    case 0x1D6C:                                                    /* kelvin: SET_SEMAPHORE_OFFSET */
        sema_off = v;
        if (nsema_seen < 6) {
            int dup = 0;
            for (int i = 0; i < nsema_seen; i++) if (sema_seen[i] == v) dup = 1;
            if (!dup) sema_seen[nsema_seen++] = v;
        }
        break;
    case 0x1D70: nv2a_flush(); *ram(dma_base(ctx_dma[(0x1A4 - 0x180) / 4]) + sema_off) = v; semas++; break;   /* BACK_END_WRITE_SEMAPHORE_RELEASE */
    case 0x0100:   /* NO_OPERATION */
        if (v && swmethods()) { nv2a_flush(); software_method(sc, m, v); }
        /* without software methods: Direct3D's push-buffer callback (InsertCallback) still has to run.
         * It is a NOP with 6 (read) or 7 (write) after the routine in 0x1D8C and its argument in 0x1D90;
         * the commands before it are done, so the routine runs now (as the driver's DPC would) */
        else if ((v == 6 || v == 7) && clear_z >= xbe.base && clear_z < xbe.base + xbe.image_size) { nv2a_flush(); kernel_call_soon(clear_z, clear_color); callbacks++; }
        break;
    case 0x17D0: {                                                  /* GET_REPORT: type << 24 | offset */
        nv2a_flush();
        /* a report: 64-bit timestamp, the value (pixels that passed the depth test: none, since
         * nothing is drawn yet), and a status word that is 0 once written */
        u32 at = dma_base(ctx_dma[(0x1A8 - 0x180) / 4]) + (v & 0xFFFFFF);
        u64 ts = now_ns();
        *ram(at) = (u32)ts;
        *ram(at + 4) = (u32)(ts >> 32);
        *ram(at + 8) = 0;
        *ram(at + 12) = 0;
        if (reports++ < 4) rt_log("gpu: report %08X written at %08X (report DMA %08X)", v, at, ctx_dma[(0x1A8 - 0x180) / 4]);
        break;
    }
    case 0x0130:                                                    /* FLIP_STALL: a frame is done */
        flips++;
        nv2a_frame();
        if (getenv("XR_TRACE_FLIPS") && flips % 25 == 0) rt_log("gpu: flip %u", flips);
        if ((surf_pitch & 0xFFFF) && ((surf_format >> 8) & 0xF) != 2) {
            done_fb = dma_base(ctx_dma[(0x194 - 0x180) / 4]) + surf_color_off;
            done_pitch = surf_pitch & 0xFFFF;
            done_bpp = surf_bpp();
            done_555 = (u32)surf_555();
            u32 aa = (surf_format >> 12) & 0xF;
            done_ax = aa ? 2 : 1;
            done_ay = aa == 2 ? 2 : 1;
            done_w = surf_clip_h >> 16;
            done_h = surf_clip_v >> 16;
        }
        break;
    case 0x0200: surf_clip_h = v; break;
    case 0x0204: surf_clip_v = v; break;
    case 0x0208: surf_format = v; break;
    case 0x020C: surf_pitch = v; break;
    case 0x0210: surf_color_off = v; break;
    case 0x0214: surf_zeta_off = v; break;
    case 0x1D8C: clear_z = v; break;
    case 0x1D90: clear_color = v; break;
    case 0x1D98: clear_h = v; break;
    case 0x1D9C: clear_v = v; break;
    case 0x1D94: clear_surface(v); break;
    }
}

/* the push buffer between GET and PUT, in physical memory */
static int trace = -1;
static void run_fifo(void) {
    if (trace < 0) trace = getenv("XR_FIFO_TRACE") ? atoi(getenv("XR_FIFO_TRACE")) : 0;
    /* PUT and GET are in two places: NV_USER (channel 0, +0x40/+0x44) and PFIFO's CACHE1 DMA_PUT/GET
     * (0x3240/0x3244). The game may set either: a register that changed since we last looked wins.
     * The channel's PUT is only read here: writing it back could lose a PUT the game writes meanwhile. */
    static u32 my_put, my_get, seen_uput, seen_rput, seen_uget, seen_rget;
    volatile u32 *user = gpu + 0x800000 / 4;
    u32 v;
    if ((v = user[0x40 / 4]) != seen_uput) { seen_uput = v; my_put = v; }
    if ((v = REG(0x3240)) != seen_rput) { seen_rput = v; my_put = v; }
    if ((v = user[0x44 / 4]) != seen_uget) { seen_uget = v; my_get = v; }
    if ((v = REG(0x3244)) != seen_rget) { seen_rget = v; my_get = v; }
    REG(0x3240) = seen_rput = my_put;            /* PFIFO's copy follows the channel's PUT */
    if (nop_wait) {                              /* a software method is still being handled: until the */
        if (REG(0x400100) & 0x00100000) return;  /* interrupt is cleared and the driver lets PGRAPH take */
        if (!(REG(0x400720) & 1)) return;        /* methods again (NV_PGRAPH_FIFO access) */
        nop_wait = 0;
    }
    u32 put = my_put, get = my_get, ret = 0;
    if (put == get) return;
    u32 n0 = words;
    for (int budget = 1 << 22; get != put && budget > 0; budget--) {
        u32 cmd = *ram(get);
        get += 4;
        if (trace > 0 && (((cmd & 0xE0000003u) == 0x20000000u) || (cmd & 3))) { trace--; rt_log("fifo: at %08X cmd %08X (put %08X)", get - 4, cmd, put); }
        if ((cmd & 0xE0000003u) == 0x20000000u) { get = cmd & 0x1FFFFFFCu; continue; }  /* old jump */
        if ((cmd & 3) == 1) { get = cmd & ~3u; continue; }                                /* jump */
        if ((cmd & 3) == 2) { ret = get; get = cmd & ~3u; continue; }                     /* call */
        if (cmd == 0x00020000u) { get = ret; continue; }                                  /* return */
        u32 kind = cmd & 0xE0030003u;
        if (kind == 0 || kind == 0x40000000u) {                    /* methods: increasing / same one */
            u32 m = cmd & 0x1FFC, sc = (cmd >> 13) & 7, n = (cmd >> 18) & 0x7FF;
            for (u32 i = 0; i < n; i++) {
                u32 v = *ram(get);
                get += 4;
                method((int)sc, kind ? m : m + i * 4, v);
            }
            words += n + 1;
            if (nop_wait) break;
            continue;
        }
        odd_cmds++;
    }
    gpu_bytes += (words - n0) * 4;
    my_get = get;
    user[0x44 / 4] = REG(0x3244) = seen_uget = seen_rget = get;
}

static u64 now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (u64)t.tv_sec * 1000000000ull + (u64)t.tv_nsec;
}

/* the game's GPU interrupt handler, at device IRQL, holding the CPU */
static u32 isr_calls, wbc_flushes;
static u64 t_fifo, t_isr;          /* time the GPU thread spent on commands, in the interrupt handler */
static u32 ov_taken, ov_buf, ov_vblank;   /* the overlay: a buffer was shown, which, when */
static void live_frame(void);
/* the GPU's work between interrupts: take commands; a write-back flush the game asked for is done
 * once the commands before it are (NV_PFB_WBC bit 16: games wait for it to clear) */
static void gpu_work(void) {
    u64 t0 = now_ns();
    int flush = (REG(0x100410) & 0x10000) != 0;      /* asked before these commands were taken */
    run_fifo();
    nv2a_flush();                                    /* what the commands drew is in memory now */
    t_fifo += now_ns() - t0;
    if (flush && !nop_wait) { REG(0x100410) &= ~0x10000u; wbc_flushes++; }
}
static void gpu_isr(KThreadInfo *t) {
    isr_calls++;
    u8 old = *(u8 *)(t->kpcr + 0x24);
    *(u8 *)(t->kpcr + 0x24) = 0x1B;
    cpu_take_working(gpu_work);        /* the game may be waiting for the GPU meanwhile */
    kernel_interrupt(0x33);            /* the GPU is IRQ 3 */
    cpu_give();
    *(u8 *)(t->kpcr + 0x24) = old;
}

void *gpu_thread(void *arg) {
    (void)arg;
    /* the interrupt handler runs here: it needs a processor block like any Xbox thread */
    KThreadInfo *t = calloc(1, sizeof *t);
    thread_setup_current(t, 0, 0);
    u64 start = now_ns(), next_vb = start + 16666667ull, last_isr = 0;
    u32 line = 0;
    while (!quitting) {
        /* idle: write-back flush done, FIFO cache empty, run-out empty, pusher not busy, graphics idle */
        REG(0x3214) |= 0x10;
        REG(0x2400) |= 0x10;
        REG(0x3220) &= ~0x10u;
        REG(0x400700) = 0;
        gpu_work();
        u64 now = now_ns(), ns = now - start;
        {   /* APU: the 48 kHz sample counter (XR_APU_DELAY_MS to start it late, for testing) */
            static long delay = -1;
            if (delay < 0) delay = getenv("XR_APU_DELAY_MS") ? atol(getenv("XR_APU_DELAY_MS")) : 0;
            u64 d = (u64)delay * 1000000ull;
            if (apu) apu[0x20010 / 4] = ns > d ? (u32)((ns - d) * 48 / 1000000) : 0;
        }
        if (ac97) *(volatile u32 *)(ac97 + 0x130) |= 0x100;   /* AC97 global status: primary codec ready */

        REG(0x9400) = (u32)(ns << 5);           /* NV_PTIMER_TIME_0/1 */
        REG(0x9410) = (u32)(ns >> 27);
        line = (line + 7) % 525;
        REG(0x600808) = line;                   /* NV_PCRTC_RASTER: the beam moves */
        if (now >= next_vb) {
            next_vb += 16666667ull;
            if (now > next_vb + 100000000ull) next_vb = now + 16666667ull;
            vblanks++;
            if (vblanks % 60 == 0) gpu_save_frame();   /* once a second: the latest picture */
            if (vblanks % 2 == 0) live_frame();        /* 30 times a second for the studio */
            patches_vblank();                          /* per-game patches (patches.c) */
            REG(0x600100) |= 1;
            /* the video overlay (movies) takes its queued buffers at vertical blank: NV_PVIDEO_BUFFER
             * clears and NV_PVIDEO_INTR says which were taken */
            if (REG(0x8700)) { ov_taken = 1; ov_buf = (REG(0x8700) & 1) ? 0 : 1; ov_vblank = vblanks; overlay_frames++; REG(0x8100) |= (REG(0x8700) & 1) | ((REG(0x8700) & 0x10) ? 0x10 : 0); REG(0x8700) = 0; }
            gpu_update_pmc();
            if (REG(0x100) & 0x01000000) { u64 t0 = now_ns(); gpu_isr(t); t_isr += now_ns() - t0; last_isr = now; }
        }
        /* other pending GPU interrupts (software methods, …): the handler runs again every ms until cleared */
        if (REG(0x100) && (REG(0x140) & 1) && (nop_wait || now - last_isr > 1000000ull)) { u64 t0 = now_ns(); gpu_isr(t); t_isr += now_ns() - t0; last_isr = now; }
        usleep(100);
    }
    return NULL;
}

/* ---- the picture on the TV: the frame buffer the display reads (PCRTC_START, or the one the game
 * gave AvSetDisplayMode), saved as a PPM image */
static u32 disp_fb, disp_pitch, disp_format;
void gpu_display_mode(u32 fb, u32 pitch, u32 format) { disp_fb = fb; disp_pitch = pitch; disp_format = format; }
const char *frame_path, *live_path;
static u32 frames_saved;
static u8 pic[1920 * 1080 * 3];

/* the video overlay's latest buffer (YUY2 or UYVY), scaled into its output rectangle */
static void overlay(u32 w, u32 h) {
    u32 b = ov_buf, base = REG(0x8900 + 4 * b), off = REG(0x8920 + 4 * b), in = REG(0x8928 + 4 * b);
    u32 fmt = REG(0x8958 + 4 * b), out = REG(0x8948 + 4 * b), osz = REG(0x8950 + 4 * b);
    u32 iw = in & 0xFFFF, ih = in >> 16, pitch = fmt & 0x1FFF, ox = out & 0xFFFF, oy = out >> 16, ow = osz & 0xFFFF, oh = osz >> 16;
    int yuy2 = (fmt >> 16) & 1;
    if (!iw || !ih || !ow || !oh || !pitch) return;
    u32 src = (base + off) & 0x03FFFFFFu;
    for (u32 y = 0; y < oh && oy + y < h; y++) {
        u32 ra = (src + (y * ih / oh) * pitch) & 0x03FFFFFFu;
        if (ra + iw * 2 > 0x04000000u) break;           /* rows past the end of memory */
        const u8 *row = (const u8 *)ram(ra);
        u8 *o = pic + ((oy + y) * w + ox) * 3;
        for (u32 x = 0; x < ow && ox + x < w; x++, o += 3) {
            u32 sx = x * iw / ow;
            const u8 *q = row + (sx & ~1u) * 2;
            int Y = yuy2 ? q[(sx & 1) * 2] : q[1 + (sx & 1) * 2], U = (yuy2 ? q[1] : q[0]) - 128, V = (yuy2 ? q[3] : q[2]) - 128;
            int c = (Y - 16) * 298;
            int r = (c + 409 * V + 128) >> 8, g = (c - 100 * U - 208 * V + 128) >> 8, bl = (c + 516 * U + 128) >> 8;
            o[0] = r < 0 ? 0 : r > 255 ? 255 : r; o[1] = g < 0 ? 0 : g > 255 ? 255 : g; o[2] = bl < 0 ? 0 : bl > 255 ? 255 : bl;
        }
    }
}

/* the picture as the TV shows it, into pic: the last finished frame (or the display's frame buffer),
 * with a movie playing on the overlay over it */
static int picture(u32 *pw, u32 *ph) {
    u32 start, pitch, w, h;
    int bpp;
    u32 ax = 1, ay = 1;
    int is555 = 0;
    if (done_fb && done_w && done_h && done_w <= 1920 && done_h <= 1080) {
        start = done_fb; pitch = done_pitch; bpp = (int)done_bpp; w = done_w; h = done_h; ax = done_ax; ay = done_ay; is555 = (int)done_555;
        /* the clip at the flip may be a smaller pass's (Corvette flips with 320x240 set): the buffer is as
         * wide as its pitch */
        if (ax == 1 && ay == 1 && bpp && pitch >= w * (u32)bpp * 2) {
            u32 fw = pitch / (u32)bpp;
            if (fw == 640 || fw == 720 || fw == 1280 || fw == 1920) { w = fw; h = fw == 1920 ? 1080 : fw == 1280 ? 720 : 480; }
        }
    } else {
        start = REG(0x600800) ? REG(0x600800) : disp_fb;
        pitch = disp_pitch ? disp_pitch : 640 * 4;
        if (!start) return 0;
        w = pitch >= 1920 * 4 ? 1920 : pitch >= 1280 * 4 ? 1280 : pitch >= 720 * 4 ? 720 : pitch >= 640 * 4 ? 640 : pitch >= 1280 * 2 ? 1280 : pitch / 2;
        bpp = pitch / w >= 4 ? 4 : 2;
        h = w == 1920 ? 1080 : w == 1280 ? 720 : 480;
    }
    if ((ax > 1 || ay > 1) && bpp == 4) {               /* anti-aliased: the samples of each pixel averaged */
        for (u32 y = 0; y < h; y++)
            for (u32 x = 0; x < w; x++) {
                u32 acc[3] = {0, 0, 0};
                for (u32 j = 0; j < ay; j++) {
                    const u8 *p = (const u8 *)ram(start + (y * ay + j) * pitch) + x * ax * 4;
                    for (u32 i = 0; i < ax; i++) { acc[0] += p[i * 4 + 2]; acc[1] += p[i * 4 + 1]; acc[2] += p[i * 4]; }
                }
                for (int k = 0; k < 3; k++) pic[(y * w + x) * 3 + k] = (u8)(acc[k] / (ax * ay));
            }
        if (ov_taken && vblanks - ov_vblank < 15) overlay(w, h);
        *pw = w; *ph = h;
        return 1;
    }
    for (u32 y = 0; y < h; y++) {
        const u8 *row = (const u8 *)ram(start + y * pitch);
        u8 *line = pic + y * w * 3;
        for (u32 x = 0; x < w; x++) {
            if (bpp == 4) { line[x * 3] = row[x * 4 + 2]; line[x * 3 + 1] = row[x * 4 + 1]; line[x * 3 + 2] = row[x * 4]; }
            else {
                u16 c = ((const u16 *)row)[x];
                if (is555) { line[x * 3] = (u8)(((c >> 10) & 31) << 3); line[x * 3 + 1] = (u8)(((c >> 5) & 31) << 3); line[x * 3 + 2] = (u8)((c & 31) << 3); }
                else { line[x * 3] = (u8)((c >> 11) << 3); line[x * 3 + 1] = (u8)(((c >> 5) & 63) << 2); line[x * 3 + 2] = (u8)((c & 31) << 3); }
            }
        }
    }
    if (ov_taken && vblanks - ov_vblank < 15) overlay(w, h);    /* a movie is playing */
    *pw = w; *ph = h;
    return 1;
}

void gpu_save_frame(void) {
    u32 w, h;
    if (!frame_path || !picture(&w, &h)) return;
    char tmp[600];
    snprintf(tmp, sizeof tmp, "%s.tmp", frame_path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return;
    fprintf(f, "P6\n%u %u\n255\n", w, h);
    fwrite(pic, 3, w * h, f);
    fclose(f);
    rename(tmp, frame_path);
    frames_saved++;
    {   /* XR_SNAP_EVERY=seconds: also keep a copy every so often (<frame>.<second>.ppm), to see progress */
        static int every = -1;
        if (every < 0) every = getenv("XR_SNAP_EVERY") ? atoi(getenv("XR_SNAP_EVERY")) : 0;
        if (every > 0 && frames_saved % every == 0) {
            char keep[640];
            snprintf(keep, sizeof keep, "%s.%03u.ppm", frame_path, frames_saved);
            FILE *k = fopen(keep, "wb");
            if (k) { fprintf(k, "P6\n%u %u\n255\n", w, h); fwrite(pic, 3, w * h, k); fclose(k); }
        }
    }
}

/* --live file: the studio shows the game as it plays. 16 bytes "XRLV", sequence (odd while being
 * written), width, height; then the picture as RGB */
static void live_frame(void) {
    static u8 *map;
    static int failed;
    if (!live_path || failed) return;
    const u32 size = 16 + sizeof pic;
    if (!map) {
        int fd = open(live_path, O_RDWR | O_CREAT | O_TRUNC, 0644);
        if (fd < 0 || ftruncate(fd, size) < 0) { failed = 1; return; }
        map = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        close(fd);
        if (map == MAP_FAILED) { map = NULL; failed = 1; return; }
        memcpy(map, "XRLV", 4);
    }
    u32 w, h;
    volatile u32 *hd = (volatile u32 *)map;
    hd[1]++;                                    /* odd: being written */
    __sync_synchronize();
    if (picture(&w, &h)) { hd[2] = w; hd[3] = h; memcpy(map + 16, pic, w * h * 3); }
    __sync_synchronize();
    hd[1]++;
}

u32 gpu_stat(int which) { return which == 0 ? flips : which == 1 ? vblanks : clears; }

void gpu_summary(void) {
    if (getenv("XR_DUMP_RAW")) {                       /* addr:pitch:w:h:file — a buffer as 32-bit pixels */
        u32 ad, pi, w, h; char fn[256];
        if (sscanf(getenv("XR_DUMP_RAW"), "%x:%u:%u:%u:%255s", &ad, &pi, &w, &h, fn) == 5) {
            FILE *f = fopen(fn, "wb");
            if (f) { fprintf(f, "P6\n%u %u\n255\n", w, h);
                for (u32 y = 0; y < h; y++) for (u32 x = 0; x < w; x++) { const u8 *q = (const u8 *)ram(ad + y * pi + x * 4); fputc(q[2], f); fputc(q[1], f); fputc(q[0], f); }
                fclose(f); } }
    }
    gpu_save_frame();
    rt_log("gpu: commands GET %08X PUT %08X%s; PGRAPH interrupts %08X, PMC %08X, flush bit %u", REG(0x3244), REG(0x3240),
           nop_wait ? " (waiting on a software method)" : "", REG(0x400100), REG(0x100), (REG(0x100410) >> 16) & 1);
    nv2a_summary();
    rt_log("gpu: %u command words, %u semaphores, %u flips, %u vblanks, %u odd commands", words, semas, flips, vblanks, odd_cmds);
    rt_log("gpu: %u reports written, %u push-buffer callbacks, interrupt handler called %u times, %u overlay (movie) frames, %u write-back flushes; %.1f s on commands, %.1f s in the interrupt handler",
           reports, callbacks, isr_calls, overlay_frames, wbc_flushes, t_fifo / 1e9, t_isr / 1e9);
    rt_log("gpu: %u clears; display at %08X (format %u, pitch %u); last frame %08X %ux%u pitch %u", clears,
           REG(0x600800) ? REG(0x600800) : disp_fb, disp_format, disp_pitch, done_fb, done_w, done_h, done_pitch);
    if (nsema_seen) {
        char b[120]; int n = 0;
        for (int i = 0; i < nsema_seen; i++) n += snprintf(b + n, sizeof b - n, " %08X", sema_seen[i]);
        rt_log("gpu: semaphore offsets%s", b);
    }
    for (int k = 0; k < 16; k++) {
        int bs = -1, bm = 0;
        for (int s = 0; s < 8; s++)
            for (int m = 0; m < 2048; m++)
                if (counts[s][m] && (bs < 0 || counts[s][m] > counts[bs][bm])) { bs = s; bm = m; }
        if (bs < 0) break;
        rt_log("gpu: subchannel %d (object %08X) method 0x%04X × %u", bs, subch_obj[bs], bm * 4, counts[bs][bm]);
        counts[bs][bm] = 0;
    }
}

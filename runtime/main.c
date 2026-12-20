/* Xbox Studio native runtime: loader, threads, kernel call stubs, crash/hang diagnosis, report.
 *
 *   xbox-runtime --xbe default.xbe --game <folder|iso> [--seconds N] [--report out.json] [--saves dir]
 *
 * The XBE is mapped at its own addresses (from 0x10000; this program is linked at 0xC0000000 so the
 * game's whole range is free), every kernel import slot is pointed at a stub that calls our kernel
 * (kernel.c), each thread gets an Xbox processor block reached through fs, and the entry point is
 * called on a thread of its own. The report says how far the game got. */
#define _GNU_SOURCE
#include "xbox.h"
#include "kernel_table.h"
#include <asm/ldt.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/stat.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>
static int tsc_trap = -1;   /* RDTSC traps on game threads (see tsc_emulate) */
static __thread volatile int slice_due;   /* the time slice ended while the thread was in our code */
static __thread int cpu_depth;
static volatile int cpu_waiting;
void cpu_give(void);
void cpu_take(void);
static u32 tsc_reads, slice_yields;

Xbe xbe;
const char *game_path = "";
const char *saves_dir = "";
volatile int quitting;
static volatile u32 port_writes, port_reads;
static volatile u32 last_regs[9];   /* the last sample of the game code, for the log */
static const char *report_path;
static double seconds_limit = 20;
static int studio_session;
static struct timespec t0;

/* ------------------------------------------------------------------ reporting */
static pthread_mutex_t rep_lock = PTHREAD_MUTEX_INITIALIZER;
static u32 calls[KORD_MAX];
static u8 unimpl[KORD_MAX];
static u32 order_first[KORD_MAX];      /* when each kernel call was first made (call number) */
static atomic_uint ncalls;
#define MAXFILES 256
static struct { char path[160]; int found; int n; } files[MAXFILES];
static int nfiles;
static FILE *logf;

static double now_s(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (t.tv_sec - t0.tv_sec) + (t.tv_nsec - t0.tv_nsec) / 1e9;
}

void rt_log(const char *fmt, ...) {
    va_list a;
    va_start(a, fmt);
    pthread_mutex_lock(&rep_lock);
    FILE *o = logf ? logf : stderr;
    fprintf(o, "[%7.3f] ", now_s());
    vfprintf(o, fmt, a);
    fputc('\n', o);
    fflush(o);
    pthread_mutex_unlock(&rep_lock);
    va_end(a);
}

static const char *kname(int ord) {
    for (int i = 0; i < KEXPORT_COUNT; i++) if (kexports[i].ord == ord) return kexports[i].name;
    return "?";
}

void note_call(int ord) {
    if (ord <= 0 || ord >= KORD_MAX) return;
    u32 n = atomic_fetch_add(&ncalls, 1) + 1;
    if (calls[ord]++ == 0) {
        order_first[ord] = n;
        rt_log("kernel: %s (first call)", kname(ord));
    }
}

void note_unimplemented(int ord) {
    if (ord > 0 && ord < KORD_MAX && !unimpl[ord]) {
        unimpl[ord] = 1;
        rt_log("kernel: %s is not implemented yet (returns 0)", kname(ord));
    }
}

void note_file(const char *path, int found) {
    pthread_mutex_lock(&rep_lock);
    for (int i = 0; i < nfiles; i++)
        if (!strcmp(files[i].path, path)) { files[i].n++; pthread_mutex_unlock(&rep_lock); return; }
    if (nfiles < MAXFILES) {
        snprintf(files[nfiles].path, sizeof files[nfiles].path, "%s", path);
        files[nfiles].found = found;
        files[nfiles].n = 1;
        nfiles++;
    }
    pthread_mutex_unlock(&rep_lock);
    rt_log("file: %s%s", path, found ? "" : "  (not found)");
}

/* where the game spends its time: EIP samples of the main game thread */
#define HOT 4096
static u32 hot_eip[HOT], hot_n[HOT];
static pthread_t game_thread;
static volatile int game_thread_up;
/* the game's live threads, sampled in turn for the hot-spot list */
static pthread_t live[64];
static volatile int live_on[64];
static pthread_mutex_t live_lock = PTHREAD_MUTEX_INITIALIZER;
static int live_add(void) {
    pthread_mutex_lock(&live_lock);
    int i = 0;
    while (i < 64 && live_on[i]) i++;
    if (i < 64) { live[i] = pthread_self(); live_on[i] = 1; }
    pthread_mutex_unlock(&live_lock);
    return i;
}
static void live_del(int i) { if (i >= 0 && i < 64) live_on[i] = 0; }
void thread_leaving(void) { if (cur_thread) { live_del(cur_thread->live_slot); cur_thread->live_slot = -1; } }

static void hot_add(u32 eip) {
    u32 h = (eip * 2654435761u) & (HOT - 1);
    for (int i = 0; i < 64; i++) {
        u32 k = (h + i) & (HOT - 1);
        if (hot_eip[k] == eip || hot_eip[k] == 0) { hot_eip[k] = eip; hot_n[k]++; return; }
    }
}

static void json_str(FILE *o, const char *s) {
    fputc('"', o);
    for (; *s; s++) {
        if (*s == '"' || *s == '\\') { fputc('\\', o); fputc(*s, o); }
        else if ((u8)*s < 0x20) fprintf(o, "\\u%04x", (u8)*s);
        else fputc(*s, o);
    }
    fputc('"', o);
}

static int mapped_ok[8];
KThreadInfo *all_threads[64];
int n_threads;
volatile u8 *ac97;
volatile u32 *gpu;   /* our view of the GPU registers (0xFD000000) */
static int region_written(u32 start, u32 size) {
    if (!mapped_ok[start == 0xFD000000u ? 0 : 1]) return 0;
    const u32 *p = start == 0xFD000000u ? (const u32 *)gpu : (const u32 *)apu;   /* untrapped views */
    if (!p) return 0;
    int n = 0;
    for (u32 i = 0; i < size / 4; i += 16) if (p[i]) n++;
    return n;
}

static pthread_mutex_t fin_lock = PTHREAD_MUTEX_INITIALIZER;
static __thread int in_finish;
void finish(const char *status, const char *detail) {
    if (in_finish) _exit(1);         /* a fault while writing the report */
    in_finish = 1;
    pthread_mutex_lock(&fin_lock);   /* first one wins; others wait forever (we _exit) */
    quitting = 1;
    rt_log("finished: %s %s", status, detail ? detail : "");
    if (report_path) {
        FILE *o = fopen(report_path, "w");
        if (o) {
            fprintf(o, "{\n  \"title\": ");
            json_str(o, xbe.title);
            fprintf(o, ",\n  \"status\": ");
            json_str(o, status);
            fprintf(o, ",\n  \"detail\": ");
            json_str(o, detail ? detail : "");
            fprintf(o, ",\n  \"seconds\": %.2f,\n  \"threads\": %d,\n  \"kernel_calls_total\": %u,\n", now_s(), thread_count(), ncalls);
            fprintf(o, "  \"kernel_calls\": [");
            int first = 1;
            /* in the order the game first made them: that is how far its start-up got */
            for (u32 n = 1; ; ) {
                int best = -1;
                for (int k = 1; k < KORD_MAX; k++)
                    if (calls[k] && order_first[k] >= n && (best < 0 || order_first[k] < order_first[best])) best = k;
                if (best < 0) break;
                fprintf(o, "%s\n    {\"name\": \"%s\", \"count\": %u, \"implemented\": %s}", first ? "" : ",", kname(best), calls[best], unimpl[best] ? "false" : "true");
                first = 0;
                n = order_first[best] + 1;
            }
            fprintf(o, "\n  ],\n  \"files\": [");
            for (int i = 0; i < nfiles; i++) {
                fprintf(o, "%s\n    {\"path\": ", i ? "," : "");
                json_str(o, files[i].path);
                fprintf(o, ", \"found\": %s, \"opens\": %d}", files[i].found ? "true" : "false", files[i].n);
            }
            /* the 12 places the main thread was seen most */
            fprintf(o, "\n  ],\n  \"hot\": [");
            u32 total = 0;
            for (int i = 0; i < HOT; i++) total += hot_n[i];
            for (int r = 0; r < 12; r++) {
                int best = -1;
                for (int i = 0; i < HOT; i++) if (hot_n[i] && (best < 0 || hot_n[i] > hot_n[best])) best = i;
                if (best < 0) break;
                fprintf(o, "%s\n    {\"eip\": \"0x%08X\", \"share\": %.3f}", r ? "," : "", hot_eip[best], total ? (double)hot_n[best] / total : 0.0);
                hot_n[best] = 0;
            }
            fprintf(o, "\n  ],\n  \"hardware\": {\"gpu_words_written\": %d, \"apu_words_written\": %d, \"port_writes\": %u, \"port_reads\": %u, \"gpu_command_bytes\": %u, \"frames\": %u, \"vblanks\": %u, \"clears\": %u}\n}\n",
                    region_written(0xFD000000u, 0x1000000u), region_written(0xFE800000u, 0x80000u), port_writes, port_reads, gpu_bytes,
                    gpu_stat(0), gpu_stat(1), gpu_stat(2));
            rt_log("last sample: eip %08X eax %08X ebx %08X ecx %08X edx %08X esi %08X edi %08X ebp %08X esp %08X",
                   last_regs[0], last_regs[1], last_regs[2], last_regs[3], last_regs[4], last_regs[5], last_regs[6], last_regs[7], last_regs[8]);
            {   /* XR_PEEK=addr[:off],…: game memory at the end (addr:off reads *(addr)+off) */
                const char *e = getenv("XR_PEEK");
                while (e && *e) {
                    char *end;
                    u32 a = (u32)strtoul(e, &end, 16), off = 0, deref = 0;
                    if (end == e) break;
                    if (*end == ':') { deref = 1; off = (u32)strtoul(end + 1, &end, 16); }
                    u32 at = a;
                    if (deref) at = (a >= 0x10000 ? *(u32 *)(uintptr_t)a : 0) + off;
                    if (at >= 0x10000) rt_log("peek %08X%s: %08X %08X %08X %08X", at, deref ? " (through pointer)" : "",
                                              ((u32 *)(uintptr_t)at)[0], ((u32 *)(uintptr_t)at)[1], ((u32 *)(uintptr_t)at)[2], ((u32 *)(uintptr_t)at)[3]);
                    e = *end ? end + 1 : end;
                }
            }
            gpu_summary();
            apu_summary();
            usb_summary();
            if (tsc_trap > 0) rt_log("cpu: %u time stamp counter reads by the game, answered at 733 MHz; %u time slices taken up on the way back from our code", tsc_reads, slice_yields);
            kernel_memory_summary();
            for (int i = 0; i < n_threads && i < 64; i++) {
                KThreadInfo *t = all_threads[i];
                if (!t || t->live_slot < 0) continue;     /* gone */
                int c = t->in_call;
                if (c >= 0) {
                    /* the game's frames above the call (ebp chain, inside this thread's stack) */
                    char fr[200]; int fn = 0;
                    u32 bp = t->call_ebp, lo = t->stack_hi ? t->stack_hi - 0x900000u : 0;
                    for (int d = 0; d < 8 && bp >= lo && bp + 8 <= t->stack_hi && !(bp & 3); d++) {
                        u32 ret = ((u32 *)(uintptr_t)bp)[1];
                        if (ret < xbe.base || ret >= xbe.base + xbe.image_size) break;
                        fn += snprintf(fr + fn, sizeof fr - fn, " %08X", ret);
                        u32 nb = ((u32 *)(uintptr_t)bp)[0];
                        if (nb <= bp) break;
                        bp = nb;
                    }
                    fr[fn] = 0;
                    char w[120] = ""; int wn = 0;
                    for (int k = 0; k < t->nwaiting && k < 4; k++) {
                        u32 o = t->waiting_on[k];
                        wn += snprintf(w + wn, sizeof w - wn, "%s%08X (type %u, state %d)", k ? ", " : "; waiting on ", o, *(u8 *)(uintptr_t)o, *(i32 *)(uintptr_t)(o + 4));
                    }
                    rt_log("thread %u: in %s (called from %08X; frames%s%s), last seen in game code at %08X", t->id, kname(c), t->call_from,
                           fn ? fr : " ?", w, t->last_eip);
                }
                else rt_log("thread %u: in game code, last seen at %08X", t->id, t->last_eip);
            }
            if (mapped_ok[1] && apu) {   /* the audio processor's registers the game set */
                char b[1200]; int n = 0, k = 0;
                volatile u32 *ap = apu;
                for (u32 i = 0; i < 0x80000 / 4 && k < 48; i++)
                    if (ap[i] && i != 0x20010 / 4) { n += snprintf(b + n, sizeof b - n, " %05X=%08X", i * 4, ap[i]); k++; }
                rt_log("apu regs:%s", b);
                u32 gps = ap[0x2040 / 4];
                if (gps && gps < 0x04000000u) {
                    const u32 *pt = (const u32 *)(uintptr_t)(0x80000000u + gps);
                    rt_log("apu gp scratch table: %08X %08X %08X %08X %08X %08X", pt[0], pt[1], pt[2], pt[3], pt[4], pt[5]);
                }
            }
            if (gpu) {
                volatile u32 *r = gpu;
                rt_log("gpu regs: PMC_INTR %08X PMC_INTR_EN %08X PFIFO_INTR %08X PFIFO_INTR_EN %08X PGRAPH_INTR %08X PGRAPH_INTR_EN %08X PCRTC_INTR %08X PCRTC_INTR_EN %08X PCRTC_START %08X",
                       r[0x100 / 4], r[0x140 / 4], r[0x2100 / 4], r[0x2140 / 4], r[0x400100 / 4], r[0x400140 / 4], r[0x600100 / 4], r[0x600140 / 4], r[0x600800 / 4]);
            }
            fclose(o);
        }
    }
    fflush(NULL);
    _exit(0);
}

/* ------------------------------------------------------------------ crashes and hangs */
/* I/O ports: games talk to some hardware with in/out (the video encoder, SMBus, the PIC). A Linux
 * program may not, so the fault lands here: decode the instruction, act it out, step past it. */

static u32 port_in(u16 port, int size) {
    (void)size;
    port_reads++;
    if (port >= 0xC000 && port <= 0xC00F) return port == 0xC000 ? 0x10 : 0;   /* SMBus: "done" */
    if (port == 0x80C0) return (gpu_stat(1) & 1) << 5;   /* GPIO: bit 5 is the TV encoder's odd/even field */
    return 0;
}
static int emulate_io(ucontext_t *uc) {
    greg_t *g = uc->uc_mcontext.gregs;
    u32 at = (u32)g[REG_EIP];
    if (at < xbe.base || at + 4 > xbe.base + xbe.image_size) return 0;   /* not the game's code: a real fault */
    const u8 *p = (const u8 *)(uintptr_t)at;
    int len = 0, size = 4;
    if (p[0] == 0x66) { size = 2; len = 1; }
    u8 op = p[len];
    u16 port = (u16)g[REG_EDX];
    u32 *eax = (u32 *)&g[REG_EAX];
    switch (op) {
    case 0xEE: port_writes++; len += 1; break;                                  /* out dx, al */
    case 0xEF: port_writes++; len += 1; break;                                  /* out dx, ax/eax */
    case 0xE6: case 0xE7: port_writes++; len += 2; break;                       /* out imm8, al/eax */
    case 0xEC: *eax = (*eax & ~0xFFu) | (port_in(port, 1) & 0xFF); len += 1; break;
    case 0xED: { u32 v = port_in(port, size); *eax = size == 2 ? ((*eax & ~0xFFFFu) | (v & 0xFFFF)) : v; len += 1; break; }
    case 0xE4: *eax = (*eax & ~0xFFu) | (port_in(p[len + 1], 1) & 0xFF); len += 2; break;
    case 0xE5: { u32 v = port_in(p[len + 1], size); *eax = size == 2 ? ((*eax & ~0xFFFFu) | (v & 0xFFFF)) : v; len += 2; break; }
    case 0xFA: case 0xFB: case 0xF4: len += 1; break;                           /* cli / sti / hlt */
    case 0x0F: {
        u8 o2 = p[len + 1];
        if (o2 == 0x08 || o2 == 0x09) { len += 2; break; }                      /* invd / wbinvd */
        if (o2 == 0x30) { len += 2; break; }                                    /* wrmsr */
        if (o2 == 0x32) { g[REG_EAX] = 0; g[REG_EDX] = 0; len += 2; break; }    /* rdmsr */
        if (o2 == 0x06) { len += 2; break; }                                    /* clts */
        if (o2 == 0x20 || o2 == 0x22 || o2 == 0x21 || o2 == 0x23) {             /* mov to/from cr/dr */
            static const int regs[8] = {REG_EAX, REG_ECX, REG_EDX, REG_EBX, REG_ESP, REG_EBP, REG_ESI, REG_EDI};
            if (o2 == 0x20 || o2 == 0x21) g[regs[p[len + 2] & 7]] = 0;
            len += 3;
            break;
        }
        return 0;
    }
    default: return 0;
    }
    g[REG_EIP] += len;
    return 1;
}

/* GPU registers with side effects: their pages are read-only, so a write faults here. We let that one
 * instruction run (page writable, single step), then apply what the hardware does with the value. */
static const u32 w1c_regs[] = {0x002100u, 0x400100u, 0x600100u, 0x400108u};   /* interrupt status: write 1 to clear */
/* pages the game cannot touch without us: PMC (its interrupt summary is worked out when read),
 * PFIFO, PGRAPH and PCRTC (their interrupt bits clear when written with 1) */
static const u32 trap_pages[] = {0xFD000000u, 0xFD002000u, 0xFD400000u, 0xFD600000u, 0xFEC00000u, 0xFE801000u, 0xFED00000u};
/* and the audio processor's voice processor command window (methods, as with the GPU) */
#define VP_LO 0xFE820000u
#define VP_HI 0xFE830000u
static __thread u32 trap_page, trap_addr, trap_write, trap_snap[1024];
/* does this instruction store to memory? (the forms compilers use for device registers) */
static int is_store(const u8 *p) {
    while (*p == 0x66 || *p == 0xF0 || *p == 0x26 || *p == 0x2E || *p == 0x36 || *p == 0x3E || *p == 0x64 || *p == 0x65) p++;
    u8 op = p[0], reg = (p[1] >> 3) & 7;
    switch (op) {
    case 0x88: case 0x89: case 0xC6: case 0xC7: case 0xA2: case 0xA3: case 0x86: case 0x87:
    case 0x00: case 0x01: case 0x08: case 0x09: case 0x20: case 0x21: case 0x28: case 0x29: case 0x30: case 0x31:
        return 1;
    case 0x80: case 0x81: case 0x83: return reg != 7;          /* not cmp */
    case 0xFE: case 0xFF: return reg <= 1;                     /* inc / dec */
    case 0xF6: case 0xF7: return reg == 2 || reg == 3;         /* not / neg */
    case 0x0F: return p[1] == 0xAB || p[1] == 0xB3 || p[1] == 0xBB || p[1] == 0xBA;   /* bts/btr/btc */
    }
    return 0;
}
static int mmio_trapped(u32 a) {
    for (unsigned i = 0; i < sizeof trap_pages / 4; i++) if ((a & ~0xFFFu) == trap_pages[i]) return 1;
    return apu && a >= VP_LO && a < VP_HI;
}
static void mmio_protect(int on) {
    if (!mapped_ok[0]) return;
    for (unsigned i = 0; i < sizeof trap_pages / 4; i++)
        if (trap_pages[i] < 0xFE000000u || (trap_pages[i] == 0xFED00000u ? usbr != NULL : trap_pages[i] >= 0xFEC00000u ? ac97 != NULL : apu != NULL))
        mprotect((void *)(uintptr_t)trap_pages[i], 0x1000, on ? PROT_NONE : PROT_READ | PROT_WRITE);
    if (apu) mprotect((void *)(uintptr_t)VP_LO, VP_HI - VP_LO, on ? PROT_NONE : PROT_READ | PROT_WRITE);
}
static int mmio_write_begin(ucontext_t *uc, u32 addr) {
    if (!mmio_trapped(addr) || trap_page || !gpu) return 0;
    trap_page = addr & ~0xFFFu;
    trap_addr = addr & ~3u;
    {
        u32 at = (u32)uc->uc_mcontext.gregs[REG_EIP];
        trap_write = at >= xbe.base && at < xbe.base + xbe.image_size && is_store((const u8 *)(uintptr_t)at);
    }
    gpu_update_pmc();
    mprotect((void *)(uintptr_t)trap_page, 0x1000, PROT_READ | PROT_WRITE);
    memcpy(trap_snap, (const void *)(uintptr_t)trap_page, 0x1000);
    uc->uc_mcontext.gregs[REG_EFL] |= 0x100;   /* trap after this instruction */
    return 1;
}
/* ---- probes (XR_PROBE=addr[,addr…]): a breakpoint at a game address that logs the registers and a
 * few stack words each time it is reached (up to 8 times each), then lets the game carry on. A tool
 * for finding out why a game goes wrong. */
#define NPROBE 16
static u32 probe_at[NPROBE], probe_hits[NPROBE];
static u8 probe_byte[NPROBE];
static int nprobes;
static __thread int probe_rearm = -1;
static void probes_arm(void) {
    const char *e = getenv("XR_PROBE");
    while (e && *e && nprobes < NPROBE) {
        char *end;
        u32 a = (u32)strtoul(e, &end, 16);
        if (end == e) break;
        if (a >= xbe.base && a < xbe.base + xbe.image_size) {
            probe_at[nprobes] = a;
            probe_byte[nprobes] = *(u8 *)(uintptr_t)a;
            *(u8 *)(uintptr_t)a = 0xCC;
            nprobes++;
        }
        e = *end ? end + 1 : end;
    }
}
static int probe_hit(ucontext_t *uc) {
    greg_t *g = uc->uc_mcontext.gregs;
    if (probe_rearm >= 0) {                 /* the original instruction has run: put the breakpoint back */
        *(u8 *)(uintptr_t)probe_at[probe_rearm] = 0xCC;
        probe_rearm = -1;
        g[REG_EFL] &= ~0x100;
        return 1;
    }
    u32 at = (u32)g[REG_EIP] - 1;
    for (int i = 0; i < nprobes; i++) {
        if (probe_at[i] != at) continue;
        static long skip = -1;
        if (skip < 0) skip = getenv("XR_PROBE_SKIP") ? atol(getenv("XR_PROBE_SKIP")) : 0;
        static double after = -1;
        static struct timespec t0;
        if (after < 0) { after = getenv("XR_PROBE_AFTER") ? atof(getenv("XR_PROBE_AFTER")) : 0; clock_gettime(CLOCK_MONOTONIC, &t0); }
        struct timespec tn;
        clock_gettime(CLOCK_MONOTONIC, &tn);
        int late = (tn.tv_sec - t0.tv_sec) + (tn.tv_nsec - t0.tv_nsec) / 1e9 >= after;
        static long only = -1;   /* XR_PROBE_THREAD=n: only that thread's visits */
        if (only < 0) only = getenv("XR_PROBE_THREAD") ? atol(getenv("XR_PROBE_THREAD")) : 0;
        if (only && (!cur_thread || cur_thread->id != (u32)only)) late = 0;
        u32 hit = late ? probe_hits[i]++ : 0;
        if (late && hit >= (u32)skip && hit < (u32)skip + 8) {
            u32 *sp = (u32 *)(uintptr_t)g[REG_ESP];
            if (getenv("XR_PROBE_STR")) {   /* the text each register points to, read safely */
                static const int regs[] = {REG_EAX, REG_EBX, REG_ECX, REG_EDX, REG_ESI, REG_EDI};
                static const char *nm[] = {"eax", "ebx", "ecx", "edx", "esi", "edi"};
                for (int r = 0; r < 6; r++) {
                    char buf[33] = {0}, out[140];
                    struct iovec lo = {buf, 32}, re = {(void *)(uintptr_t)(u32)g[regs[r]], 32};
                    if ((u32)g[regs[r]] < 0x10000 || process_vm_readv(getpid(), &lo, 1, &re, 1, 0) != 32) continue;
                    int n = 0;
                    for (int k = 0; k < 32; k++) {
                        unsigned char c = (unsigned char)buf[k];
                        n += (c >= 32 && c < 127) ? snprintf(out + n, sizeof out - n, "%c", c) : snprintf(out + n, sizeof out - n, "\\x%02x", c);
                    }
                    rt_log("probe %08X   %s -> \"%s\"", at, nm[r], out);
                }
            }
            rt_log("probe %08X hit %u (thread %u): eax %08X ebx %08X ecx %08X edx %08X esi %08X edi %08X ebp %08X esp %08X | %08X %08X %08X %08X",
                   at, hit, cur_thread ? cur_thread->id : 0, (u32)g[REG_EAX], (u32)g[REG_EBX], (u32)g[REG_ECX], (u32)g[REG_EDX],
                   (u32)g[REG_ESI], (u32)g[REG_EDI], (u32)g[REG_EBP], (u32)g[REG_ESP], sp[0], sp[1], sp[2], sp[3]);
            if (getenv("XR_PROBE_STACK")) {     /* words on the stack that point into the game's code: the likely callers */
                char out[400]; int n = 0, k = 0;
                for (u32 w = 0; w < 512 && k < 16; w++) {
                    u32 v = sp[w];
                    if (v > xbe.base + 0x1000 && v < xbe.base + xbe.image_size && *(u8 *)(uintptr_t)(v - 5) == 0xE8) {   /* after a call */
                        n += snprintf(out + n, sizeof out - n, " %08X", v); k++;
                    }
                }
                rt_log("probe %08X callers:%s", at, out);
            }
        }
        *(u8 *)(uintptr_t)at = probe_byte[i];   /* run the real instruction once, single-stepped */
        g[REG_EIP] = at;
        g[REG_EFL] |= 0x100;
        probe_rearm = i;
        return 1;
    }
    return 0;
}

static void on_trap(int sig, siginfo_t *si, void *ctx) {
    (void)sig; (void)si;
    ucontext_t *uc = ctx;
    if (nprobes && !trap_page && probe_hit(uc)) return;
    uc->uc_mcontext.gregs[REG_EFL] &= ~0x100;
    if (!trap_page) return;
    if (trap_page >= 0xFE800000u && trap_page < 0xFE880000u) {
        if (trap_write) apu_write(trap_addr - 0xFE800000u, trap_snap[(trap_addr & 0xFFF) / 4]);
        mprotect((void *)(uintptr_t)trap_page, 0x1000, PROT_NONE);
        trap_page = 0;
        return;
    }
    if (trap_page == 0xFED00000u) {                   /* USB host controller */
        if (trap_write) { u32 off = trap_addr - 0xFED00000u; usb_write(off, usbr[off / 4], trap_snap[off / 4]); }
        mprotect((void *)(uintptr_t)trap_page, 0x1000, PROT_NONE);
        trap_page = 0;
        return;
    }
    if (trap_page == 0xFEC00000u) {
        /* AC97 bus-master channels (0x100 + n*0x10): "reset registers" (control bit 1) finishes at once */
        for (int c = 0; c < 8; c++) ac97[0x100 + c * 0x10 + 0xB] &= ~0x02;
        mprotect((void *)(uintptr_t)trap_page, 0x1000, PROT_NONE);
        trap_page = 0;
        return;
    }
    volatile u32 *pg = gpu + (trap_page - 0xFD000000u) / 4;
    for (unsigned i = 0; i < sizeof w1c_regs / 4; i++) {
        if (!trap_write || w1c_regs[i] != trap_addr - 0xFD000000u) continue;
        u32 k = (w1c_regs[i] & 0xFFF) / 4;
        u32 written = pg[k], old = trap_snap[k];
        pg[k] = old & ~written;
    }
    gpu_update_pmc();
    mprotect((void *)(uintptr_t)trap_page, 0x1000, PROT_NONE);
    trap_page = 0;
}

/* ---- the time stamp counter. Games read RDTSC and take it to count at the Xbox's 733 MHz; this PC's
 * counts several times faster, so their clocks would run fast (Corvette's frame queue jams on the
 * loading screen). Game threads have RDTSC trap (PR_TSC_SIGSEGV) and get the 733 MHz count that
 * KeQueryPerformanceCounter gives. Our own clock reads go straight to the system (the C library's
 * fast path reads the counter itself and would trap too); XR_HOST_TSC=1 turns this off. */
int clock_gettime(clockid_t c, struct timespec *t) { return (int)syscall(SYS_clock_gettime, c, t); }
static __thread int tsc_host;      /* our code on this thread needed the real counter: it is on until game code runs again */
static void tsc_trap_thread(void) {
    if (tsc_trap < 0) tsc_trap = !getenv("XR_HOST_TSC");
    if (tsc_trap) prctl(PR_SET_TSC, PR_TSC_SIGSEGV, 0, 0, 0);
}
static int tsc_emulate(ucontext_t *uc) {
    greg_t *g = uc->uc_mcontext.gregs;
    const u8 *c = (const u8 *)(uintptr_t)(u32)g[REG_EIP];
    int len = (c[0] == 0x0F && c[1] == 0x31) ? 2 : (c[0] == 0x0F && c[1] == 0x01 && c[2] == 0xF9) ? 3 : 0;   /* rdtsc, rdtscp */
    if (!len) return 0;
    if ((u32)g[REG_EIP] >= 0xC0000000u) {     /* ours (or the C library's): let it read the real counter */
        prctl(PR_SET_TSC, PR_TSC_ENABLE, 0, 0, 0);
        tsc_host = 1;
        static int said;
        if (said++ < 5) rt_log("cpu: our code at %08X read the time stamp counter (thread %d)", (u32)g[REG_EIP], cur_thread ? (int)cur_thread->id : -1);
        return 1;
    }
    u64 v = perf_counter();
    g[REG_EAX] = (u32)v;
    g[REG_EDX] = (u32)(v >> 32);
    if (len == 3) g[REG_ECX] = 0;
    g[REG_EIP] += len;
    tsc_reads++;
    /* a game spinning on the counter is nearly always in here when its time slice ends; it lets the
     * others run on its way back to the game instead (else it could keep the CPU for seconds) */
    slice_point();
    return 1;
}
/* a safe point on the way back to game code (end of a kernel call, an emulated instruction): if the
 * time slice ended while the thread was in our code, let the others run now */
void slice_point(void) {
    if (slice_due && cpu_depth == 1 && cpu_waiting) { slice_due = 0; slice_yields++; int e = errno; cpu_give(); cpu_take(); errno = e; }
}
static void tsc_back_on_trap(u32 eip) {   /* game code again: trap its reads again */
    if (tsc_host && eip < 0xC0000000u) { prctl(PR_SET_TSC, PR_TSC_SIGSEGV, 0, 0, 0); tsc_host = 0; }
}

static void on_fault(int sig, siginfo_t *si, void *ctx) {
    ucontext_t *uc = ctx;
    if (sig == SIGSEGV && tsc_trap > 0 && tsc_emulate(uc)) return;
    if (sig == SIGSEGV && emulate_io(uc)) return;
    if (sig == SIGSEGV && mmio_write_begin(uc, (u32)(uintptr_t)si->si_addr)) return;
    u32 eip = uc->uc_mcontext.gregs[REG_EIP];
    char d[200];
    snprintf(d, sizeof d, "%s at eip 0x%08X touching 0x%08X (thread %u)", sig == SIGSEGV ? "memory fault" : sig == SIGILL ? "illegal instruction" :
             sig == SIGFPE ? "arithmetic fault" : sig == SIGBUS ? "bus error" : "signal", eip, (u32)(uintptr_t)si->si_addr,
             cur_thread ? cur_thread->id : 0);
    hot_add(eip);
    {
        greg_t *g = uc->uc_mcontext.gregs;
        rt_log("crash registers: eax %08X ebx %08X ecx %08X edx %08X esi %08X edi %08X ebp %08X esp %08X",
               (u32)g[REG_EAX], (u32)g[REG_EBX], (u32)g[REG_ECX], (u32)g[REG_EDX], (u32)g[REG_ESI], (u32)g[REG_EDI], (u32)g[REG_EBP], (u32)g[REG_ESP]);
        u32 *sp = (u32 *)(uintptr_t)g[REG_ESP];
        char b[200]; int n = 0;
        for (int i = 0; i < 12; i++) n += snprintf(b + n, sizeof b - n, " %08X", sp[i]);
        rt_log("crash stack:%s", b);
        /* likely return addresses: stack words pointing just after a call (e8 rel32, ff /2) */
        n = 0;
        u32 lo = xbe.base + 0x1000, hi = xbe.base + xbe.image_size;
        int k = 0;
        u32 top = cur_thread && cur_thread->stack_hi ? cur_thread->stack_hi : (u32)(uintptr_t)(sp + 64);
        for (int i = 0; i < 1024 && k < 14; i++) {
            u32 *w = sp + i;
            if ((u32)(uintptr_t)(w + 1) > top) break;
            u32 r = *w;
            if (r < lo + 8 || r >= hi) continue;
            const u8 *c = (const u8 *)(uintptr_t)r;
            if (c[-5] == 0xE8 || (c[-2] == 0xFF && (c[-1] & 0x38) == 0x10) || (c[-3] == 0xFF && (c[-2] & 0x38) == 0x10)
                || (c[-6] == 0xFF && (c[-5] & 0x38) == 0x10) || (c[-7] == 0xFF && (c[-6] & 0x38) == 0x10)) {
                n += snprintf(b + n, sizeof b - n, " %08X", r);
                k++;
            }
        }
        rt_log("crash calls:%s", b);
    }
    finish("crashed", d);
}


static void on_sample(int sig, siginfo_t *si, void *ctx) {
    (void)sig; (void)si;
    ucontext_t *uc = ctx;
    u32 eip = uc->uc_mcontext.gregs[REG_EIP];
    tsc_back_on_trap(eip);
    if (cur_thread) cur_thread->samples++;
    if (eip < 0xC0000000u) {               /* the game's own code, not ours */
        if (cur_thread) cur_thread->last_eip = eip;
        hot_add(eip);
        greg_t *g = uc->uc_mcontext.gregs;
        last_regs[0] = eip; last_regs[1] = g[REG_EAX]; last_regs[2] = g[REG_EBX]; last_regs[3] = g[REG_ECX];
        last_regs[4] = g[REG_EDX]; last_regs[5] = g[REG_ESI]; last_regs[6] = g[REG_EDI]; last_regs[7] = g[REG_EBP];
        last_regs[8] = g[REG_ESP];
    }
}

/* ---- the one CPU: a fair (ticket) lock */
static pthread_mutex_t cpu_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cpu_c = PTHREAD_COND_INITIALIZER;
static u32 cpu_next, cpu_serving;
KThreadInfo *volatile cpu_owner_info;   /* which thread has the CPU (for reports) */
static pthread_t cpu_owner;
static volatile int cpu_owned;
void cpu_take(void) { cpu_take_working(NULL); }
/* the same, doing `work` every 200 µs while waiting (the GPU keeps taking commands meanwhile) */
void cpu_take_working(void (*work)(void)) {
    if (cpu_depth++) return;
    pthread_mutex_lock(&cpu_m);
    u32 me = cpu_next++;
    cpu_waiting++;
    while (cpu_serving != me) {
        if (!work) { pthread_cond_wait(&cpu_c, &cpu_m); continue; }
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 200000;
        if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
        if (pthread_cond_timedwait(&cpu_c, &cpu_m, &ts) && cpu_serving != me) {
            pthread_mutex_unlock(&cpu_m);
            work();
            pthread_mutex_lock(&cpu_m);
        }
    }
    cpu_waiting--;
    cpu_owner_info = cur_thread;
    cpu_owner = pthread_self();
    cpu_owned = 1;
    pthread_mutex_unlock(&cpu_m);
}
void cpu_give(void) {
    if (!cpu_depth || --cpu_depth) return;
    pthread_mutex_lock(&cpu_m);
    cpu_owned = 0;
    cpu_serving++;
    pthread_cond_broadcast(&cpu_c);
    pthread_mutex_unlock(&cpu_m);
}
/* the time slice is over: if the thread is in game code and others wait, let them run */
static void on_slice(int sig, siginfo_t *si, void *ctx) {
    (void)sig; (void)si;
    ucontext_t *uc = ctx;
    u32 eip = uc->uc_mcontext.gregs[REG_EIP];
    tsc_back_on_trap(eip);
    if (eip >= 0xC0000000u && cpu_depth == 1 && cpu_waiting) slice_due = 1;   /* taken up on the way back (tsc_emulate) */
    if (getenv("XR_TRACE_SLICE")) { static int n; if (n++ % atoi(getenv("XR_TRACE_SLICE")) == 0) rt_log("slice: thread %d eip %08X depth %d waiting %d call %d from %08X", cur_thread ? (int)cur_thread->id : -1, eip, cpu_depth, cpu_waiting, cur_thread ? cur_thread->in_call : -2, cur_thread ? cur_thread->call_from : 0); }
    if (eip >= 0xC0000000u || cpu_depth != 1 || !cpu_waiting) return;
    slice_due = 0;
    int saved = errno;
    cpu_give();
    cpu_take();
    errno = saved;
}

static void *watchdog(void *arg) {
    (void)arg;
    while (!quitting) {
        usleep(2000);
        static int slice;
        if (++slice >= 3) {   /* about 5 ms */
            slice = 0;
            pthread_mutex_lock(&cpu_m);
            if (cpu_owned && cpu_waiting) pthread_kill(cpu_owner, SIGUSR2);
            {   /* XR_TRACE_HOLD: a thread that keeps the CPU from others for half a second or more */
                static u32 last_serving, held;
                static int on = -1;
                if (on < 0) on = getenv("XR_TRACE_HOLD") != NULL;
                if (on && cpu_owned && cpu_waiting && cpu_serving == last_serving) {
                    if (++held == 80) {
                        KThreadInfo *o = cpu_owner_info;
                        rt_log("cpu: thread %d has kept the CPU %u ms with %d waiting (in call %d from %08X, last seen at %08X)", o ? (int)o->id : -1,
                               held * 6, cpu_waiting, o ? o->in_call : -2, o ? o->call_from : 0, o ? o->last_eip : 0);
                    }
                } else held = 0;
                last_serving = cpu_serving;
            }
            pthread_mutex_unlock(&cpu_m);
        }
        static int turn;
        pthread_mutex_lock(&live_lock);
        for (int k = 0; k < 64; k++) {
            int i = (turn + k) % 64;
            if (live_on[i]) { pthread_kill(live[i], SIGUSR1); turn = i + 1; break; }
        }
        pthread_mutex_unlock(&live_lock);
        // Studio keeps the write end open until Stop or app exit, including across reboots.
        static unsigned checks;
        if (studio_session && ++checks % 40 == 0) {
            struct pollfd stop = { STDIN_FILENO, POLLIN, 0 };
            if (poll(&stop, 1, 0) > 0 && (stop.revents & (POLLHUP | POLLERR | POLLNVAL)))
                finish("exited", "session ended");
        }
        if (seconds_limit > 0 && now_s() >= seconds_limit) {
            char d[64];
            snprintf(d, sizeof d, "still running after %.0f s", seconds_limit);
            finish("running", d);
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ threads */
__thread KThreadInfo *cur_thread;
static atomic_int next_ldt = 1, nthreads;
static atomic_uint next_tid = 1;
int thread_count(void) { return nthreads; }

/* The Xbox processor block: NT_TIB at 0 (ExceptionList, StackBase, StackLimit, …, Self at 0x18),
 * SelfPcr 0x1C, Prcb 0x20, Irql 0x24, then the KPRCB: CurrentThread at 0x28. The game finds its
 * thread there and its TLS data at KTHREAD+0x28. */
void thread_setup_current(KThreadInfo *t, u32 stack_top, u32 stack_size) {
    /* a separate stack for the fault handler, so a stack overflow is reported rather than fatal */
    stack_t ss = {.ss_sp = malloc(65536), .ss_size = 65536};
    sigaltstack(&ss, NULL);
    t->stack_hi = stack_top;
    t->in_call = -1;
    tsc_trap_thread();
    {
        int k = __atomic_fetch_add(&n_threads, 1, __ATOMIC_SEQ_CST);
        if (k < 64) all_threads[k] = t;
    }
    t->kpcr = guest_alloc(0x400, 16, 0);
    t->kthread = guest_alloc(0x400, 16, 0);
    memset(t->kpcr, 0, 0x400);
    memset(t->kthread, 0, 0x400);
    u32 pcr = (u32)(uintptr_t)t->kpcr;
    *(u32 *)(t->kpcr + 0x00) = 0xFFFFFFFFu;                 /* no exception handlers yet */
    *(u32 *)(t->kpcr + 0x04) = stack_top;
    *(u32 *)(t->kpcr + 0x08) = stack_top - stack_size;
    *(u32 *)(t->kpcr + 0x18) = pcr;
    *(u32 *)(t->kpcr + 0x1C) = pcr;
    *(u32 *)(t->kpcr + 0x20) = pcr + 0x28;
    *(u8 *)(t->kpcr + 0x24) = 0;                             /* PASSIVE_LEVEL */
    *(u32 *)(t->kpcr + 0x28) = (u32)(uintptr_t)t->kthread;
    /* TLS: the game's template (raw data + zero fill), one copy per thread */
    if (xbe.tls_dir) {
        u32 *td = (u32 *)(uintptr_t)xbe.tls_dir;
        u32 start = td[0], end = td[1], index_addr = td[2], zero = td[4];
        u32 raw = end > start ? end - start : 0;
        t->tls = guest_alloc(raw + zero + 16, 16, 0);
        memset(t->tls, 0, raw + zero + 16);
        if (raw) memcpy(t->tls + 4, (void *)(uintptr_t)start, raw);
        /* TlsData points at the block; the word before the data holds its own address, as the
         * code reaches it either way */
        *(u32 *)t->tls = (u32)(uintptr_t)(t->tls + 4);
        *(u32 *)(t->kthread + 0x28) = (u32)(uintptr_t)(t->tls + 4);
        /* the Xbox kernel puts the TLS data at the top of the stack, so XAPI finds it through StackBase:
         * [StackBase + index*4] is the TLS data (GetLastError/SetLastError use this) */
        *(u32 *)(t->kpcr + 0x04) = (u32)(uintptr_t)t->tls;
        if (index_addr) *(u32 *)(uintptr_t)index_addr = 0;
    }
    t->id = atomic_fetch_add(&next_tid, 1);
    *(u32 *)(t->kthread + 0x2C) = t->id;
    t->kthread[0] = 6;                                       /* a thread object: signaled when it ends */
    {   /* the one process every thread belongs to (KTHREAD ApcState: list heads at 0x34, Process at 0x44);
         * XAPI keeps the process's time slice there (XSetProcessQuantumLength) */
        static u8 *proc;
        if (!proc) {
            proc = guest_alloc(0x40, 16, 0);
            memset(proc, 0, 0x40);
            u32 pa = (u32)(uintptr_t)proc;
            *(u32 *)(proc + 0x00) = pa; *(u32 *)(proc + 0x04) = pa;               /* ReadyListHead */
            *(u32 *)(proc + 0x08) = pa + 8; *(u32 *)(proc + 0x0C) = pa + 8;       /* ThreadListHead */
            *(u32 *)(proc + 0x14) = 60;                                           /* ThreadQuantum */
            proc[0x18] = 8;                                                       /* BasePriority */
        }
        u32 k = (u32)(uintptr_t)t->kthread;
        for (int i = 0; i < 2; i++) { *(u32 *)(t->kthread + 0x34 + 8 * i) = k + 0x34 + 8 * i; *(u32 *)(t->kthread + 0x38 + 8 * i) = k + 0x34 + 8 * i; }
        *(u32 *)(t->kthread + 0x44) = (u32)(uintptr_t)proc;
    }
    /* an LDT segment for this thread's processor block, loaded into fs */
    t->ldt_entry = atomic_fetch_add(&next_ldt, 1);
    struct user_desc d = {0};
    d.entry_number = t->ldt_entry;
    d.base_addr = pcr;
    d.limit = 0x3FF;
    d.seg_32bit = 1;
    d.useable = 1;
    if (syscall(SYS_modify_ldt, 1, &d, sizeof d) != 0) {
        rt_log("modify_ldt failed: %s", strerror(errno));
        finish("crashed", "could not give the thread its Xbox processor block (modify_ldt)");
    }
    u16 sel = (u16)((t->ldt_entry << 3) | 7);
    __asm__ volatile("movw %0, %%fs" ::"r"(sel));
    cur_thread = t;
    atomic_fetch_add(&nthreads, 1);
    t->live_slot = live_add();   /* sampled for the hot-spot list (game threads and our DPC/GPU threads) */
}

typedef struct { u32 system_routine, start_routine, start_context; KThreadInfo *info; } Start;

static void *thread_main(void *arg) {
    Start s = *(Start *)arg;
    free(arg);
    pthread_attr_t a;
    void *stk;
    size_t sz;
    pthread_getattr_np(pthread_self(), &a);
    pthread_attr_getstack(&a, &stk, &sz);
    thread_setup_current(s.info, (u32)(uintptr_t)stk + sz, sz);
    rt_log("thread %u starts at 0x%08X (routine 0x%08X, context 0x%08X)", s.info->id, s.system_routine ? s.system_routine : s.start_routine,
           s.start_routine, s.start_context);

    cpu_take();
    if (s.system_routine)
        ((void(STDCALL *)(u32, u32))(uintptr_t)s.system_routine)(s.start_routine, s.start_context);
    else
        ((void(STDCALL *)(u32))(uintptr_t)s.start_routine)(s.start_context);
    cpu_give();
    rt_log("thread %u returned", s.info->id);
    thread_leaving();
    kernel_thread_exited(s.info->kthread);
    atomic_fetch_sub(&nthreads, 1);
    return NULL;
}

u32 thread_start(u32 system_routine, u32 start_routine, u32 start_context, u32 *thread_id, int suspended) {
    (void)suspended;
    Start *s = malloc(sizeof *s);
    s->system_routine = system_routine;
    s->start_routine = start_routine;
    s->start_context = start_context;
    s->info = calloc(1, sizeof(KThreadInfo));
    pthread_attr_t a;
    pthread_attr_init(&a);
    /* games keep big arrays on the stack: a roomy stack, never less than the game's own size */
    u32 want = xbe.stack_size * 2 > (8u << 20) ? xbe.stack_size * 2 : (8u << 20);
    pthread_attr_setstacksize(&a, want);
    pthread_attr_setguardsize(&a, 1 << 20);
    pthread_t th;
    if (pthread_create(&th, &a, thread_main, s) != 0) return 0;
    pthread_detach(th);
    KThreadInfo *info = s->info;    /* s is freed by the thread */
    for (int i = 0; i < 20000 && !info->id; i++) usleep(100);
    if (thread_id) *thread_id = info->id;
    return (u32)(uintptr_t)info->kthread;
}

/* ------------------------------------------------------------------ kernel stubs */
/* One stub per import: push edx; push ecx; lea eax,[esp+12]; push eax; push ord; mov eax,hle_dispatch;
 * call eax; add esp,16; ret N   (N = the bytes a stdcall/fastcall function removes; 0 for cdecl). */
static u8 *stubs;

static u32 make_stub(int ord, int argbytes) {
    static int used;
    u8 *p = stubs + used;
    u8 code[] = {0x52, 0x51, 0x8D, 0x44, 0x24, 0x0C, 0x50, 0x68, 0, 0, 0, 0, 0xB8, 0, 0, 0, 0, 0xFF, 0xD0, 0x83, 0xC4, 0x10, 0xC2, 0, 0};
    u32 o = ord, f = (u32)(uintptr_t)hle_dispatch;
    memcpy(code + 8, &o, 4);
    memcpy(code + 13, &f, 4);
    u16 n = (u16)argbytes;
    memcpy(code + 23, &n, 2);
    memcpy(p, code, sizeof code);
    used += 32;
    return (u32)(uintptr_t)p;
}

static void patch_kernel_imports(void) {
    stubs = mmap(NULL, 0x10000, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    u32 *t = (u32 *)(uintptr_t)xbe.kthunks;
    int n = 0;
    for (; t[n]; n++) {
        int ord = t[n] & 0x7FFFFFFF;
        const KExport *e = NULL;
        for (int i = 0; i < KEXPORT_COUNT; i++) if (kexports[i].ord == ord) e = &kexports[i];
        if (!e) { rt_log("import of unknown kernel ordinal %d", ord); t[n] = make_stub(ord, 0); continue; }
        if (e->kind == K_DATA) {
            u32 a = hle_data_export(ord);
            if (!a) rt_log("data export %s has no value yet", e->name);
            t[n] = a;
        } else {
            /* fastcall: the first 8 bytes of arguments come in ecx/edx, not on the stack */
            int stack = e->kind == K_CDECL ? 0 : e->kind == K_FAST ? (e->argbytes > 8 ? e->argbytes - 8 : 0) : e->argbytes;
            t[n] = make_stub(ord, stack);
        }
    }
    rt_log("%d kernel imports connected", n);
}

/* ------------------------------------------------------------------ loading the XBE */
static u32 rd32(const u8 *b, u32 o) { u32 v; memcpy(&v, b + o, 4); return v; }

static void load_xbe(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "cannot open %s\n", path); exit(2); }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    u8 *b = malloc(size);
    if (fread(b, 1, size, f) != (size_t)size) { fprintf(stderr, "cannot read %s\n", path); exit(2); }
    fclose(f);
    if (memcmp(b, "XBEH", 4)) { fprintf(stderr, "%s is not an XBE\n", path); exit(2); }
    xbe.base = rd32(b, 0x104);
    xbe.header_size = rd32(b, 0x108);
    xbe.image_size = rd32(b, 0x10C);
    {   /* the Direct3D library's build, from the library version table (name[8], major, minor, build, flags) */
        u32 nl = rd32(b, 0x160), la = rd32(b, 0x164) - rd32(b, 0x104);
        for (u32 i = 0; i < nl && i < 64 && la + i * 16 + 16 <= (u32)size; i++)
            if (!memcmp(b + la + i * 16, "D3D8\0", 5)) xbe.d3d_build = *(const u16 *)(b + la + i * 16 + 12);
        if (xbe.d3d_build) rt_log("Direct3D library build %u", xbe.d3d_build);
    }
    u32 cert = rd32(b, 0x118) - xbe.base;
    xbe.nsections = rd32(b, 0x11C);
    u32 sh = rd32(b, 0x120) - xbe.base;
    u32 e = rd32(b, 0x128);
    /* the entry point and thunk table are XOR-scrambled with a retail or a debug constant */
    u32 er = e ^ 0xA8FC57ABu, ed = e ^ 0x94859D4Bu;
    int retail = er >= xbe.base && er < xbe.base + xbe.image_size;
    xbe.entry = retail ? er : ed;
    xbe.kthunks = rd32(b, 0x158) ^ (retail ? 0x5B6D40B6u : 0xEFB1F152u);
    xbe.tls_dir = rd32(b, 0x12C);
    xbe.stack_size = rd32(b, 0x130);
    xbe.title_id = rd32(b, cert + 8);
    for (int i = 0; i < 40 && i < 63; i++) {
        u16 c;
        memcpy(&c, b + cert + 12 + i * 2, 2);
        if (!c) break;
        xbe.title[i] = c < 128 ? (char)c : '?';
    }
    /* the whole image, at its own address */
    u32 span = (xbe.image_size + 0xFFF) & ~0xFFFu;
    void *m = mmap((void *)(uintptr_t)xbe.base, span, PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (m == MAP_FAILED || (u32)(uintptr_t)m != xbe.base) {
        fprintf(stderr, "cannot map the game at 0x%08X: %s\n", xbe.base, strerror(errno));
        exit(3);
    }
    memcpy(m, b, xbe.header_size < (u32)size ? xbe.header_size : (u32)size);
    for (int i = 0; i < xbe.nsections && i < 64; i++) {
        const u8 *s = b + sh + i * 56;
        xbe.sec[i].flags = rd32(s, 0);
        xbe.sec[i].va = rd32(s, 4);
        xbe.sec[i].vsize = rd32(s, 8);
        xbe.sec[i].raw = rd32(s, 12);
        xbe.sec[i].rsize = rd32(s, 16);
        u32 nv = rd32(s, 20) - xbe.base;
        snprintf(xbe.sec[i].name, sizeof xbe.sec[i].name, "%s", nv < (u32)size ? (const char *)b + nv : "?");
        u32 n = xbe.sec[i].rsize < xbe.sec[i].vsize ? xbe.sec[i].rsize : xbe.sec[i].vsize;
        if (xbe.sec[i].raw + n <= (u32)size) memcpy((void *)(uintptr_t)xbe.sec[i].va, b + xbe.sec[i].raw, n);
        xbe.sec[i].loaded = 1;
    }
    free(b);
    rt_log("loaded %s (%08X): %d sections at 0x%08X, entry 0x%08X, %s", xbe.title, xbe.title_id, xbe.nsections, xbe.base, xbe.entry,
           retail ? "retail" : "debug");
}

/* the Xbox's hardware register windows, as plain memory for now: GPU (NV2A) at 0xFD000000, audio
 * (APU) at 0xFE800000, AC97 at 0xFEC00000, USB at 0xFED00000 */
static void map_hardware(void) {
    struct { u32 a, n; const char *what; } w[] = {
        {0xFD000000u, 0x01000000u, "GPU registers"}, {0xFE800000u, 0x00080000u, "audio processor"},
        {0xFEC00000u, 0x00001000u, "AC97"}, {0xFED00000u, 0x00002000u, "USB"},
        {0xFEF00000u, 0x00001000u, "network"},
    };
    for (unsigned i = 0; i < sizeof w / sizeof w[0]; i++) {
        void *m;
        if (i <= 3) {
            /* the GPU's and AC97's registers: the game's view (some pages trapped) and our own untrapped view */
            int fd = memfd_create(w[i].what, 0);
            if (fd < 0 || ftruncate(fd, w[i].n)) { rt_log("could not make the %s", w[i].what); continue; }
            m = mmap((void *)(uintptr_t)w[i].a, w[i].n, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED_NOREPLACE, fd, 0);
            void *al = mmap(NULL, w[i].n, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (al != MAP_FAILED) { if (i == 0) gpu = (volatile u32 *)al; else if (i == 1) apu = (volatile u32 *)al; else if (i == 2) ac97 = (volatile u8 *)al; else usbr = (volatile u32 *)al; }
        } else
            m = mmap((void *)(uintptr_t)w[i].a, w[i].n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        if (m == MAP_FAILED || m != (void *)(uintptr_t)w[i].a) rt_log("could not map the %s window at 0x%08X", w[i].what, w[i].a);
        else mapped_ok[i] = 1;
    }
}

static void *game_main(void *arg) {
    (void)arg;
    KThreadInfo *t = calloc(1, sizeof *t);
    pthread_attr_t a;
    void *stk;
    size_t sz;
    pthread_getattr_np(pthread_self(), &a);
    pthread_attr_getstack(&a, &stk, &sz);
    thread_setup_current(t, (u32)(uintptr_t)stk + sz, sz);
    game_thread_up = 1;

    rt_log("calling the game's entry point 0x%08X", xbe.entry);
    cpu_take();
    ((void (*)(void))(uintptr_t)xbe.entry)();
    cpu_give();
    /* the start-up code has handed over to the game's own threads: this one is done */
    rt_log("the start-up thread finished");
    thread_leaving();
    kernel_thread_exited(t->kthread);
    return NULL;
}

/* a quick reboot (HalReturnToFirmware with a launch page): start this program again with the page,
 * the way the console reboots into the title; at most 3 times in a row */
static char **saved_argv;
void rt_reboot(const void *launch_page) {
    int n = getenv("XBOX_RT_REBOOTS") ? atoi(getenv("XBOX_RT_REBOOTS")) : 0;
    if (n >= 3) { finish("exited", "the game kept rebooting itself"); return; }
    char path[600];
    snprintf(path, sizeof path, "%s/.launch-page", *saved_argv[0] ? (saves_dir && *saves_dir ? saves_dir : "/tmp") : "/tmp");
    FILE *f = fopen(path, "wb");
    if (!f) { finish("exited", "the game asked to reboot"); return; }
    fwrite(launch_page, 1, 4096, f);
    fclose(f);
    char v[32];
    snprintf(v, sizeof v, "%d", n + 1);
    setenv("XBOX_RT_REBOOTS", v, 1);
    setenv("XBOX_RT_LAUNCH", path, 1);
    snprintf(v, sizeof v, "%.3f", now_s());
    setenv("XBOX_RT_SPENT", v, 1);
    rt_log("rebooting into the game (reboot %d)", n + 1);
    fflush(NULL);
    execv("/proc/self/exe", saved_argv);
    finish("exited", "the game asked to reboot (could not restart)");
}

int main(int argc, char **argv) {
    const char *xbe_path = NULL, *log_path = NULL;
    saved_argv = argv;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    if (getenv("XBOX_RT_SPENT")) {
        double sp = atof(getenv("XBOX_RT_SPENT"));
        t0.tv_sec -= (time_t)sp;
    }
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--xbe") && i + 1 < argc) xbe_path = argv[++i];
        else if (!strcmp(argv[i], "--studio-session")) studio_session = 1;
        else if (!strcmp(argv[i], "--game") && i + 1 < argc) game_path = argv[++i];
        else if (!strcmp(argv[i], "--seconds") && i + 1 < argc) seconds_limit = atof(argv[++i]);
        else if (!strcmp(argv[i], "--report") && i + 1 < argc) report_path = argv[++i];
        else if (!strcmp(argv[i], "--log") && i + 1 < argc) log_path = argv[++i];
        else if (!strcmp(argv[i], "--saves") && i + 1 < argc) saves_dir = argv[++i];
        else if (!strcmp(argv[i], "--frame") && i + 1 < argc) frame_path = argv[++i];
        else if (!strcmp(argv[i], "--live") && i + 1 < argc) live_path = argv[++i];
        else if (!strcmp(argv[i], "--input") && i + 1 < argc) input_path = argv[++i];
    }
    if (!xbe_path) {
        fprintf(stderr, "usage: xbox-runtime --xbe default.xbe --game <folder|iso> [--seconds N] [--report out.json] [--log file] [--saves dir]\n");
        return 2;
    }
    if (log_path) logf = fopen(log_path, getenv("XBOX_RT_REBOOTS") ? "a" : "w");
    struct sigaction sa = {0};
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO;
    static u8 altstack[65536];
    stack_t ss = {.ss_sp = altstack, .ss_size = sizeof altstack};
    sigaltstack(&ss, NULL);
    sa.sa_flags |= SA_ONSTACK;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    struct sigaction sp = {0};
    sp.sa_sigaction = on_sample;
    sp.sa_flags = SA_SIGINFO | SA_RESTART;
    sigaction(SIGUSR1, &sp, NULL);
    struct sigaction sl = {0};
    sl.sa_sigaction = on_slice;
    sl.sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK;
    sigaction(SIGUSR2, &sl, NULL);
    struct sigaction st = {0};
    st.sa_sigaction = on_trap;
    st.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGTRAP, &st, NULL);

    load_xbe(xbe_path);
    probes_arm();
    map_hardware();
    kernel_init();
    if (*game_path && !disc_open(game_path)) rt_log("could not open the game's disc %s", game_path);
    patch_kernel_imports();

    pthread_t w;
    pthread_create(&w, NULL, watchdog, NULL);
    if (gpu) pthread_create(&w, NULL, gpu_thread, NULL);
    if (apu) { pthread_t at; pthread_create(&at, NULL, apu_thread, NULL); }
    if (usbr) { pthread_t ut; pthread_create(&ut, NULL, usb_thread, NULL); }
    mmio_protect(1);
    pthread_attr_t a;
    pthread_attr_init(&a);
    u32 ss_size = xbe.stack_size > (1u << 20) ? xbe.stack_size : (1u << 20);
    pthread_attr_setstacksize(&a, ss_size * 2 + (8u << 20));
    pthread_attr_setguardsize(&a, 1 << 20);
    pthread_create(&game_thread, &a, game_main, NULL);
    for (;;) pause();
}

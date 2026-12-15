/* Our Xbox kernel: the xboxkrnl.exe functions a game imports, written for Xbox Studio from the
 * documented NT/Xbox interfaces. Every function is registered by name; one the game calls that is not
 * here yet is logged once and returns 0 (STATUS_SUCCESS), so the report shows what to write next.
 * The kernel's key exports (XboxEEPROMKey, XboxHDKey, …) are all zeros: no console keys here. */
#define _GNU_SOURCE
#include "xbox.h"
#include "kernel_table.h"
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define P(x) ((void *)(uintptr_t)(x))
#define A(x) ((u32)(uintptr_t)(x))
#define U32(a) (*(volatile u32 *)P(a))
#define I32(a) (*(volatile i32 *)P(a))

typedef u64 (*Handler)(u32 *a);
static Handler handlers[KORD_MAX];
static int kinds[KORD_MAX];
static pthread_mutex_t big = PTHREAD_MUTEX_INITIALIZER;   /* dispatcher objects, handles */
static u32 launch_page_ptr;
static __thread u32 game_ebp;

static struct timespec boot;
u32 tick_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (u32)((t.tv_sec - boot.tv_sec) * 1000 + (t.tv_nsec - boot.tv_nsec) / 1000000);
}
static u64 since_boot_100ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    /* the nanoseconds part can be below boot's: take the difference signed, in one go */
    return (u64)(((i64)(t.tv_sec - boot.tv_sec) * 1000000000ll + (t.tv_nsec - boot.tv_nsec)) / 100);
}
#define PERF_FREQ 733333333ull
u64 perf_counter(void) { return since_boot_100ns() * (PERF_FREQ / 1000000) / 10; }
static u64 system_time(void) {   /* 100 ns units since 1601 */
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return (u64)t.tv_sec * 10000000ull + t.tv_nsec / 100 + 116444736000000000ull;
}

/* ------------------------------------------------------------------ guest memory */
/* 0x08000000–0x6FFF0000: the game's virtual memory; 0x70000000–0x7FFF0000: small kernel objects
 * (processor blocks, events, TLS); 0x80000000–0x84000000: contiguous ("physical") memory, which the
 * GPU sees at physical address = address - 0x80000000 */
static u32 vm_next = 0x08000000u, small_next = 0x70000000u, small_end = 0x70000000u;
#define CONTIG_BASE 0x80000000u
#define CONTIG_END  0x84000000u
static struct { u32 addr, size; } csizes[4096];
static int ncsizes;

/* physical memory, by 4 KB page. The bottom 0x60000 is the kernel's (games ask for memory from
 * 0x61000 up by exact address: Halo); the top 20 KB is the GPU's instance memory. Allocations
 * without an address range come from the top down, which leaves the low memory to games that
 * ask for it. Called with `big` held. */
#define PPAGES ((CONTIG_END - CONTIG_BASE) >> 12)
static u8 ppage[PPAGES];
static void phys_init(void) {
    /* the first 64 KB stay the system's. The console's kernel sits above that (0x10000 on) but gives
     * its start-up code back after boot, so games find a few free pages low down: Halo leaves
     * 0x0-0x60FFF to the system and later takes its handle tables (4 KB, below 16 MB) from there */
    for (u32 i = 0; i < 0x10; i++) ppage[i] = 1;
    for (u32 i = PPAGES - 5; i < PPAGES; i++) ppage[i] = 1;
    /* the game's own image lives in the console's memory too (here it sits at its own address
     * instead). XR_IMAGE_PAGES=1 takes its pages from the top, as a stricter model of the console's
     * memory; off by default, as it leaves some games (Black) less than they get on the console */
    u32 img = getenv("XR_IMAGE_PAGES") ? (xbe.image_size + 0xFFF) >> 12 : 0;
    for (u32 i = PPAGES - 5 - img; i < PPAGES - 5; i++) ppage[i] = 1;
}
static int phys_free_run(u32 p, u32 np) {
    for (u32 i = 0; i < np; i++) if (ppage[p + i]) return 0;
    return 1;
}
static u32 phys_alloc(u32 size, u32 lo, u32 hi, u32 align) {
    static int ready;
    if (!ready) { phys_init(); ready = 1; }
    u32 np = (size + 0xFFF) >> 12, ap = align > 0x1000 ? align >> 12 : 1;
    if (!np) np = 1;
    if (hi >= CONTIG_END - CONTIG_BASE) hi = CONTIG_END - CONTIG_BASE - 1;
    u32 first = ((lo >> 12) + ap - 1) / ap * ap, last = (hi + 1) >> 12;   /* pages [first, last) */
    if (last < np || first + np > last) return 0;
    int ranged = lo != 0 || hi < CONTIG_END - CONTIG_BASE - 0x6000;
    if (ranged) {
        for (u32 p = first; p + np <= last; p += ap)
            if (phys_free_run(p, np)) { memset(ppage + p, 1, np); return CONTIG_BASE + (p << 12); }
    } else {
        for (u32 p = (last - np) / ap * ap; p + 1 > first && p < last; p -= ap) {
            if (phys_free_run(p, np)) { memset(ppage + p, 1, np); return CONTIG_BASE + (p << 12); }
            if (p < ap) break;
        }
    }
    return 0;
}
static void phys_free(u32 addr) {
    for (int i = 0; i < ncsizes; i++)
        if (csizes[i].addr == addr) {
            u32 p = (addr - CONTIG_BASE) >> 12, np = (csizes[i].size + 0xFFF) >> 12;
            if (!np) np = 1;
            memset(ppage + p, 0, np);
            csizes[i] = csizes[--ncsizes];
            return;
        }
}
/* contiguous memory in a physical range, zeroed */
static u32 contig_alloc(u32 size, u32 lo, u32 hi, u32 align) {
    pthread_mutex_lock(&big);
    u32 r = phys_alloc(size, lo, hi, align);
    if (r && ncsizes < 4096) { csizes[ncsizes].addr = r; csizes[ncsizes].size = size; ncsizes++; }
    pthread_mutex_unlock(&big);
    if (r) memset(P(r), 0, size);
    return r;
}

/* ---- virtual memory backed by physical pages, as on the console: committed pages of the game's
 * virtual memory and of the kernel pool are pages of the one 64 MB memory (the memfd behind
 * 0x80000000 and 0xF0000000), so MmGetPhysicalAddress gives the GPU and the APU real addresses.
 * vpt[] holds physical page + 1 for each virtual page from 0x08000000 up. Called with `big` held. */
static int ram_fd = -1;
#define VPT_BASE 0x08000000u
#define VPT_END  0x80000000u
static u16 vpt[(VPT_END - VPT_BASE) >> 12];
static u32 backed_pages, backing_failed;
/* Memory that could not be placed at its physical address still works where a game treats its
 * virtual address as physical: the same pages also appear at 0x80000000+va and 0xF0000000+va (free
 * address space here, below the device registers at 0xFD000000) */
#define ALIAS_END 0x0D000000u
static int back_run(u32 va, u32 np, u32 pp) {
    void *m = mmap(P(va), np << 12, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_SHARED | MAP_FIXED, ram_fd, (off_t)pp << 12);
    if (m == MAP_FAILED) return 0;
    if (va + (np << 12) <= ALIAS_END) {
        mmap(P(0x80000000u + va), np << 12, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED_NOREPLACE, ram_fd, (off_t)pp << 12);
        mmap(P(0xF0000000u + va), np << 12, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED_NOREPLACE, ram_fd, (off_t)pp << 12);
    }
    memset(P(va), 0, np << 12);
    for (u32 i = 0; i < np; i++) vpt[((va - VPT_BASE) >> 12) + i] = (u16)(pp + i + 1);
    backed_pages += np;
    return 1;
}
/* Past the console's 64 MB: overflow pages from a second memory of the same size, mapped at the
 * virtual address and its aliases like the rest, so the GPU still finds them. The console's games fit
 * in 64 MB; here some don't quite (Black's second movie), as our kernel and libraries' use of memory
 * differs. Contiguous (physical) allocations never use these. XR_STRICT_MEMORY=1 turns this off. */
#define OPAGES 16384
static int over_fd = -1;
static u8 opage[OPAGES];
static u16 ovpt[(VPT_END - VPT_BASE) >> 12];
static u32 over_pages;
static int over_back(u32 p) {
    if (getenv("XR_STRICT_MEMORY")) return 0;
    if (over_fd < 0) {
        over_fd = memfd_create("xbox-overflow", 0);
        if (over_fd < 0 || ftruncate(over_fd, (off_t)OPAGES << 12)) { over_fd = -1; return 0; }
    }
    u32 q = 0;
    while (q < OPAGES && opage[q]) q++;
    if (q == OPAGES) return 0;
    u32 va = p << 12;
    if (mmap(P(va), 0x1000, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_SHARED | MAP_FIXED, over_fd, (off_t)q << 12) == MAP_FAILED) return 0;
    if (va + 0x1000 <= ALIAS_END) {
        mmap(P(0x80000000u + va), 0x1000, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED_NOREPLACE, over_fd, (off_t)q << 12);
        mmap(P(0xF0000000u + va), 0x1000, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED_NOREPLACE, over_fd, (off_t)q << 12);
    }
    memset(P(va), 0, 0x1000);
    opage[q] = 1;
    ovpt[p - (VPT_BASE >> 12)] = (u16)(q + 1);
    if (!over_pages++) rt_log("memory: the console's 64 MB are full; more virtual memory comes from overflow pages");
    return 1;
}
static int back(u32 va, u32 size) {
    if (ram_fd < 0 || va < VPT_BASE || va + size > VPT_END || !size) return 1;
    u32 first = va >> 12, last = (va + size + 0xFFF) >> 12;
    for (u32 p = first; p < last; ) {
        if (vpt[p - (VPT_BASE >> 12)] || ovpt[p - (VPT_BASE >> 12)]) { p++; continue; }
        u32 n = 0;                      /* the run of pages not backed yet */
        while (p + n < last && !vpt[p + n - (VPT_BASE >> 12)] && !ovpt[p + n - (VPT_BASE >> 12)]) n++;
        u32 r = phys_alloc(n << 12, 0, 0xFFFFFFFFu, 0x1000);
        if (r) { back_run(p << 12, n, (r - CONTIG_BASE) >> 12); p += n; continue; }
        for (; n; n--, p++) {           /* no run that long: page by page */
            u32 q = phys_alloc(0x1000, 0, 0xFFFFFFFFu, 0x1000);
            if (!q) {   /* physical memory is full */
                if (over_back(p)) continue;
                if (backing_failed++ < 4) rt_log("out of physical memory backing %08X", p << 12);
                return 0;
            }
            back_run(p << 12, 1, (q - CONTIG_BASE) >> 12);
        }
    }
    return 1;
}
static void unback(u32 va, u32 size, int release) {
    if (ram_fd < 0 || va < VPT_BASE || va + size > VPT_END) return;
    for (u32 p = va >> 12; p < (va + size + 0xFFF) >> 12; p++) {
        u16 *o = &ovpt[p - (VPT_BASE >> 12)];
        if (*o) { opage[*o - 1] = 0; *o = 0; over_pages--; }
        u16 *e = &vpt[p - (VPT_BASE >> 12)];
        if (!*e) continue;
        ppage[*e - 1] = 0;
        *e = 0;
        backed_pages--;
    }
    if (va + size <= ALIAS_END) {
        munmap(P(0x80000000u + va), (size + 0xFFF) & ~0xFFFu);
        munmap(P(0xF0000000u + va), (size + 0xFFF) & ~0xFFFu);
    }
    if (release) munmap(P(va), (size + 0xFFF) & ~0xFFFu);
    else mmap(P(va), (size + 0xFFF) & ~0xFFFu, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
}
static u32 virt_to_phys(u32 va) {
    if (va >= CONTIG_BASE && va < CONTIG_END) return va - CONTIG_BASE;
    if (va >= 0xF0000000u && va < 0xF0000000u + (CONTIG_END - CONTIG_BASE)) return va - 0xF0000000u;
    if (va >= VPT_BASE && va < VPT_END && vpt[(va - VPT_BASE) >> 12]) return ((u32)(vpt[(va - VPT_BASE) >> 12] - 1) << 12) | (va & 0xFFF);
    return va;
}
/* Committed allocations are placed where their virtual address equals their physical address when
 * that is free (top-down physical pages, below 64 MB, clear of the XBE image): games treat such
 * memory as physical (Black registers heap memory as a texture), and so it is: P(a) == the GPU's a,
 * and 0x80000000+a / 0xF0000000+a are the same bytes. */
static u32 identity_alloc(u32 size) {
    size = (size + 0xFFF) & ~0xFFFu;
    u32 r = phys_alloc(size, 0, 0xFFFFFFFFu, 0x10000);
    if (!r) return 0;
    u32 pa = r - CONTIG_BASE;
    if (pa < xbe.base + xbe.image_size + 0x10000 ||
        mmap(P(pa), size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_SHARED | MAP_FIXED_NOREPLACE, ram_fd, pa) != P(pa)) {
        memset(ppage + (pa >> 12), 0, size >> 12);
        return 0;
    }
    memset(P(pa), 0, size);
    return pa;
}
/* the game's virtual allocations, for NtFreeVirtualMemory (size 0 = the whole allocation) */
static struct { u32 base, size; } vregions[8192];
static int nvregions;
static void vregion_add(u32 base, u32 size) {
    for (int i = 0; i < nvregions; i++) if (vregions[i].base == base) { if (size > vregions[i].size) vregions[i].size = size; return; }
    if (nvregions < 8192) { vregions[nvregions].base = base; vregions[nvregions].size = size; nvregions++; }
}

static u32 map_at(u32 want, u32 size) {
    void *m = mmap(P(want), size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (m == MAP_FAILED) return 0;
    if (A(m) != want) { munmap(m, size); return 0; }
    return want;
}

void *guest_alloc(u32 size, u32 align, int contiguous) {
    pthread_mutex_lock(&big);
    if (align < 16) align = 16;
    u32 r = 0;
    if (contiguous) {
        pthread_mutex_unlock(&big);
        return P(contig_alloc(size, 0, 0xFFFFFFFFu, align));
    } else {
        u32 a = (small_next + align - 1) & ~(align - 1);
        if (a + size > small_end) {
            u32 chunk = ((size + align + 0xFFFF) & ~0xFFFFu);   /* the pool grows 64 KB at a time */
            if (!map_at(small_end, chunk)) { pthread_mutex_unlock(&big); return NULL; }
            back(small_end, chunk);     /* pool memory: ordinary memory if physical memory is full */
            if (small_next == small_end) a = (small_end + align - 1) & ~(align - 1);
            small_end += chunk;
        }
        r = a;
        small_next = a + size;
    }
    pthread_mutex_unlock(&big);
    if (r) memset(P(r), 0, size);
    return P(r);
}
void guest_free(u32 addr) { (void)addr; }

static u32 vm_alloc(u32 size) {
    size = (size + 0xFFFF) & ~0xFFFFu;
    pthread_mutex_lock(&big);
    u32 r = 0;
    while (vm_next + size <= 0x6FFF0000u) {
        if (map_at(vm_next, size)) { r = vm_next; vm_next += size; break; }
        vm_next += 0x10000;
    }
    pthread_mutex_unlock(&big);
    return r;
}

/* ------------------------------------------------------------------ handles */
enum { H_NONE, H_FILE, H_EVENT, H_THREAD, H_SEM, H_MUTANT, H_TIMER, H_LINK, H_OTHER };
typedef struct { int type; void *host; u32 obj; char link[160]; i64 pos; int async; } Handle;
#define NH 4096
static Handle ht[NH];

static u32 h_new(int type, void *host, u32 obj) {
    pthread_mutex_lock(&big);
    for (int i = 1; i < NH; i++)
        if (!ht[i].type) {
            ht[i].type = type; ht[i].host = host; ht[i].obj = obj; ht[i].link[0] = 0; ht[i].pos = 0; ht[i].async = 0;
            pthread_mutex_unlock(&big);
            return 0x1000u + (u32)i * 4;
        }
    pthread_mutex_unlock(&big);
    return 0;
}
static Handle *h_get(u32 h) {
    if (h < 0x1000u || (h & 3)) return NULL;
    u32 i = (h - 0x1000u) / 4;
    return i < NH && ht[i].type ? &ht[i] : NULL;
}

/* ------------------------------------------------------------------ dispatcher objects */
/* DISPATCHER_HEADER: Type (u8 at 0), Size (u8 at 2), SignalState (i32 at 4), WaitListHead (8) */
enum { D_NOTIFY_EVENT = 0, D_SYNC_EVENT = 1, D_MUTANT = 2, D_SEMAPHORE = 5, D_THREAD = 6, D_NOTIFY_TIMER = 8, D_SYNC_TIMER = 9 };
static pthread_cond_t wake = PTHREAD_COND_INITIALIZER;

static void obj_init(u32 o, int type, i32 state, int size) {
    *(u8 *)P(o) = (u8)type;
    *(u8 *)P(o + 2) = (u8)(size / 4);
    I32(o + 4) = state;
    U32(o + 8) = o + 8;
    U32(o + 12) = o + 8;
}

static int obj_signaled(u32 o) {
    u8 t = *(u8 *)P(o);
    if (t == D_MUTANT) {
        u32 owner = U32(o + 0x10);
        return I32(o + 4) > 0 || owner == A(cur_thread->kthread);
    }
    return I32(o + 4) > 0;
}
static void obj_take(u32 o) {   /* a wait was satisfied: what that does to the object */
    u8 t = *(u8 *)P(o);
    if (t == D_SYNC_EVENT || t == D_SYNC_TIMER) I32(o + 4) = 0;
    else if (t == D_SEMAPHORE) I32(o + 4) -= 1;
    else if (t == D_MUTANT) { I32(o + 4) -= 1; U32(o + 0x10) = A(cur_thread->kthread); }
}
static void signal_all(void) { pthread_cond_broadcast(&wake); }
/* a pulsed event (KePulseEvent) wakes the threads waiting on it at that moment and is left not
 * signalled: each pulse counts up the event's number here, and a wait that began before the count
 * went up is satisfied, however late its thread gets to run (call with big held) */
static struct { u32 obj, n; } pulses[512];
static u32 *pulse_slot(u32 o, int make) {
    for (u32 i = (o >> 4) % 512, k = 0; k < 512; k++, i = (i + 1) % 512) {
        if (pulses[i].obj == o) return &pulses[i].n;
        if (!pulses[i].obj) { if (!make) return NULL; pulses[i].obj = o; return &pulses[i].n; }
    }
    return NULL;
}
static u32 pulse_count(u32 o) { u32 *c = pulse_slot(o, 0); return c ? *c : 0; }

/* timeout: NULL = forever; negative = relative 100 ns; positive = absolute system time */
static int deadline_from(u32 ptimeout, struct timespec *dl) {
    if (!ptimeout) return 0;
    i64 t;
    memcpy(&t, P(ptimeout), 8);
    i64 rel = t < 0 ? -t : (i64)(t - (i64)system_time());
    if (rel < 0) rel = 0;
    clock_gettime(CLOCK_REALTIME, dl);
    dl->tv_sec += rel / 10000000;
    dl->tv_nsec += (rel % 10000000) * 100;
    if (dl->tv_nsec >= 1000000000) { dl->tv_sec++; dl->tv_nsec -= 1000000000; }
    return 1;
}

/* ---- user APCs: I/O completion routines and QueueUserAPC. They run when their thread does an
 * alertable wait, which then returns STATUS_USER_APC. */
#define ST_USER_APC 0x000000C0u
static __thread int wait_alertable;
/* call a game routine with three stack arguments; esp is restored after, whatever the routine pops */
static u32 call_guest3(u32 fn, u32 x, u32 y, u32 z) {
    u32 r;
    __asm__ volatile("mov %%esp, %%esi\n\t"
                     "push %4\n\tpush %3\n\tpush %2\n\t"
                     "call *%1\n\t"
                     "mov %%esi, %%esp"
                     : "=a"(r) : "r"(fn), "r"(x), "r"(y), "r"(z) : "esi", "ecx", "edx", "memory", "cc");
    return r;
}
static void queue_apc(KThreadInfo *t, u32 fn, u32 x, u32 y, u32 z) {
    pthread_mutex_lock(&big);
    if (t->napc < (int)(sizeof t->apc / sizeof t->apc[0])) { u32 *q = t->apc[t->napc]; q[0] = fn; q[1] = x; q[2] = y; q[3] = z; t->napc++; }
    else { static int n; if (n++ < 4) rt_log("thread %u: too many APCs waiting, one dropped", t->id); }
    pthread_cond_broadcast(&wake);
    pthread_mutex_unlock(&big);
}
static int apcs_pending(void) { return wait_alertable && cur_thread && cur_thread->napc; }
static void deliver_apcs(void) {
    for (;;) {
        u32 q[4];
        pthread_mutex_lock(&big);
        if (!cur_thread->napc) { pthread_mutex_unlock(&big); return; }
        memcpy(q, cur_thread->apc[0], sizeof q);
        memmove(cur_thread->apc[0], cur_thread->apc[1], sizeof cur_thread->apc[0] * (size_t)(cur_thread->napc - 1));
        cur_thread->napc--;
        pthread_mutex_unlock(&big);
        call_guest3(q[0], q[1], q[2], q[3]);
    }
}

/* wait for one (any=1: any of; any=0: all of) dispatcher objects; returns index, or ST_TIMEOUT */
/* XR_TRACE_EVENT=addr: who sets, clears and pulses that event, and who waits on it */
static int traced_event(u32 o) {
    static long t = -1;
    if (t < 0) t = getenv("XR_TRACE_EVENT") ? strtol(getenv("XR_TRACE_EVENT"), NULL, 16) : 0;
    return t && (u32)t == o;
}
#define TRACE_EVENT(o, what) do { if (traced_event(o)) rt_log("event %08X %s (thread %d, from %08X)", (o), (what), cur_thread ? (int)cur_thread->id : -1, cur_thread ? cur_thread->call_from : 0); } while (0)
static u32 wait_objs_locked(u32 *objs, int n, int any, u32 ptimeout, const u32 *pulsed);
static u32 wait_objs(u32 *objs, int n, int any, u32 ptimeout) {
    if (apcs_pending()) { deliver_apcs(); return ST_USER_APC; }
    /* a satisfied wait does not block: keep the CPU (as the Xbox does) */
    u32 pulsed[64];
    pthread_mutex_lock(&big);
    for (int i = 0; i < n && i < 64; i++) pulsed[i] = objs[i] ? pulse_count(objs[i]) : 0;
    if (any) {
        for (int i = 0; i < n; i++)
            if (objs[i] && obj_signaled(objs[i])) { obj_take(objs[i]); pthread_mutex_unlock(&big); return (u32)i; }
    }
    pthread_mutex_unlock(&big);
    if (ptimeout) { i64 t; memcpy(&t, P(ptimeout), 8); if (t == 0) return wait_objs_locked(objs, n, any, ptimeout, pulsed); }
    if (cur_thread) { for (int i = 0; i < n && i < 4; i++) cur_thread->waiting_on[i] = objs[i]; cur_thread->nwaiting = n; }
    for (int i = 0; i < n; i++) TRACE_EVENT(objs[i], "waited on");
    cpu_give();
    u32 r = wait_objs_locked(objs, n, any, ptimeout, pulsed);
    cpu_take();
    if (cur_thread) cur_thread->nwaiting = 0;
    if (r == ST_USER_APC) deliver_apcs();
    if (r == ST_TIMEOUT && ptimeout && getenv("XR_TRACE_WAIT")) {   /* waits that ran out (50 ms or longer) */
        i64 t; memcpy(&t, P(ptimeout), 8);
        if (t <= -500000) rt_log("wait: timed out after %lld ms on %08X%s (thread %d, from %08X)", (long long)(-t / 10000), objs[0],
                                 n > 1 ? " and others" : "", cur_thread ? cur_thread->id : -1, cur_thread ? cur_thread->call_from : 0);
    }
    return r;
}
static u32 wait_objs_locked(u32 *objs, int n, int any, u32 ptimeout, const u32 *pulsed) {
    struct timespec dl;
    int has = deadline_from(ptimeout, &dl);
    pthread_mutex_lock(&big);
#define READY(i) (obj_signaled(objs[i]) || (i < 64 && pulse_count(objs[i]) != pulsed[i]))
    for (;;) {
        if (any) {
            for (int i = 0; i < n; i++)
                if (objs[i] && READY(i)) { obj_take(objs[i]); pthread_mutex_unlock(&big); return (u32)i; }
        } else {
            int all = 1;
            for (int i = 0; i < n; i++) if (objs[i] && !READY(i)) all = 0;
            if (all) { for (int i = 0; i < n; i++) if (objs[i]) obj_take(objs[i]); pthread_mutex_unlock(&big); return 0; }
        }
        if (quitting) { pthread_mutex_unlock(&big); pthread_exit(NULL); }
        if (apcs_pending()) { pthread_mutex_unlock(&big); return ST_USER_APC; }
        /* objects can also change without our help (the game writes SignalState itself): wake often */
        struct timespec t;
        clock_gettime(CLOCK_REALTIME, &t);
        t.tv_nsec += 2000000;
        if (t.tv_nsec >= 1000000000) { t.tv_sec++; t.tv_nsec -= 1000000000; }
        if (has && (t.tv_sec > dl.tv_sec || (t.tv_sec == dl.tv_sec && t.tv_nsec > dl.tv_nsec))) t = dl;
        int r = pthread_cond_timedwait(&wake, &big, &t);
        if (has && r == ETIMEDOUT) {
            struct timespec n2;
            clock_gettime(CLOCK_REALTIME, &n2);
            if (n2.tv_sec > dl.tv_sec || (n2.tv_sec == dl.tv_sec && n2.tv_nsec >= dl.tv_nsec)) { pthread_mutex_unlock(&big); return ST_TIMEOUT; }
        }
    }
}

static u32 handle_obj(u32 h) {
    Handle *x = h_get(h);
    if (!x) return 0;
    return x->obj;
}

/* ------------------------------------------------------------------ strings */
typedef struct { u16 len, max; u32 buf; } AStr;
static void astr(u32 p, char *out, int outsz) {
    out[0] = 0;
    if (!p) return;
    AStr s;
    memcpy(&s, P(p), sizeof s);
    int n = s.len < outsz - 1 ? s.len : outsz - 1;
    if (s.buf) memcpy(out, P(s.buf), n);
    out[n] = 0;
}
/* OBJECT_ATTRIBUTES: RootDirectory, ObjectName (ANSI_STRING*), Attributes */
static void obj_name(u32 oa, char *out, int outsz) {
    out[0] = 0;
    if (!oa) return;
    char name[400];
    astr(U32(oa + 4), name, sizeof name);
    u32 root = U32(oa);
    Handle *r = root ? h_get(root) : NULL;
    if (r && r->type == H_FILE && r->link[0]) snprintf(out, outsz, "%s\\%s", r->link, name);
    else snprintf(out, outsz, "%s", name);
}
static void iosb(u32 p, u32 status, u32 info) { if (p) { U32(p) = status; U32(p + 4) = info; } }

/* ------------------------------------------------------------------ the functions */
#define K(name) static u64 k_##name(u32 *a)
#define UNUSED (void)a

/* --- debug output */
static u64 k_DbgPrint(u32 *a) {
    char b[1024];
    vsnprintf(b, sizeof b, (const char *)P(a[0]), (va_list)(void *)&a[1]);
    size_t n = strlen(b);
    while (n && (b[n - 1] == '\n' || b[n - 1] == '\r')) b[--n] = 0;
    rt_log("game says: %s", b);
    return 0;
}
static u64 k_RtlSprintf(u32 *a) { return (u32)vsprintf((char *)P(a[0]), (const char *)P(a[1]), (va_list)(void *)&a[2]); }
static u64 k_RtlSnprintf(u32 *a) { return (u32)vsnprintf((char *)P(a[0]), a[1], (const char *)P(a[2]), (va_list)(void *)&a[3]); }
static u64 k_RtlVsprintf(u32 *a) { return (u32)vsprintf((char *)P(a[0]), (const char *)P(a[1]), (va_list)P(a[2])); }
static u64 k_RtlVsnprintf(u32 *a) { return (u32)vsnprintf((char *)P(a[0]), a[1], (const char *)P(a[2]), (va_list)P(a[3])); }
/* the game's call chain, following its frame pointers (for logs) */
static const char *game_calls(u32 *a) {
    static __thread char bt[400];
    int n = 0;
    bt[0] = 0;
    u32 fp = game_ebp;
    /* the caller may not keep a frame: start from the first return address above its arguments */
    for (int i = 1; i < 64; i++) {
        u32 v = a[i];
        if (v >= xbe.base + 0x1000 && v < xbe.base + xbe.image_size && U32(A(&a[i]) - 4) > A(&a[i])) {
            n += snprintf(bt + n, sizeof bt - n, " %08X", v);
            fp = A(&a[i]) - 4;
            fp = U32(fp);
            break;
        }
    }
    for (int k = 0; k < 12 && fp >= 0x10000 && fp < 0xC0000000u && !(fp & 3); k++) {
        u32 ret = U32(fp + 4);
        if (ret < xbe.base || ret >= xbe.base + xbe.image_size) break;
        n += snprintf(bt + n, sizeof bt - n, " %08X", ret);
        u32 next = U32(fp);
        if (next <= fp) break;
        fp = next;
    }
    return bt;
}
K(DbgBreakPoint) { UNUSED; rt_log("game hit a debug breakpoint"); return 0; }
K(KeBugCheck) { char d[64]; snprintf(d, sizeof d, "the game stopped the system (bug check 0x%08X)", a[0]); finish("crashed", d); return 0; }
K(KeBugCheckEx) { return k_KeBugCheck(a); }
K(HalReturnToFirmware) {
    rt_log("HalReturnToFirmware(%u) called from 0x%08X", a[0], a[-1]);
    rt_log("calls:%s", game_calls(a));
    if (a[0] == 2 && launch_page_ptr && U32(launch_page_ptr) != 0xFFFFFFFFu) rt_reboot(P(launch_page_ptr)); char d[80]; snprintf(d, sizeof d, "the game asked to %s", a[0] == 2 ? "reboot" : a[0] == 1 ? "restart" : "return to the dashboard"); finish("exited", d); return 0; }
K(RtlRaiseException) { char d[96]; snprintf(d, sizeof d, "the game raised exception 0x%08X at 0x%08X", U32(a[0]), U32(a[0] + 12)); finish("crashed", d); return 0; }

/* --- time */
K(KeQueryPerformanceCounter) { UNUSED; return perf_counter(); }
K(KeQueryPerformanceFrequency) { UNUSED; return PERF_FREQ; }
K(KeQuerySystemTime) { u64 t = system_time(); memcpy(P(a[0]), &t, 8); return 0; }
K(NtQuerySystemTime) { u64 t = system_time(); memcpy(P(a[0]), &t, 8); return ST_OK; }
K(KeQueryInterruptTime) { UNUSED; return since_boot_100ns(); }
K(KeDelayExecutionThread) {
    if ((a[1] & 1) && cur_thread && cur_thread->napc) { wait_alertable = 1; deliver_apcs(); wait_alertable = 0; return ST_USER_APC; }
    i64 t;
    memcpy(&t, P(a[2]), 8);
    i64 rel = t < 0 ? -t : (i64)(t - (i64)system_time());
    cpu_give();
    if (rel > 0) { struct timespec s = {rel / 10000000, (rel % 10000000) * 100}; nanosleep(&s, NULL); }
    else sched_yield();
    cpu_take();
    if (quitting) pthread_exit(NULL);
    return ST_OK;
}
K(KeStallExecutionProcessor) { usleep(a[0]); return 0; }
/* the file system cache's size in pages: we have none of our own (the host caches files), so the
 * size is only remembered for FscGetCacheSize */
static u32 fsc_pages = 16;
K(FscSetCacheSize) { fsc_pages = a[0]; return 0; }
K(FscGetCacheSize) { (void)a; return fsc_pages; }
K(NtYieldExecution) { UNUSED; cpu_give(); sched_yield(); cpu_take(); return ST_OK; }
K(KeTickCountUpdate) { UNUSED; return 0; }

/* --- irql (one processor; levels only matter to the game's own checks) */
K(KeGetCurrentIrql) { UNUSED; return *(u8 *)(cur_thread->kpcr + 0x24); }
static u64 raise_to(u8 lvl) { u8 old = *(u8 *)(cur_thread->kpcr + 0x24); *(u8 *)(cur_thread->kpcr + 0x24) = lvl; return old; }
K(KeRaiseIrqlToDpcLevel) { UNUSED; return raise_to(2); }
K(KeRaiseIrqlToSynchLevel) { UNUSED; return raise_to(0x1C); }
K(KfRaiseIrql) { return raise_to((u8)a[0]); }
K(KfLowerIrql) { *(u8 *)(cur_thread->kpcr + 0x24) = (u8)a[0]; return 0; }
K(KeGetCurrentThread) { UNUSED; return A(cur_thread->kthread); }

/* --- memory */
/* pool blocks carry a 16-byte header with their size: drivers ask for it (ExQueryPoolBlockSize) and
 * then use the whole block */
static u32 pool_alloc(u32 size) {
    u8 *p = guest_alloc(size + 16, 16, 0);
    if (!p) return 0;
    *(u32 *)p = size;
    *(u32 *)(p + 4) = 0x6C6F6F50;           /* "Pool" */
    return A(p) + 16;
}
K(ExAllocatePool) { return pool_alloc(a[0]); }
K(ExAllocatePoolWithTag) { return pool_alloc(a[0]); }
K(ExFreePool) { UNUSED; return 0; }
K(ExQueryPoolBlockSize) {
    if (a[0] >= 0x70000010u && a[0] < small_end && U32(a[0] - 12) == 0x6C6F6F50) return U32(a[0] - 16);
    return 0x10;
}
K(MmAllocateContiguousMemory) { return contig_alloc(a[0], 0, 0xFFFFFFFFu, 0x1000); }
/* MmAllocateContiguousMemoryEx(Size, LowestAcceptable, HighestAcceptable, Alignment, Protect) */
K(MmAllocateContiguousMemoryEx) {
    u32 r = contig_alloc(a[0], a[1], a[2], a[3]);
    static int n = -1;
    if (n < 0) n = getenv("XR_TRACE_MEM") ? 200 : 0;
    if ((n > 0 && n--) || !r)
        rt_log("contiguous: %u bytes, between %08X and %08X, align %X -> %08X (from %08X)", a[0], a[1], a[2], a[3], r, cur_thread ? cur_thread->call_from : 0);
    return r;
}
K(MmFreeContiguousMemory) { pthread_mutex_lock(&big); phys_free(a[0]); pthread_mutex_unlock(&big); return 0; }
K(MmPersistContiguousMemory) { UNUSED; return 0; }
K(MmAllocateSystemMemory) { return A(guest_alloc(a[0], 0x1000, 0)); }
K(MmFreeSystemMemory) { UNUSED; return a[1]; }
K(MmGetPhysicalAddress) {
    pthread_mutex_lock(&big);
    u32 r = virt_to_phys(a[0]);
    pthread_mutex_unlock(&big);
    static int n = -1;
    if (n < 0) n = getenv("XR_TRACE_MEM") ? 400 : 0;
    if (getenv("XR_TRACE_PHYS")) rt_log("MmGetPhysicalAddress(%08X) = %08X from %08X", a[0], r, cur_thread ? cur_thread->call_from : 0);
    if (n > 0 && (r >= 0x04000000u)) { n--; rt_log("physical address of %08X? (not physical memory) from %08X", a[0], cur_thread ? cur_thread->call_from : 0); }
    return r;
}
K(MmMapIoSpace) { return a[0] >= 0xFC000000u ? a[0] : CONTIG_BASE + (a[0] & 0x03FFFFFFu); }
K(MmUnmapIoSpace) { UNUSED; return 0; }
K(MmClaimGpuInstanceMemory) {
    /* the GPU's instance memory: the last 20 KB of (contiguous) memory */
    if (a[1]) U32(a[1]) = 0;
    return CONTIG_END - 0x5000;
}
K(MmQueryAllocationSize) {
    for (int i = 0; i < ncsizes; i++) if (csizes[i].addr == a[0]) return csizes[i].size;
    return 0x1000;
}
K(MmQueryAddressProtect) { UNUSED; return 0x04; }   /* PAGE_READWRITE */
K(MmSetAddressProtect) { UNUSED; return 0; }
K(MmLockUnlockBufferPages) { UNUSED; return 0; }
K(MmLockUnlockPhysicalPage) { UNUSED; return 0; }
K(MmQueryStatistics) {
    u32 s = a[0];
    if (!s) return ST_INVALID_PARAM;
    U32(s + 4) = 16384;                      /* 64 MB of 4 KB pages */
    U32(s + 8) = 8192;                       /* available */
    U32(s + 12) = backed_pages;
    U32(s + 16) = backed_pages;
    return ST_OK;
}
K(MmDbgAllocateMemory) { return A(guest_alloc(a[0], 16, 0)); }
K(MmDbgFreeMemory) { UNUSED; return 0; }
K(MmDbgQueryAvailablePages) { UNUSED; return 8192; }
K(MmIsAddressValid) { UNUSED; return 1; }
/* NtAllocateVirtualMemory(BaseAddress*, ZeroBits, RegionSize*, AllocationType, Protect) */
K(NtAllocateVirtualMemory) {
    u32 want = U32(a[0]), size = U32(a[2]);
    if (!size) return ST_INVALID_PARAM;
    if (want) {
        /* a reservation starts on 64 KB; a commit inside one works in 4 KB pages */
        u32 gran = (a[3] & 0x2000) ? 0x10000 : 0x1000;
        u32 base = want & ~(gran - 1);
        u32 end = (want + size + 0xFFF) & ~0xFFFu;
        u32 sz = end - base;
        /* map what is not there yet (whole 64 KB blocks); a commit of a reservation finds it mapped */
        for (u32 b = base & ~0xFFFFu; b < end; b += 0x10000) map_at(b, 0x10000);
        static int tv = -1;
        if (tv < 0) tv = getenv("XR_TRACE_MEM") ? 100 : 0;
        if (tv > 0 && tv--) rt_log("virtual: %08X + %X, type %X", base, sz, a[3]);
        pthread_mutex_lock(&big);
        if (a[3] & 0x2000) vregion_add(base, sz);
        if ((a[3] & 0x1000) && !back(base, sz)) {       /* MEM_COMMIT: pages of real memory, or none left */
            unback(base, sz, 0);
            pthread_mutex_unlock(&big);
            return ST_NO_MEMORY;
        }
        pthread_mutex_unlock(&big);
        U32(a[0]) = base;
        U32(a[2]) = sz;
        return ST_OK;
    }
    u32 r = 0;
    if ((a[3] & 0x1000) && ram_fd >= 0) {        /* more than is free: fail at once (games probe sizes) */
        pthread_mutex_lock(&big);
        u32 used = 0;
        for (u32 i = 0; i < PPAGES; i++) used += ppage[i];
        pthread_mutex_unlock(&big);
        if (((size + 0xFFF) >> 12) > PPAGES - used) return ST_NO_MEMORY;
    }
    if ((a[3] & 0x1000) && ram_fd >= 0 && !getenv("XR_NO_IDENTITY")) {
        pthread_mutex_lock(&big);
        r = identity_alloc(size);
        if (r) vregion_add(r, (size + 0xFFF) & ~0xFFFu);
        pthread_mutex_unlock(&big);
        if (r) {
            if (getenv("XR_TRACE_MEM")) { rt_log("virtual: new %08X + %X (physical), type %X", r, size, a[3]); kernel_memory_summary(); }
            U32(a[0]) = r;
            U32(a[2]) = (size + 0xFFF) & ~0xFFFu;
            return ST_OK;
        }
    }
    r = vm_alloc(size);
    if (!r) return ST_NO_MEMORY;
    size = (size + 0xFFF) & ~0xFFFu;
    if (getenv("XR_TRACE_MEM")) { rt_log("virtual: new %08X + %X, type %X, protect %X (from %08X)", r, size, a[3], a[4], cur_thread ? cur_thread->call_from : 0); kernel_memory_summary(); }
    pthread_mutex_lock(&big);
    vregion_add(r, size);
    if ((a[3] & 0x1000) && !back(r, size)) {
        unback(r, size, 1);
        if (vm_next == r + ((size + 0xFFFF) & ~0xFFFFu)) vm_next = r;   /* the address space back too */
        for (int i = 0; i < nvregions; i++) if (vregions[i].base == r) { vregions[i] = vregions[--nvregions]; break; }
        pthread_mutex_unlock(&big);
        if (getenv("XR_TRACE_MEM")) rt_log("virtual: %X bytes: out of memory", size);
        return ST_NO_MEMORY;
    }
    pthread_mutex_unlock(&big);
    U32(a[0]) = r;
    U32(a[2]) = size;
    return ST_OK;
}
/* NtFreeVirtualMemory(BaseAddress*, RegionSize*, FreeType): MEM_DECOMMIT (0x4000) gives the pages
 * back; MEM_RELEASE (0x8000) gives back the whole allocation */
K(NtFreeVirtualMemory) {
    u32 base = U32(a[0]) & ~0xFFFu, size = a[1] ? U32(a[1]) : 0;
    pthread_mutex_lock(&big);
    if (a[2] & 0x8000) {
        for (int i = 0; i < nvregions; i++)
            if (vregions[i].base == base) { if (!size) size = vregions[i].size; vregions[i] = vregions[--nvregions]; break; }
        if (size && base < VPT_BASE && base >= 0x10000) {         /* physical (identity) memory */
            memset(ppage + (base >> 12), 0, (size + 0xFFF) >> 12);
            munmap(P(base), (size + 0xFFF) & ~0xFFFu);
        } else if (size) unback(base, size, 1);
    } else if (size && base >= VPT_BASE) unback(base, size, 0);
    pthread_mutex_unlock(&big);
    if (a[1]) U32(a[1]) = size;
    return ST_OK;
}
void kernel_memory_summary(void) {
    u32 used = 0, contig = 0;
    for (u32 i = 0; i < PPAGES; i++) used += ppage[i];
    for (int i = 0; i < ncsizes; i++) contig += (csizes[i].size + 0xFFF) >> 12;
    rt_log("memory: %u of %u physical pages in use: %u contiguous (%u blocks), %u back virtual memory and pool (pool %u KB); %u overflow pages",
           used, PPAGES, contig, ncsizes, backed_pages, (small_end - 0x70000000u) >> 10, over_pages);
}
/* NtQueryVirtualMemory(BaseAddress, MEMORY_BASIC_INFORMATION*) */
K(NtQueryVirtualMemory) {
    u32 m = a[1], base = a[0] & ~0xFFFu;
    U32(m) = base; U32(m + 4) = base; U32(m + 8) = 0x04; U32(m + 12) = 0x10000;
    U32(m + 16) = 0x1000; U32(m + 20) = 0x04; U32(m + 24) = 0x20000;   /* MEM_COMMIT, PAGE_READWRITE, MEM_PRIVATE */
    return ST_OK;
}
K(NtProtectVirtualMemory) { UNUSED; return ST_OK; }

/* --- sections not loaded at start (we load them all: just count) */
K(XeLoadSection) { U32(a[0] + 24) += 1; return ST_OK; }
K(XeUnloadSection) { if (U32(a[0] + 24)) U32(a[0] + 24) -= 1; return ST_OK; }

/* --- events, semaphores, mutants, waits */
K(KeInitializeEvent) { obj_init(a[0], a[1] ? D_SYNC_EVENT : D_NOTIFY_EVENT, (i32)a[2], 16); return 0; }
K(KeSetEvent) { TRACE_EVENT(a[0], "set"); pthread_mutex_lock(&big); i32 old = I32(a[0] + 4); I32(a[0] + 4) = 1; pthread_mutex_unlock(&big); signal_all(); return (u32)old; }
K(KeResetEvent) { TRACE_EVENT(a[0], "reset"); pthread_mutex_lock(&big); i32 old = I32(a[0] + 4); I32(a[0] + 4) = 0; pthread_mutex_unlock(&big); return (u32)old; }
K(KeClearEvent) { TRACE_EVENT(a[0], "cleared"); I32(a[0] + 4) = 0; return 0; }
K(KePulseEvent) {
    TRACE_EVENT(a[0], "pulsed");
    pthread_mutex_lock(&big);
    i32 old = I32(a[0] + 4);
    u32 *c = pulse_slot(a[0], 1);
    if (c) (*c)++;
    I32(a[0] + 4) = 0;
    pthread_mutex_unlock(&big);
    signal_all();
    return (u32)old;
}
K(KeInitializeSemaphore) { obj_init(a[0], D_SEMAPHORE, (i32)a[1], 20); U32(a[0] + 16) = a[2]; return 0; }
K(KeReleaseSemaphore) {
    pthread_mutex_lock(&big);
    i32 old = I32(a[0] + 4);
    I32(a[0] + 4) = old + (i32)a[2];
    pthread_mutex_unlock(&big);
    signal_all();
    return (u32)old;
}
K(KeInitializeMutant) { obj_init(a[0], D_MUTANT, a[1] ? 0 : 1, 24); U32(a[0] + 16) = a[1] ? A(cur_thread->kthread) : 0; return 0; }
K(KeReleaseMutant) {
    pthread_mutex_lock(&big);
    i32 old = I32(a[0] + 4);
    I32(a[0] + 4) = old + 1;
    if (I32(a[0] + 4) > 0) U32(a[0] + 16) = 0;
    pthread_mutex_unlock(&big);
    signal_all();
    return (u32)old;
}
/* KeWaitForSingleObject(Object, WaitReason, WaitMode, Alertable, Timeout*) */
K(KeWaitForSingleObject) {
    u32 o = a[0];
    wait_alertable = a[3] & 1;
    u32 r = wait_objs(&o, 1, 1, a[4]);
    wait_alertable = 0;
    return r == ST_TIMEOUT || r == ST_USER_APC ? r : ST_OK;
}
/* KeWaitForMultipleObjects(Count, Object[], WaitType (0 all, 1 any), Reason, Mode, Alertable, Timeout*, WaitBlocks) */
K(KeWaitForMultipleObjects) {
    wait_alertable = a[5] & 1;
    u32 r = wait_objs((u32 *)P(a[1]), (int)a[0], a[2] == 1, a[6]);
    wait_alertable = 0;
    return r;
}

static u32 new_event_obj(int sync, int state) { u32 o = A(guest_alloc(16, 16, 0)); obj_init(o, sync ? D_SYNC_EVENT : D_NOTIFY_EVENT, state, 16); return o; }
/* NtCreateEvent(Handle*, ObjectAttributes*, EventType (0 notification, 1 sync), InitialState) */
K(NtCreateEvent) { u32 o = new_event_obj(a[2] == 1, (int)a[3]); U32(a[0]) = h_new(H_EVENT, NULL, o); return ST_OK; }
K(NtSetEvent) { u32 o = handle_obj(a[0]); if (!o) return ST_INVALID_HANDLE; u32 b[1] = {o}; u64 old = k_KeSetEvent(b); if (a[1]) U32(a[1]) = (u32)old; return ST_OK; }
K(NtClearEvent) { u32 o = handle_obj(a[0]); if (!o) return ST_INVALID_HANDLE; I32(o + 4) = 0; return ST_OK; }
K(NtPulseEvent) { u32 o = handle_obj(a[0]); if (!o) return ST_INVALID_HANDLE; u32 b[1] = {o}; k_KePulseEvent(b); return ST_OK; }
/* NtCreateSemaphore(Handle*, ObjectAttributes*, InitialCount, MaximumCount) */
K(NtCreateSemaphore) { u32 o = A(guest_alloc(20, 16, 0)); obj_init(o, D_SEMAPHORE, (i32)a[2], 20); U32(o + 16) = a[3]; U32(a[0]) = h_new(H_SEM, NULL, o); return ST_OK; }
K(NtReleaseSemaphore) { u32 o = handle_obj(a[0]); if (!o) return ST_INVALID_HANDLE; u32 b[4] = {o, 0, a[1], 0}; u64 old = k_KeReleaseSemaphore(b); if (a[2]) U32(a[2]) = (u32)old; return ST_OK; }
/* NtCreateMutant(Handle*, ObjectAttributes*, InitialOwner) */
K(NtCreateMutant) { u32 o = A(guest_alloc(24, 16, 0)); u32 b[2] = {o, a[2]}; k_KeInitializeMutant(b); U32(a[0]) = h_new(H_MUTANT, NULL, o); return ST_OK; }
K(NtReleaseMutant) { u32 o = handle_obj(a[0]); if (!o) return ST_INVALID_HANDLE; u32 b[2] = {o, 0}; u64 old = k_KeReleaseMutant(b); if (a[1]) U32(a[1]) = (u32)old; return ST_OK; }
/* a file is signalled once its I/O is done, and ours is always done before the call returns */
static u32 file_done_obj(void) {
    static u32 o;
    if (!o) o = new_event_obj(0, 1);   /* notification: stays signalled */
    I32(o + 4) = 1;
    return o;
}
static u32 nt_wait(u32 *hs, int n, int any, u32 timeout) {
    u32 objs[64];
    for (int i = 0; i < n && i < 64; i++) {
        objs[i] = handle_obj(hs[i]);
        if (!objs[i] && h_get(hs[i]) && h_get(hs[i])->type == H_FILE) objs[i] = file_done_obj();
        if (!objs[i]) {
            Handle *h = h_get(hs[i]);
            if (!h) return ST_INVALID_HANDLE;
        }
    }
    return wait_objs(objs, n < 64 ? n : 64, any, timeout);
}
/* NtWaitForSingleObject(Handle, Alertable, Timeout*) and …Ex(Handle, WaitMode, Alertable, Timeout*) */
#define ALERTABLE(flag, call) ({ wait_alertable = (flag) & 1; u32 r_ = (call); wait_alertable = 0; r_; })
K(NtWaitForSingleObject) { return ALERTABLE(a[1], nt_wait(&a[0], 1, 1, a[2])); }
K(NtWaitForSingleObjectEx) { return ALERTABLE(a[2], nt_wait(&a[0], 1, 1, a[3])); }
/* NtWaitForMultipleObjectsEx(Count, Handles*, WaitType, WaitMode, Alertable, Timeout*) */
K(NtWaitForMultipleObjectsEx) { return ALERTABLE(a[4], nt_wait((u32 *)P(a[1]), (int)a[0], a[2] == 1, a[5])); }
K(NtSignalAndWaitForSingleObjectEx) {
    u32 o = handle_obj(a[0]);
    if (o) { I32(o + 4) = I32(o + 4) + 1; signal_all(); }
    return ALERTABLE(a[3], nt_wait(&a[1], 1, 1, a[4]));
}

/* --- critical sections: a recursive host lock per address */
#define NCS 8192
static struct { u32 addr; pthread_mutex_t m; } cs[NCS];
static pthread_mutex_t *cs_lock(u32 addr) {
    u32 h = (addr >> 2) * 2654435761u % NCS;
    pthread_mutex_lock(&big);
    for (int i = 0; i < NCS; i++) {
        u32 k = (h + i) % NCS;
        if (cs[k].addr == addr) { pthread_mutex_unlock(&big); return &cs[k].m; }
        if (!cs[k].addr) {
            cs[k].addr = addr;
            pthread_mutexattr_t at;
            pthread_mutexattr_init(&at);
            pthread_mutexattr_settype(&at, PTHREAD_MUTEX_RECURSIVE);
            pthread_mutex_init(&cs[k].m, &at);
            pthread_mutex_unlock(&big);
            return &cs[k].m;
        }
    }
    pthread_mutex_unlock(&big);
    finish("crashed", "too many critical sections");
    return NULL;
}
K(RtlInitializeCriticalSection) { obj_init(a[0], D_SYNC_EVENT, 0, 16); I32(a[0] + 0x10) = -1; U32(a[0] + 0x14) = 0; U32(a[0] + 0x18) = 0; cs_lock(a[0]); return 0; }
K(RtlEnterCriticalSection) {
    pthread_mutex_t *m = cs_lock(a[0]);
    if (pthread_mutex_trylock(m)) {
        cpu_give();   /* its owner needs the CPU to leave it */
        while (pthread_mutex_trylock(m)) { if (quitting) pthread_exit(NULL); usleep(50); }
        cpu_take();
    }
    I32(a[0] + 0x10) += 1; U32(a[0] + 0x14) += 1; U32(a[0] + 0x18) = A(cur_thread->kthread);
    return 0;
}
K(RtlEnterCriticalSectionAndRegion) { return k_RtlEnterCriticalSection(a); }
K(RtlTryEnterCriticalSection) {
    if (pthread_mutex_trylock(cs_lock(a[0]))) return 0;
    I32(a[0] + 0x10) += 1; U32(a[0] + 0x14) += 1; U32(a[0] + 0x18) = A(cur_thread->kthread);
    return 1;
}
K(RtlLeaveCriticalSection) {
    I32(a[0] + 0x10) -= 1;
    if (U32(a[0] + 0x14)) U32(a[0] + 0x14) -= 1;
    if (!U32(a[0] + 0x14)) U32(a[0] + 0x18) = 0;
    pthread_mutex_unlock(cs_lock(a[0]));
    return 0;
}
K(RtlLeaveCriticalSectionAndRegion) { return k_RtlLeaveCriticalSection(a); }
K(RtlDeleteCriticalSection) { UNUSED; return 0; }

/* --- interlocked (fastcall: first two arguments in ecx/edx, which are a[0], a[1]) */
K(InterlockedCompareExchange) { u32 exp = a[2]; __atomic_compare_exchange_n((u32 *)P(a[0]), &exp, a[1], 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); return exp; }
K(InterlockedDecrement) { return (u32)__atomic_sub_fetch((i32 *)P(a[0]), 1, __ATOMIC_SEQ_CST); }
K(InterlockedIncrement) { return (u32)__atomic_add_fetch((i32 *)P(a[0]), 1, __ATOMIC_SEQ_CST); }
K(InterlockedExchange) { return __atomic_exchange_n((u32 *)P(a[0]), a[1], __ATOMIC_SEQ_CST); }
K(InterlockedExchangeAdd) { return __atomic_fetch_add((u32 *)P(a[0]), a[1], __ATOMIC_SEQ_CST); }
/* singly linked lists: SLIST_HEADER { Next, Depth:16, Sequence:16 } */
K(InterlockedPushEntrySList) {
    pthread_mutex_lock(&big);
    u32 old = U32(a[0]);
    U32(a[1]) = old;
    U32(a[0]) = a[1];
    *(u16 *)P(a[0] + 4) += 1; *(u16 *)P(a[0] + 6) += 1;
    pthread_mutex_unlock(&big);
    return old;
}
K(InterlockedPopEntrySList) {
    pthread_mutex_lock(&big);
    u32 e = U32(a[0]);
    if (e) { U32(a[0]) = U32(e); *(u16 *)P(a[0] + 4) -= 1; *(u16 *)P(a[0] + 6) += 1; }
    pthread_mutex_unlock(&big);
    return e;
}
K(InterlockedFlushSList) { pthread_mutex_lock(&big); u32 e = U32(a[0]); U32(a[0]) = 0; *(u16 *)P(a[0] + 4) = 0; pthread_mutex_unlock(&big); return e; }

/* --- threads */
/* PsCreateSystemThreadEx(Handle*, ExtensionSize, KernelStackSize, TlsDataSize, ThreadId*, StartRoutine,
 *                        StartContext, CreateSuspended, DebuggerThread, SystemRoutine) */
K(PsCreateSystemThreadEx) {
    u32 id = 0;
    u32 kt = thread_start(a[9], a[5], a[6], &id, (int)a[7]);
    if (!id || !kt) return ST_NO_MEMORY;
    if (a[4]) U32(a[4]) = id;
    if (a[0]) U32(a[0]) = h_new(H_THREAD, NULL, kt);
    return ST_OK;
}
void kernel_thread_exited(u8 *kthread) {
    pthread_mutex_lock(&big);
    I32(A(kthread) + 4) = 1;
    pthread_mutex_unlock(&big);
    signal_all();
}
/* PsCreateSystemThread(Handle*, ThreadId*, StartRoutine, StartContext, DebuggerThread) */
K(PsCreateSystemThread) {
    u32 b[10] = {a[0], 0, 0, 0, a[1], a[2], a[3], 0, a[4], 0};
    return k_PsCreateSystemThreadEx(b);
}
K(PsTerminateSystemThread) { UNUSED; rt_log("thread %u ended", cur_thread ? cur_thread->id : 0); if (cur_thread) { thread_leaving(); kernel_thread_exited(cur_thread->kthread); } cpu_give(); pthread_exit(NULL); return 0; }
/* Priorities are not scheduled, but one consequence matters: raising another thread above the caller
 * lets it run at once (games hand a new thread data they free right after raising it). So the caller
 * yields the CPU to it. */
static void priority_raised(u32 kthread) {
    if (!cur_thread || kthread == cur_thread->kthread) return;
    cpu_give();
    usleep(300);                        /* a just-created thread gets to the CPU queue first */
    cpu_take();
}
K(KeSetBasePriorityThread) { if ((i32)a[1] > 0) priority_raised(a[0]); return 0; }
K(KeSetPriorityThread) { if (a[1] > 8) priority_raised(a[0]); return 8; }
K(KeQueryBasePriorityThread) { UNUSED; return 0; }
K(KeSetDisableBoostThread) { UNUSED; return 0; }
K(KeAlertThread) { UNUSED; return 0; }
K(KeAlertResumeThread) { UNUSED; return 1; }
K(KeResumeThread) { UNUSED; return 1; }
K(KeSuspendThread) { UNUSED; return 0; }
K(NtResumeThread) { if (a[1]) U32(a[1]) = 1; return ST_OK; }
K(NtSuspendThread) { if (a[1]) U32(a[1]) = 0; return ST_OK; }
K(NtSetInformationThread) { UNUSED; return ST_OK; }
/* NtQueueApcThread(ThreadHandle, ApcRoutine, Arg1, Arg2, Arg3) */
K(NtQueueApcThread) {
    u32 kt = a[0] == 0xFFFFFFFEu ? A(cur_thread->kthread) : handle_obj(a[0]);
    for (int i = 0; i < n_threads && i < 64; i++)
        if (all_threads[i] && A(all_threads[i]->kthread) == kt) { queue_apc(all_threads[i], a[1], a[2], a[3], a[4]); return ST_OK; }
    return ST_INVALID_HANDLE;
}
K(RtlNtStatusToDosError);
/* NtUserIoApcDispatcher(CompletionRoutine, IoStatusBlock, Reserved): what ReadFileEx/WriteFileEx pass
 * as the APC routine; it calls the game's routine(ErrorCode, BytesTransferred, Overlapped) */
K(NtUserIoApcDispatcher) {
    u32 st = U32(a[1]), info = U32(a[1] + 4), err = 0;
    if ((i32)st < 0) { u32 b[1] = {st}; err = (u32)k_RtlNtStatusToDosError(b); }
    call_guest3(a[0], err, info, a[1]);
    return 0;
}

/* --- DPCs and timers: one helper thread calls them */
typedef struct { u32 dpc, a1, a2; } DpcItem;
static DpcItem dq[1024];
static int dq_head, dq_tail;
static pthread_cond_t dq_wake = PTHREAD_COND_INITIALIZER;
static struct { u32 timer; u64 due_ms; u32 period, dpc; } timers[256];
static int ntimers;

K(KeInitializeDpc) { memset(P(a[0]), 0, 0x1C); *(u16 *)P(a[0]) = 19; U32(a[0] + 0x0C) = a[1]; U32(a[0] + 0x10) = a[2]; return 0; }
K(KeInsertQueueDpc) {
    pthread_mutex_lock(&big);
    if (*(u8 *)P(a[0] + 2)) { pthread_mutex_unlock(&big); return 0; }
    *(u8 *)P(a[0] + 2) = 1;
    dq[dq_tail % 1024] = (DpcItem){a[0], a[1], a[2]};
    dq_tail++;
    pthread_cond_signal(&dq_wake);
    pthread_mutex_unlock(&big);
    return 1;
}
K(KeRemoveQueueDpc) { *(u8 *)P(a[0] + 2) = 0; return 1; }
K(KeInitializeTimerEx) { obj_init(a[0], a[1] ? D_SYNC_TIMER : D_NOTIFY_TIMER, 0, 40); return 0; }
static u64 set_timer(u32 timer, u32 lo, u32 hi, u32 period, u32 dpc) {
    i64 t = (i64)(((u64)hi << 32) | lo);
    i64 rel = t < 0 ? -t : (i64)(t - (i64)system_time());
    if (rel < 0) rel = 0;
    pthread_mutex_lock(&big);
    int i;
    int was = 0;
    for (i = 0; i < ntimers; i++) if (timers[i].timer == timer) { was = 1; break; }
    if (i == ntimers && ntimers < 256) ntimers++;
    timers[i].timer = timer;
    timers[i].due_ms = tick_ms() + (u64)rel / 10000;
    timers[i].period = period;
    timers[i].dpc = dpc;
    I32(timer + 4) = 0;
    if (getenv("XR_TRACE_TIMER")) rt_log("timer %08X set: %llu ms%s, period %u, DPC %08X (routine %08X) from %08X", timer, (unsigned long long)(rel / 10000),
                                         t < 0 ? "" : " (absolute)", period, dpc, dpc ? U32(dpc + 0x0C) : 0, cur_thread ? cur_thread->call_from : 0);
    pthread_cond_signal(&dq_wake);
    pthread_mutex_unlock(&big);
    return was;
}
K(KeSetTimer) { return set_timer(a[0], a[1], a[2], 0, a[3]); }
K(KeSetTimerEx) { return set_timer(a[0], a[1], a[2], a[3], a[4]); }
K(KeCancelTimer) {
    pthread_mutex_lock(&big);
    int was = 0;
    for (int i = 0; i < ntimers; i++) if (timers[i].timer == a[0]) { timers[i] = timers[--ntimers]; was = 1; break; }
    pthread_mutex_unlock(&big);
    if (getenv("XR_TRACE_TIMER")) rt_log("timer %08X cancelled%s", a[0], was ? "" : " (it had already fired)");
    return was;
}
/* NtCreateTimer(Handle*, ObjectAttributes*, TimerType), NtSetTimerEx(Handle, DueTime*, Apc, ApcMode, Context, Resume, Period, Prev*) */
K(NtCreateTimer) { u32 o = A(guest_alloc(40, 16, 0)); obj_init(o, a[2] ? D_SYNC_TIMER : D_NOTIFY_TIMER, 0, 40); U32(a[0]) = h_new(H_TIMER, NULL, o); return ST_OK; }
K(NtSetTimerEx) { u32 o = handle_obj(a[0]); if (!o) return ST_INVALID_HANDLE; set_timer(o, U32(a[1]), U32(a[1] + 4), a[6], 0); if (a[7]) U32(a[7]) = 0; return ST_OK; }
K(NtCancelTimer) { u32 o = handle_obj(a[0]); if (!o) return ST_INVALID_HANDLE; u32 b[1] = {o}; k_KeCancelTimer(b); if (a[1]) U32(a[1]) = 0; return ST_OK; }

/* calls the GPU asks for (Direct3D push-buffer callbacks), run like DPCs */
static u32 cq[256][2], cq_head, cq_tail, cq_calls;
void kernel_call_soon(u32 fn, u32 arg) {
    pthread_mutex_lock(&big);
    if (cq_tail - cq_head < 256) { cq[cq_tail % 256][0] = fn; cq[cq_tail % 256][1] = arg; cq_tail++; }
    pthread_cond_broadcast(&dq_wake);
    pthread_mutex_unlock(&big);
}
static void *dpc_thread(void *arg) {
    (void)arg;
    KThreadInfo *t = calloc(1, sizeof *t);
    thread_setup_current(t, 0, 0);
    pthread_mutex_lock(&big);
    while (!quitting) {
        /* timers that are due */
        u64 now = tick_ms();
        for (int i = 0; i < ntimers; i++) {
            if (timers[i].due_ms <= now) {
                u32 tm = timers[i].timer, dpc = timers[i].dpc;
                I32(tm + 4) = 1;
                if (timers[i].period) timers[i].due_ms = now + timers[i].period;
                else { timers[i] = timers[--ntimers]; i--; }
                if (dpc && dq_tail - dq_head < 1024) { dq[dq_tail % 1024] = (DpcItem){dpc, 0, 0}; dq_tail++; }
                if (getenv("XR_TRACE_TIMER")) rt_log("timer %08X fired (DPC %08X)", tm, dpc);
                pthread_cond_broadcast(&wake);
            }
        }
        while (dq_head != dq_tail) {
            DpcItem d = dq[dq_head % 1024];
            dq_head++;
            *(u8 *)P(d.dpc + 2) = 0;
            u32 fn = U32(d.dpc + 0x0C), ctx = U32(d.dpc + 0x10);
            pthread_mutex_unlock(&big);
            if (fn) { cpu_take(); ((void(STDCALL *)(u32, u32, u32, u32))P(fn))(d.dpc, ctx, d.a1, d.a2); cpu_give(); }
            pthread_mutex_lock(&big);
        }
        while (cq_head != cq_tail) {
            u32 fn = cq[cq_head % 256][0], x = cq[cq_head % 256][1];
            cq_head++;
            cq_calls++;
            pthread_mutex_unlock(&big);
            cpu_take(); call_guest3(fn, x, 0, 0); cpu_give();
            pthread_mutex_lock(&big);
        }
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 1000000;
        if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
        pthread_cond_timedwait(&dq_wake, &big, &ts);
    }
    pthread_mutex_unlock(&big);
    return NULL;
}

/* --- interrupts: accepted, not raised yet (the GPU's vblank comes with graphics) */
K(KeInitializeInterrupt) { memset(P(a[0]), 0, 0x70); U32(a[0]) = a[1]; U32(a[0] + 4) = a[2]; U32(a[0] + 8) = a[3]; return 0; }
static u32 interrupts[16];
static int ninterrupts;
K(KeConnectInterrupt) {
    pthread_mutex_lock(&big);
    if (ninterrupts < 16) interrupts[ninterrupts++] = a[0];
    pthread_mutex_unlock(&big);
    rt_log("interrupt connected: vector 0x%02X, handler 0x%08X", U32(a[0] + 8), U32(a[0]));
    return 1;
}
void kernel_interrupt(u32 vector) {
    static int dbg = 0;
    if (getenv("XR_DEBUG_IRQ") && dbg++ < 5)
        for (int i = 0; i < ninterrupts; i++) rt_log("irq %02X: object %08X routine %08X vector %08X", vector, interrupts[i],
                                                     interrupts[i] ? U32(interrupts[i]) : 0, interrupts[i] ? U32(interrupts[i] + 8) : 0);
    for (int i = 0; i < ninterrupts; i++) {
        u32 k = interrupts[i];
        if (k && U32(k + 8) == vector) ((u8(STDCALL *)(u32, u32))P(U32(k)))(k, U32(k + 4));
    }
}
K(KeDisconnectInterrupt) {
    pthread_mutex_lock(&big);
    for (int i = 0; i < ninterrupts; i++) if (interrupts[i] == a[0]) interrupts[i] = 0;
    pthread_mutex_unlock(&big);
    return 1;
}
K(HalGetInterruptVector) { if (a[1]) *(u8 *)P(a[1]) = (u8)(0x1C - a[0]); return 0x30 + a[0]; }
K(KeSynchronizeExecution) { return ((u32(STDCALL *)(u32))P(a[1]))(a[2]); }

/* --- objects */
K(ObReferenceObjectByHandle) {
    /* (Handle, ObjectType*, ReturnedObject*) */
    if (a[0] == 0xFFFFFFFEu) { U32(a[2]) = A(cur_thread->kthread); return ST_OK; }   /* NtCurrentThread() */
    Handle *h = h_get(a[0]);
    if (!h) return ST_INVALID_HANDLE;
    U32(a[2]) = h->obj ? h->obj : A(cur_thread->kthread);
    return ST_OK;
}
K(ObReferenceObjectByName) { UNUSED; return ST_NAME_NOT_FOUND; }
K(ObfReferenceObject) { UNUSED; return 0; }
K(ObfDereferenceObject) { UNUSED; return 0; }
K(ObMakeTemporaryObject) { UNUSED; return 0; }
K(NtClose) {
    Handle *h = h_get(a[0]);
    if (!h) return ST_OK;
    if (h->type == H_FILE) { if (getenv("XR_TRACE_IO")) rt_log("close: handle %u (%s)", a[0], h->link); dfile_close(h->host); }
    pthread_mutex_lock(&big);
    h->type = H_NONE;
    pthread_mutex_unlock(&big);
    return ST_OK;
}
K(NtDuplicateObject) { if (a[1]) U32(a[1]) = a[0]; return ST_OK; }
K(NtMakeTemporaryObject) { UNUSED; return ST_OK; }

/* --- files */
/* NtCreateFile(Handle*, Access, ObjectAttributes*, IoStatusBlock*, AllocationSize*, FileAttributes,
 *              ShareAccess, CreateDisposition, CreateOptions) */
static u32 open_file(u32 ph, u32 oa, u32 io, u32 disp, u32 options) {
    char name[512];
    obj_name(oa, name, sizeof name);
    u32 st;
    int created;
    DFile *f = dfile_open(name, disp, (options & 1) != 0, &st, &created);
    if (!f) { iosb(io, st, 0); return st; }
    if (options & 0x1000) dfile_set_delete(f, 1);                     /* FILE_DELETE_ON_CLOSE */
    u32 h = h_new(H_FILE, f, 0);
    h_get(h)->async = !(options & 0x30);                               /* no FILE_SYNCHRONOUS_IO_(NON)ALERT */
    snprintf(h_get(h)->link, sizeof h_get(h)->link, "%s", name);
    if (getenv("XR_TRACE_IO")) rt_log("open: %s -> handle %u (disposition %u, options %X, access %X)", name, h, disp, options, U32(oa) ? 0 : 0);
    U32(ph) = h;
    iosb(io, ST_OK, created ? 2 : 1);
    return ST_OK;
}
K(NtCreateFile) { if (getenv("XR_TRACE_IO")) rt_log("create: thread %u", cur_thread ? cur_thread->id : 0);
    if (getenv("XR_TRACE_IO")) rt_log("create: access %X share %X attributes %X allocation %08X (from %08X)", a[1], a[6], a[5], a[4], cur_thread ? cur_thread->call_from : 0); return open_file(a[0], a[2], a[3], a[7], a[8]); }
/* NtOpenFile(Handle*, Access, ObjectAttributes*, IoStatusBlock*, ShareAccess, OpenOptions) */
K(NtOpenFile) { return open_file(a[0], a[2], a[3], 1, a[5]); }
K(IoCreateFile) { return open_file(a[0], a[2], a[3], a[7], a[8]); }
static i64 file_pos(Handle *h) { return h->pos; }
static void set_pos(Handle *h, i64 p) { h->pos = p; }
/* NtReadFile(Handle, Event, Apc, ApcContext, IoStatusBlock*, Buffer, Length, ByteOffset*) */
K(NtReadFile) {
    Handle *h = h_get(a[0]);
    if (!h || h->type != H_FILE) return ST_INVALID_HANDLE;
    i64 off;
    if (a[7]) memcpy(&off, P(a[7]), 8); else off = file_pos(h);
    i64 n = dfile_read(h->host, P(a[5]), a[6], off);
    { static int tr = -1; if (tr < 0) tr = getenv("XR_TRACE_IO") ? atoi(getenv("XR_TRACE_IO")) : 0;
      if (tr > 0) { tr--; rt_log("read: handle %u, %u bytes at %lld into %08X -> %lld (event %08X apc %08X ctx %08X iosb %08X, from %08X)", a[0], a[6], (long long)off, a[5], (long long)n, a[1], a[2], a[3], a[4], cur_thread ? cur_thread->call_from : 0); } }
    if (n < 0) { iosb(a[4], ST_UNSUCCESSFUL, 0); return ST_UNSUCCESSFUL; }
    set_pos(h, off + n);
    /* past the end. On an asynchronous handle the read fails at once, the way NT fails a request
     * before it is queued: the status block is left alone, no event, no APC (ReadFile then returns
     * FALSE with ERROR_HANDLE_EOF and the game never waits for it: Forza's wad reader) */
    if (n == 0 && a[6]) {
        if (h->async) return ST_END_OF_FILE;
        iosb(a[4], ST_END_OF_FILE, 0);
        return ST_END_OF_FILE;
    }
    u32 st = ST_OK;
    iosb(a[4], st, (u32)n);
    if (a[1]) { u32 o = handle_obj(a[1]); if (o) { I32(o + 4) = 1; signal_all(); } }
    if (a[2] && cur_thread) queue_apc(cur_thread, a[2], a[3], a[4], 0);
    return st;
}
K(NtWriteFile) {
    Handle *h = h_get(a[0]);
    if (!h || h->type != H_FILE) return ST_INVALID_HANDLE;
    i64 off;
    if (a[7]) memcpy(&off, P(a[7]), 8); else off = file_pos(h);
    i64 n = dfile_write(h->host, P(a[5]), a[6], off);
    { static int tw = -1; if (tw < 0) tw = getenv("XR_TRACE_IO") ? atoi(getenv("XR_TRACE_IO")) : 0;
      if (tw > 0) { tw--; { const u8 *q = (const u8 *)P(a[5]); rt_log("write: handle %u, %u bytes at %lld from %08X (%02X %02X %02X %02X) -> %lld", a[0], a[6], (long long)off, a[5], q[0], q[1], q[2], q[3], (long long)n); } } }
    if (n < 0) { iosb(a[4], ST_ACCESS_DENIED, 0); return ST_ACCESS_DENIED; }
    set_pos(h, off + n);
    iosb(a[4], ST_OK, (u32)n);
    if (a[1]) { u32 o = handle_obj(a[1]); if (o) { I32(o + 4) = 1; signal_all(); } }
    if (a[2] && cur_thread) queue_apc(cur_thread, a[2], a[3], a[4], 0);
    return ST_OK;
}
K(NtFlushBuffersFile) { iosb(a[1], ST_OK, 0); return ST_OK; }
static void net_open_info(u32 p, i64 size, int dir) {
    u64 t = system_time();
    for (int i = 0; i < 4; i++) memcpy(P(p + i * 8), &t, 8);
    i64 alloc = (size + 2047) & ~2047ll;
    memcpy(P(p + 32), &alloc, 8);
    memcpy(P(p + 40), &size, 8);
    U32(p + 48) = dir ? 0x10 : 0x80;
}
/* NtQueryInformationFile(Handle, IoStatusBlock*, Info*, Length, Class) */
K(NtQueryInformationFile) {
    Handle *h = h_get(a[0]);
    if (!h || h->type != H_FILE) return ST_INVALID_HANDLE;
    u32 p = a[2];
    i64 size = dfile_size(h->host);
    int dir = dfile_is_dir(h->host);
    switch (a[4]) {
    case 14: { i64 pos = file_pos(h); memcpy(P(p), &pos, 8); iosb(a[1], ST_OK, 8); return ST_OK; }   /* position */
    case 5: {                                                                                        /* standard */
        i64 alloc = (size + 2047) & ~2047ll;
        memcpy(P(p), &alloc, 8); memcpy(P(p + 8), &size, 8);
        U32(p + 16) = 1; *(u8 *)P(p + 20) = 0; *(u8 *)P(p + 21) = (u8)dir;
        iosb(a[1], ST_OK, 24); return ST_OK;
    }
    case 34: net_open_info(p, size, dir); iosb(a[1], ST_OK, 56); return ST_OK;                       /* network open */
    case 4: { u64 t = system_time(); for (int i = 0; i < 4; i++) memcpy(P(p + i * 8), &t, 8); U32(p + 32) = dir ? 0x10 : 0x80; iosb(a[1], ST_OK, 40); return ST_OK; }
    default:
        memset(P(p), 0, a[3]);
        iosb(a[1], ST_OK, 0);
        return ST_OK;
    }
}
/* NtSetInformationFile(Handle, IoStatusBlock*, Info*, Length, Class) */
K(NtSetInformationFile) {
    Handle *h = h_get(a[0]);
    if (!h || h->type != H_FILE) return ST_INVALID_HANDLE;
    i64 v;
    memcpy(&v, P(a[2]), 8);
    if (getenv("XR_TRACE_IO")) rt_log("set information: handle %u (%s), class %u, %u bytes, value %lld%s%08X", a[0], h->link, a[4], a[3], (long long)v, a[4] == 4 ? ", attributes " : "", a[4] == 4 ? U32(a[2] + 32) : 0);
    if (a[4] == 13) dfile_set_delete(h->host, *(u8 *)P(a[2]) != 0);       /* disposition: delete when closed */
    else if (a[4] == 10) {                                                 /* rename */
        char to[512];
        astr(a[2] + 8, to, sizeof to);
        int r = dfile_rename(h->host, to, *(u8 *)P(a[2]) != 0);
        if (getenv("XR_TRACE_IO")) rt_log("rename: %s -> %s (%d)", h->link, to, r);
        if (r == -2) { iosb(a[1], ST_NAME_COLLISION, 0); return ST_NAME_COLLISION; }
        if (r) { iosb(a[1], ST_ACCESS_DENIED, 0); return ST_ACCESS_DENIED; }
        snprintf(h->link, sizeof h->link, "%s", to);
    }
    else if (a[4] == 14) set_pos(h, v);
    else if (a[4] == 20 || a[4] == 19) dfile_set_size(h->host, v);
    iosb(a[1], ST_OK, 0);
    return ST_OK;
}
/* NtQueryFullAttributesFile(ObjectAttributes*, FILE_NETWORK_OPEN_INFORMATION*) */
K(NtQueryFullAttributesFile) {
    char name[512];
    obj_name(a[0], name, sizeof name);
    u32 st;
    int created;
    DFile *f = dfile_open(name, 1, 0, &st, &created);
    if (!f) return st;
    net_open_info(a[1], dfile_size(f), dfile_is_dir(f));
    dfile_close(f);
    return ST_OK;
}
/* NtQueryVolumeInformationFile(Handle, IoStatusBlock*, Info*, Length, Class) */
K(NtQueryVolumeInformationFile) {
    u32 p = a[2];
    memset(P(p), 0, a[3]);
    if (a[4] == 3 || a[4] == 7) {   /* size: 4 GB volume, 2 GB free, 32 sectors of 512 */
        u64 total = 0x40000000ull / 0x4000, avail = 0x20000000ull / 0x4000;
        memcpy(P(p), &total, 8);
        memcpy(P(p + 8), &avail, 8);
        if (a[4] == 7) memcpy(P(p + 16), &avail, 8);
        U32(p + (a[4] == 7 ? 24 : 16)) = 32;
        U32(p + (a[4] == 7 ? 28 : 20)) = 512;
    }
    iosb(a[1], ST_OK, a[3]);
    return ST_OK;
}
/* NtQueryDirectoryFile(Handle, Event, Apc, ApcContext, IoStatusBlock*, Info*, Length, Class, Mask*, Restart) */
K(NtQueryDirectoryFile) {
    Handle *h = h_get(a[0]);
    if (!h || h->type != H_FILE) return ST_INVALID_HANDLE;
    char mask[256] = "*";
    if (a[8]) astr(a[8], mask, sizeof mask);
    char name[256];
    i64 size;
    int dir;
    if (!dfile_next_entry(h->host, mask, name, sizeof name, &size, &dir)) { iosb(a[4], ST_NO_MORE_FILES, 0); return ST_NO_MORE_FILES; }
    u32 p = a[5];
    memset(P(p), 0, 0x40);
    u64 t = system_time();
    for (int i = 0; i < 4; i++) memcpy(P(p + 8 + i * 8), &t, 8);
    i64 alloc = (size + 2047) & ~2047ll;
    memcpy(P(p + 40), &size, 8);
    memcpy(P(p + 48), &alloc, 8);
    U32(p + 56) = dir ? 0x10 : 0x80;
    u32 nl = strlen(name);
    U32(p + 60) = nl;
    memcpy(P(p + 64), name, nl);
    iosb(a[4], ST_OK, 64 + nl);
    return ST_OK;
}
/* NtDeviceIoControlFile(Handle, Event, Apc, ApcCtx, IoStatusBlock*, Code, In*, InLen, Out*, OutLen) */
K(NtDeviceIoControlFile) {
    u32 code = a[5], out = a[8], olen = a[9];
    static u32 seen[64]; static int nseen;
    int known = 0;
    for (int i = 0; i < nseen; i++) if (seen[i] == code) known = 1;
    if (!known && nseen < 64) { seen[nseen++] = code; rt_log("device request 0x%08X (out %u bytes)", code, olen); }
    if (out && olen) memset(P(out), 0, olen);
    u32 info = 0;
    if (code == 0x00070000u && olen >= 24) {          /* IOCTL_DISK_GET_DRIVE_GEOMETRY: 8 GB, 512-byte sectors */
        u64 cyl = (8ull << 30) / 512;
        memcpy(P(out), &cyl, 8);
        U32(out + 8) = 12;                             /* FixedMedia */
        U32(out + 12) = 1; U32(out + 16) = 1; U32(out + 20) = 512;
        info = 24;
    } else if (code == 0x00074004u && olen >= 32) {   /* IOCTL_DISK_GET_PARTITION_INFO: a 750 MB partition */
        u64 start = 0x80000, len = 750ull << 20;
        memcpy(P(out), &start, 8); memcpy(P(out + 8), &len, 8);
        U32(out + 16) = 1; *(u8 *)P(out + 20) = 0x0C; *(u8 *)P(out + 22) = 1;
        info = 32;
    } else if (code == 0x00024024u && olen >= 24) {   /* IOCTL_CDROM_GET_DRIVE_GEOMETRY */
        u64 cyl = 3820000;
        memcpy(P(out), &cyl, 8);
        U32(out + 8) = 11; U32(out + 12) = 1; U32(out + 16) = 1; U32(out + 20) = 2048;
        info = 24;
    }
    iosb(a[4], ST_OK, info);
    return ST_OK;
}
K(NtFsControlFile) { iosb(a[4], ST_OK, 0); return ST_OK; }
K(NtDeleteFile) { UNUSED; return ST_OK; }
K(IoCreateSymbolicLink) {
    char l[160], t[160];
    astr(a[0], l, sizeof l);
    astr(a[1], t, sizeof t);
    disc_symlink(l, t);
    rt_log("drive: %s → %s", l, t);
    return ST_OK;
}
K(IoDeleteSymbolicLink) { UNUSED; return ST_OK; }
K(IoDismountVolume) { UNUSED; return ST_OK; }
K(IoDismountVolumeByName) { UNUSED; return ST_OK; }
/* NtOpenSymbolicLinkObject(Handle*, ObjectAttributes*), NtQuerySymbolicLinkObject(Handle, Target*, ReturnedLength*) */
K(NtOpenSymbolicLinkObject) {
    char n[256];
    obj_name(a[1], n, sizeof n);
    u32 h = h_new(H_LINK, NULL, 0);
    const char *s = n;
    if (!strncmp(s, "\\??\\", 4)) s += 4;
    snprintf(h_get(h)->link, sizeof h_get(h)->link, "%s", (s[0] | 0x20) == 'd' && s[1] == ':' ? "\\Device\\CdRom0" : "\\Device\\Harddisk0\\Partition1");
    U32(a[0]) = h;
    return ST_OK;
}
K(NtQuerySymbolicLinkObject) {
    Handle *h = h_get(a[0]);
    if (!h) return ST_INVALID_HANDLE;
    u32 s = a[1];
    u16 n = (u16)strlen(h->link);
    u16 max = *(u16 *)P(s + 2);
    if (max && n > max) n = max;
    memcpy(P(U32(s + 4)), h->link, n);
    *(u16 *)P(s) = n;
    if (a[2]) U32(a[2]) = n;
    return ST_OK;
}
/* IoCreateDevice(DriverObject, ExtensionSize, DeviceName*, DeviceType, Exclusive, DeviceObject**):
 * DEVICE_OBJECT is Type, Size, ReferenceCount, DriverObject, MountedOrSelfDevice, CurrentIrp, Flags,
 * DeviceExtension (0x18), DeviceType (0x1C), …; the extension follows it */
K(IoCreateDevice) {
    u32 o = A(guest_alloc(0x50 + a[1], 16, 0));
    if (!o) return ST_NO_MEMORY;
    *(u16 *)P(o) = 3;
    *(u16 *)P(o + 2) = 0x50;
    U32(o + 4) = 1;
    U32(o + 8) = a[0];
    U32(o + 0x0C) = o;
    U32(o + 0x14) = 0x80;                   /* DO_DEVICE_INITIALIZING */
    U32(o + 0x18) = a[1] ? o + 0x50 : 0;
    *(u8 *)P(o + 0x1C) = (u8)a[3];
    *(u8 *)P(o + 0x1E) = 1;                 /* StackSize */
    U32(o + 0x20) = 512;                    /* SectorSize */
    if (a[5]) U32(a[5]) = o;
    char n[128];
    astr(a[2], n, sizeof n);
    rt_log("device made: %s (type %u, extension %u bytes)", n[0] ? n : "(no name)", a[3], a[1]);
    return ST_OK;
}
K(IoDeleteDevice) { UNUSED; return 0; }
K(NtOpenDirectoryObject) { U32(a[0]) = h_new(H_OTHER, NULL, 0); return ST_OK; }
K(NtCreateDirectoryObject) { U32(a[0]) = h_new(H_OTHER, NULL, 0); return ST_OK; }

/* --- the system's settings */
/* ExQueryNonVolatileSetting(Index, Type*, Value*, ValueLength, ResultLength*) */
K(ExQueryNonVolatileSetting) {
    u32 v = 0;
    switch (a[0]) {
    case 0x7: v = 1; break;               /* language: English */
    case 0x8: v = 0; break;               /* video flags */
    case 0x9: v = 0; break;               /* audio: stereo */
    case 0x103: v = 0x00400100; break;    /* factory AV region: NTSC-M, 60 Hz */
    case 0x104: v = 1; break;             /* game region: North America */
    case 0xFFFF: {                        /* the whole EEPROM: zeros apart from the region (no keys) */
        memset(P(a[2]), 0, a[3]);
        if (a[3] >= 0x60) { U32(a[2] + 0x58) = 0x00400100; U32(a[2] + 0x2C) = 1; }
        if (a[1]) U32(a[1]) = 3;
        if (a[4]) U32(a[4]) = a[3];
        return ST_OK;
    }
    default: v = 0;
    }
    if (a[1]) U32(a[1]) = 4;    /* REG_DWORD */
    if (a[2] && a[3] >= 4) U32(a[2]) = v;
    if (a[4]) U32(a[4]) = 4;
    return ST_OK;
}
K(ExSaveNonVolatileSetting) { UNUSED; return ST_OK; }
K(HalReadSMBusValue) {
    /* (Address, Command, ReadWord, Value*): the SMC tells the AV pack (HDTV) and its version */
    u32 v = 0;
    if ((a[0] & 0xFE) == 0x20 && a[1] == 0x04) v = 0x06;
    if (a[3]) U32(a[3]) = v;
    return ST_OK;
}
K(HalWriteSMBusValue) { UNUSED; return ST_OK; }
K(HalReadWritePCISpace) {
    /* (Bus, Slot, Register, Buffer, Length, WritePCISpace) */
    if (getenv("XR_TRACE_PCI")) rt_log("pci: %s bus %u slot %u (device %u function %u) register 0x%02X, %u bytes", a[5] ? "write" : "read", a[0], a[1], a[1] & 31, (a[1] >> 5) & 7, a[2], a[4]);
    if (!a[5] && a[3]) memset(P(a[3]), 0, a[4]);
    return 0;
}
K(HalRegisterShutdownNotification) { UNUSED; return 0; }
K(HalIsResetOrShutdownPending) { UNUSED; return 0; }
K(HalEnableSecureTrayEject) { UNUSED; return 0; }
K(HalInitiateShutdown) { UNUSED; finish("exited", "the game shut the system down"); return 0; }
K(AvGetSavedDataAddress) { UNUSED; return 0; }
K(AvSetSavedDataAddress) { UNUSED; return 0; }
static u32 framebuffer;
K(AvSetDisplayMode) {
    /* (RegisterBase, Step, Mode, Format, Pitch, FrameBuffer) */
    gpu_display_mode(a[5], a[4], a[3]);
    if (a[5] != framebuffer) { framebuffer = a[5]; rt_log("video: display mode 0x%08X, format %u, pitch %u, frame buffer 0x%08X", a[2], a[3], a[4], a[5]); }
    return 0;
}
K(AvSendTVEncoderOption) {
    /* (RegisterBase, Option, Param, Result*): asked what the TV can do: NTSC-M 60 Hz on HDTV pack */
    if (!a[3]) return 0;
    if (a[1] == 0xF) U32(a[3]) = gpu_stat(1) & 1;   /* the field being shown: odd/even, one per vertical blank */
    else U32(a[3]) = 0x00400100 | 0x06;
    return 0;
}

/* --- strings and memory helpers */
K(RtlInitAnsiString) {
    u32 d = a[0], s = a[1];
    u16 n = s ? (u16)strlen((const char *)P(s)) : 0;
    *(u16 *)P(d) = n; *(u16 *)P(d + 2) = s ? n + 1 : 0; U32(d + 4) = s;
    return 0;
}
K(RtlInitUnicodeString) {
    u32 d = a[0], s = a[1];
    u16 n = 0;
    if (s) while (*(u16 *)P(s + n * 2)) n++;
    *(u16 *)P(d) = n * 2; *(u16 *)P(d + 2) = s ? n * 2 + 2 : 0; U32(d + 4) = s;
    return 0;
}
K(RtlCompareMemory) { u32 i = 0; const u8 *x = P(a[0]), *y = P(a[1]); while (i < a[2] && x[i] == y[i]) i++; return i; }
K(RtlCompareMemoryUlong) { u32 i = 0; while (i + 4 <= a[1] && U32(a[0] + i) == a[2]) i += 4; return i; }
K(RtlZeroMemory) { memset(P(a[0]), 0, a[1]); return 0; }
K(RtlFillMemory) { memset(P(a[0]), (int)(u8)a[2], a[1]); return 0; }
K(RtlFillMemoryUlong) { for (u32 i = 0; i + 4 <= a[1]; i += 4) U32(a[0] + i) = a[2]; return 0; }
K(RtlMoveMemory) { memmove(P(a[0]), P(a[1]), a[2]); return 0; }
static int str_cmp(u32 s1, u32 s2, int ci) {
    char x[512], y[512];
    astr(s1, x, sizeof x);
    astr(s2, y, sizeof y);
    return ci ? strcasecmp(x, y) : strcmp(x, y);
}
K(RtlEqualString) { return str_cmp(a[0], a[1], (int)a[2]) == 0; }
K(RtlCompareString) { return (u32)str_cmp(a[0], a[1], (int)a[2]); }
K(RtlCopyString) {
    u32 d = a[0], s = a[1];
    if (!s) { *(u16 *)P(d) = 0; return 0; }
    u16 n = *(u16 *)P(s), max = *(u16 *)P(d + 2);
    if (n > max) n = max;
    memcpy(P(U32(d + 4)), P(U32(s + 4)), n);
    *(u16 *)P(d) = n;
    return 0;
}
K(RtlUpperString) {
    u16 n = *(u16 *)P(a[1]);
    for (u16 i = 0; i < n; i++) { char c = *(char *)P(U32(a[1] + 4) + i); *(char *)P(U32(a[0] + 4) + i) = (c >= 'a' && c <= 'z') ? c - 32 : c; }
    *(u16 *)P(a[0]) = n;
    return 0;
}
K(RtlUpperChar) { char c = (char)a[0]; return (u32)(u8)((c >= 'a' && c <= 'z') ? c - 32 : c); }
K(RtlLowerChar) { char c = (char)a[0]; return (u32)(u8)((c >= 'A' && c <= 'Z') ? c + 32 : c); }
K(RtlUpcaseUnicodeChar) { u16 c = (u16)a[0]; return (c >= 'a' && c <= 'z') ? c - 32 : c; }
K(RtlDowncaseUnicodeChar) { u16 c = (u16)a[0]; return (c >= 'A' && c <= 'Z') ? c + 32 : c; }
/* RtlAnsiStringToUnicodeString(Dest*, Src*, Allocate) */
K(RtlAnsiStringToUnicodeString) {
    u16 n = *(u16 *)P(a[1]);
    if (a[2]) { U32(a[0] + 4) = A(guest_alloc(n * 2 + 2, 16, 0)); *(u16 *)P(a[0] + 2) = n * 2 + 2; }
    u16 max = *(u16 *)P(a[0] + 2);
    if (n * 2 > max) return 0x80000005u;
    for (u16 i = 0; i < n; i++) *(u16 *)P(U32(a[0] + 4) + i * 2) = *(u8 *)P(U32(a[1] + 4) + i);
    *(u16 *)P(a[0]) = n * 2;
    if (n * 2 + 2 <= max) *(u16 *)P(U32(a[0] + 4) + n * 2) = 0;
    return ST_OK;
}
K(RtlUnicodeStringToAnsiString) {
    u16 n = *(u16 *)P(a[1]) / 2;
    if (a[2]) { U32(a[0] + 4) = A(guest_alloc(n + 1, 16, 0)); *(u16 *)P(a[0] + 2) = n + 1; }
    u16 max = *(u16 *)P(a[0] + 2);
    if (n > max) return 0x80000005u;
    for (u16 i = 0; i < n; i++) { u16 c = *(u16 *)P(U32(a[1] + 4) + i * 2); *(u8 *)P(U32(a[0] + 4) + i) = c < 256 ? (u8)c : '?'; }
    *(u16 *)P(a[0]) = n;
    if (n + 1 <= max) *(u8 *)P(U32(a[0] + 4) + n) = 0;
    return ST_OK;
}
K(RtlFreeAnsiString) { UNUSED; return 0; }
K(RtlFreeUnicodeString) { UNUSED; return 0; }
/* RtlMultiByteToUnicodeN(Unicode*, MaxBytes, BytesInUnicode*, MultiByte*, BytesInMultiByte) */
K(RtlMultiByteToUnicodeN) {
    u32 n = a[4] < a[1] / 2 ? a[4] : a[1] / 2;
    for (u32 i = 0; i < n; i++) *(u16 *)P(a[0] + i * 2) = *(u8 *)P(a[3] + i);
    if (a[2]) U32(a[2]) = n * 2;
    return ST_OK;
}
/* RtlUnicodeToMultiByteN(MultiByte*, MaxBytes, BytesInMultiByte*, Unicode*, BytesInUnicode) */
K(RtlUnicodeToMultiByteN) {
    u32 n = a[4] / 2 < a[1] ? a[4] / 2 : a[1];
    for (u32 i = 0; i < n; i++) { u16 c = *(u16 *)P(a[3] + i * 2); *(u8 *)P(a[0] + i) = c < 256 ? (u8)c : '?'; }
    if (a[2]) U32(a[2]) = n;
    return ST_OK;
}
K(RtlNtStatusToDosError) {
    switch (a[0]) {
    case ST_OK: return 0;
    case ST_NAME_NOT_FOUND: return 2;
    case ST_PATH_NOT_FOUND: return 3;
    case ST_ACCESS_DENIED: return 5;
    case ST_INVALID_HANDLE: return 6;
    case ST_NO_MEMORY: return 8;
    case ST_END_OF_FILE: return 38;
    case ST_NO_MORE_FILES: return 18;
    case ST_NAME_COLLISION: return 183;
    case ST_TIMEOUT: return 1460;
    default: return 31;
    }
}
/* time fields: Year, Month, Day, Hour, Minute, Second, Milliseconds, Weekday (u16 each) */
K(RtlTimeToTimeFields) {
    i64 t;
    memcpy(&t, P(a[0]), 8);
    time_t s = (time_t)((t - 116444736000000000ll) / 10000000);
    struct tm tm;
    gmtime_r(&s, &tm);
    u16 *f = P(a[1]);
    f[0] = tm.tm_year + 1900; f[1] = tm.tm_mon + 1; f[2] = tm.tm_mday; f[3] = tm.tm_hour; f[4] = tm.tm_min; f[5] = tm.tm_sec;
    f[6] = (u16)((t / 10000) % 1000); f[7] = tm.tm_wday;
    return 0;
}
K(RtlTimeFieldsToTime) {
    u16 *f = P(a[0]);
    struct tm tm = {0};
    tm.tm_year = f[0] - 1900; tm.tm_mon = f[1] - 1; tm.tm_mday = f[2]; tm.tm_hour = f[3]; tm.tm_min = f[4]; tm.tm_sec = f[5];
    i64 t = (i64)timegm(&tm) * 10000000ll + 116444736000000000ll + f[6] * 10000ll;
    memcpy(P(a[1]), &t, 8);
    return 1;
}
/* structured exception handling: unwinding just drops the frames above the target */
K(RtlUnwind) {
    if (a[0]) *(u32 *)(cur_thread->kpcr) = a[0];
    return 0;
}
K(RtlGetCallersAddress) { if (a[0]) U32(a[0]) = 0; if (a[1]) U32(a[1]) = 0; return 0; }
K(RtlCaptureContext) { memset(P(a[0]), 0, 0x2CC); return 0; }
/* --- crypto (crypto.c) and the network PHY (no cable plugged in) */
K(XcSHAInit) { sha_init(P(a[0])); return 0; }
K(XcSHAUpdate) { sha_update(P(a[0]), P(a[1]), a[2]); return 0; }
K(XcSHAFinal) { sha_final(P(a[0]), P(a[1])); return 0; }
K(XcRC4Key) { rc4_key(P(a[0]), a[1], P(a[2])); return 0; }
K(XcRC4Crypt) { rc4_crypt(P(a[0]), a[1], P(a[2])); return 0; }
/* XcHMAC(Key, KeyLen, Data1, Len1, Data2, Len2, Digest) */
K(XcHMAC) { hmac_sha1(P(a[0]), a[1], P(a[2]), a[3], P(a[4]), a[5], P(a[6])); return 0; }
/* XcDESKeyParity(Key, Length): every byte gets odd parity in its low bit */
K(XcDESKeyParity) {
    u8 *k = P(a[0]);
    for (u32 i = 0; i < a[1]; i++) {
        u8 b = k[i] & 0xFE;
        int ones = __builtin_popcount(b);
        k[i] = b | !(ones & 1);
    }
    return 0;
}
K(PhyInitialize) { UNUSED; return ST_OK; }
K(PhyGetLinkState) { UNUSED; return 0; }   /* no link */
/* IoQueryVolumeInformation(FileObject, Class, Length, Info*, ReturnedLength*): like the Nt one */
K(IoQueryVolumeInformation) {
    u32 b[5] = {0, 0, a[3], a[2], a[1]};
    u32 io[2];
    b[1] = A(io);
    u64 r = k_NtQueryVolumeInformationFile(b);
    if (a[4]) U32(a[4]) = a[2];
    return r;
}
K(RtlRip) { char d[200]; snprintf(d, sizeof d, "the game failed a check: %s %s", a[1] ? (char *)P(a[1]) : "", a[2] ? (char *)P(a[2]) : ""); finish("crashed", d); return 0; }
K(RtlAssert) { char d[300]; snprintf(d, sizeof d, "assertion failed: %s (%s:%u)", (char *)P(a[0]), (char *)P(a[1]), a[2]); rt_log("%s", d); return 0; }

/* ------------------------------------------------------------------ data exports */
static u8 data_block[KORD_MAX][64];

u32 hle_data_export(int ord) {
    const char *n = NULL;
    for (int i = 0; i < KEXPORT_COUNT; i++) if (kexports[i].ord == ord) n = kexports[i].name;
    if (!n || ord >= KORD_MAX) return 0;
    u8 *d = data_block[ord];
    if (!strcmp(n, "XboxKrnlVersion")) { u16 v[4] = {1, 0, 5838, 1}; memcpy(d, v, 8); }
    else if (!strcmp(n, "XboxHardwareInfo")) { u32 f = 0x00000020; memcpy(d, &f, 4); d[4] = 0xA2; d[5] = 0xD4; }
    else if (!strcmp(n, "LaunchDataPage")) {
        /* as if the dashboard started the game: a launch page that says so (no launch data) */
        if (!launch_page_ptr) {
            u32 pg = A(guest_alloc(0x1000, 0x1000, 1));
            U32(pg) = 0xFFFFFFFFu;                 /* LDT_NONE */
            U32(pg + 4) = xbe.title_id;
            strcpy((char *)P(pg + 8), "\\Device\\CdRom0\\default.xbe");
            const char *lp = getenv("XBOX_RT_LAUNCH");   /* after a quick reboot: the page the game left */
            FILE *f = lp ? fopen(lp, "rb") : NULL;
            if (f) { if (fread(P(pg), 1, 4096, f) != 4096) rt_log("short launch page"); fclose(f); rt_log("launch page from the last boot: type %d", (int)U32(pg)); }
            launch_page_ptr = pg;
        }
        return A(&launch_page_ptr);
    }
    else if (!strcmp(n, "KeTickCount")) { /* kept up to date by the ticker thread */ }
    else if (!strcmp(n, "KeTimeIncrement")) { u32 v = 10000; memcpy(d, &v, 4); }
    else if (!strcmp(n, "HalDiskCachePartitionCount")) { u32 v = 3; memcpy(d, &v, 4); }
    else if (!strcmp(n, "KdDebuggerNotPresent")) d[0] = 1;
    else if (!strcmp(n, "XeImageFileName")) {
        static char img[] = "\\Device\\CdRom0\\default.xbe";
        u16 l = sizeof img - 1;
        memcpy(d, &l, 2); memcpy(d + 2, &l, 2);
        u32 p = A(img);
        memcpy(d + 4, &p, 4);
    } else if (!strcmp(n, "HalDiskModelNumber") || !strcmp(n, "HalDiskSerialNumber")) {
        static char s[] = "XBOXSTUDIO";
        u16 l = sizeof s - 1;
        memcpy(d + 8, &l, 2); memcpy(d + 10, &l, 2);
        u32 p = A(s);
        memcpy(d + 12, &p, 4);
        return A(d + 8);
    }
    /* everything else (the object types, the key exports, …): zeros */
    return A(d);
}

static void *ticker(void *arg) {
    (void)arg;
    u32 a = hle_data_export(156);   /* KeTickCount */
    while (!quitting) {
        if (a) U32(a) = tick_ms();
        usleep(1000);
    }
    return NULL;
}

/* ------------------------------------------------------------------ dispatch */
__attribute__((optimize("no-omit-frame-pointer")))
u64 hle_dispatch(u32 ord, u32 *args, u32 ecx, u32 edx) {
    game_ebp = *(u32 *)__builtin_frame_address(0);   /* the stub leaves ebp alone: the game's frame */
    if (ord >= KORD_MAX) return 0;
    note_call((int)ord);
    if (cur_thread) { cur_thread->in_call = (int)ord; cur_thread->call_from = args[-1]; cur_thread->call_ebp = game_ebp; }
    u32 buf[16];
    u32 *a = args;
    if (kinds[ord] == K_FAST) {
        /* fastcall: ecx, edx, then the stack */
        buf[0] = ecx;
        buf[1] = edx;
        for (int i = 0; i < 14; i++) buf[2 + i] = args[i];
        a = buf;
    }
    Handler h = handlers[ord];
    if (!h) { note_unimplemented((int)ord); return 0; }
    u64 r = h(a);
    if (cur_thread) cur_thread->in_call = -1;
    slice_point();
    return r;
}

static void reg(const char *name, Handler h) {
    for (int i = 0; i < KEXPORT_COUNT; i++)
        if (!strcmp(kexports[i].name, name)) { handlers[kexports[i].ord] = h; return; }
    fprintf(stderr, "kernel.c: no export named %s\n", name);
}
#define R(n) reg(#n, k_##n)

void kernel_init(void) {
    clock_gettime(CLOCK_MONOTONIC, &boot);
    for (int i = 0; i < KEXPORT_COUNT; i++) if (kexports[i].ord < KORD_MAX) kinds[kexports[i].ord] = kexports[i].kind;
    /* physical memory: 64 MB seen at 0x80000000 (cached) and again at 0xF0000000 (the write-combined view
     * the graphics driver uses), one memory behind both */
    int fd = memfd_create("xbox-ram", 0);
    ram_fd = fd;
    if (fd < 0 || ftruncate(fd, CONTIG_END - CONTIG_BASE)) rt_log("could not make the console's memory");
    void *m1 = mmap(P(CONTIG_BASE), CONTIG_END - CONTIG_BASE, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_SHARED | MAP_FIXED_NOREPLACE, fd, 0);
    void *m2 = mmap(P(0xF0000000u), CONTIG_END - CONTIG_BASE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED_NOREPLACE, fd, 0);
    if (m1 != P(CONTIG_BASE)) rt_log("could not map memory at 0x%08X", CONTIG_BASE);
    if (m2 != P(0xF0000000u)) rt_log("could not map the memory mirror at 0xF0000000");
    /* a spare megabyte after the 64 MB: the GPU and video readers (and Army Men's overlay at the very
     * top of memory) may read a row past the end */
    mmap(P(CONTIG_END), 1u << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    R(DbgPrint); R(RtlSprintf); R(RtlSnprintf); R(RtlVsprintf); R(RtlVsnprintf); R(DbgBreakPoint);
    R(KeBugCheck); R(KeBugCheckEx); R(HalReturnToFirmware); R(RtlRaiseException);
    R(KeQueryPerformanceCounter); R(KeQueryPerformanceFrequency); R(KeQuerySystemTime);
    R(KeQueryInterruptTime); R(KeDelayExecutionThread); R(KeStallExecutionProcessor); R(FscSetCacheSize); R(FscGetCacheSize); R(NtYieldExecution);
    R(KeGetCurrentIrql); R(KeRaiseIrqlToDpcLevel); R(KeRaiseIrqlToSynchLevel); R(KfRaiseIrql); R(KfLowerIrql); R(KeGetCurrentThread);
    R(ExAllocatePool); R(ExAllocatePoolWithTag); R(ExFreePool); R(ExQueryPoolBlockSize);
    R(MmAllocateContiguousMemory); R(MmAllocateContiguousMemoryEx); R(MmFreeContiguousMemory); R(MmPersistContiguousMemory);
    R(MmAllocateSystemMemory); R(MmFreeSystemMemory); R(MmGetPhysicalAddress); R(MmMapIoSpace); R(MmUnmapIoSpace);
    R(MmClaimGpuInstanceMemory); R(MmQueryAllocationSize); R(MmQueryAddressProtect); R(MmSetAddressProtect);
    R(MmLockUnlockBufferPages); R(MmLockUnlockPhysicalPage); R(MmQueryStatistics); R(MmDbgAllocateMemory);
    R(MmDbgFreeMemory); R(MmDbgQueryAvailablePages); R(MmIsAddressValid);
    R(NtAllocateVirtualMemory); R(NtFreeVirtualMemory); R(NtQueryVirtualMemory); R(NtProtectVirtualMemory);
    R(XeLoadSection); R(XeUnloadSection);
    R(KeInitializeEvent); R(KeSetEvent); R(KeResetEvent); R(KePulseEvent);
    R(KeInitializeSemaphore); R(KeReleaseSemaphore); R(KeInitializeMutant); R(KeReleaseMutant);
    R(KeWaitForSingleObject); R(KeWaitForMultipleObjects);
    R(NtCreateEvent); R(NtSetEvent); R(NtClearEvent); R(NtPulseEvent); R(NtCreateSemaphore); R(NtReleaseSemaphore);
    R(NtCreateMutant); R(NtReleaseMutant); R(NtWaitForSingleObject); R(NtWaitForSingleObjectEx);
    R(NtWaitForMultipleObjectsEx); R(NtSignalAndWaitForSingleObjectEx);
    R(RtlInitializeCriticalSection); R(RtlEnterCriticalSection); R(RtlEnterCriticalSectionAndRegion);
    R(RtlTryEnterCriticalSection); R(RtlLeaveCriticalSection); R(RtlLeaveCriticalSectionAndRegion);
    R(InterlockedCompareExchange); R(InterlockedDecrement); R(InterlockedIncrement); R(InterlockedExchange);
    R(InterlockedExchangeAdd); R(InterlockedPushEntrySList); R(InterlockedPopEntrySList); R(InterlockedFlushSList);
    R(PsCreateSystemThreadEx); R(PsCreateSystemThread); R(PsTerminateSystemThread);
    R(KeSetBasePriorityThread); R(KeSetPriorityThread); R(KeQueryBasePriorityThread); R(KeSetDisableBoostThread);
    R(KeAlertThread); R(KeAlertResumeThread); R(KeResumeThread); R(KeSuspendThread);
    R(NtResumeThread); R(NtSuspendThread); R(NtQueueApcThread);
    R(KeInitializeDpc); R(KeInsertQueueDpc); R(KeRemoveQueueDpc); R(KeInitializeTimerEx); R(KeSetTimer); R(KeSetTimerEx);
    R(KeCancelTimer); R(NtCreateTimer); R(NtSetTimerEx); R(NtCancelTimer);
    R(KeInitializeInterrupt); R(KeConnectInterrupt); R(KeDisconnectInterrupt); R(HalGetInterruptVector); R(KeSynchronizeExecution);
    R(ObReferenceObjectByHandle); R(ObReferenceObjectByName); R(ObfReferenceObject); R(ObfDereferenceObject);
    R(ObMakeTemporaryObject); R(NtClose); R(NtDuplicateObject);
    R(NtCreateFile); R(NtOpenFile); R(IoCreateFile); R(NtReadFile); R(NtWriteFile); R(NtFlushBuffersFile);
    R(NtQueryInformationFile); R(NtSetInformationFile); R(NtQueryFullAttributesFile); R(NtQueryVolumeInformationFile);
    R(NtQueryDirectoryFile); R(NtDeviceIoControlFile); R(NtFsControlFile); R(NtDeleteFile);
    R(IoCreateSymbolicLink); R(IoDeleteSymbolicLink); R(IoDismountVolume); R(IoDismountVolumeByName);
    R(IoCreateDevice); R(IoDeleteDevice); R(NtOpenSymbolicLinkObject); R(NtQuerySymbolicLinkObject); R(NtOpenDirectoryObject); R(NtCreateDirectoryObject);
    R(ExQueryNonVolatileSetting); R(ExSaveNonVolatileSetting); R(HalReadSMBusValue); R(HalWriteSMBusValue);
    R(HalReadWritePCISpace); R(HalRegisterShutdownNotification); R(HalIsResetOrShutdownPending);
    R(HalEnableSecureTrayEject); R(HalInitiateShutdown);
    R(AvGetSavedDataAddress); R(AvSetSavedDataAddress); R(AvSetDisplayMode); R(AvSendTVEncoderOption);
    R(RtlInitAnsiString); R(RtlInitUnicodeString); R(RtlCompareMemory); R(RtlCompareMemoryUlong); R(RtlZeroMemory);
    R(RtlFillMemory); R(RtlFillMemoryUlong); R(RtlMoveMemory); R(RtlEqualString); R(RtlCompareString); R(RtlCopyString);
    R(RtlUpperString); R(RtlUpperChar); R(RtlLowerChar); R(RtlUpcaseUnicodeChar); R(RtlDowncaseUnicodeChar);
    R(RtlAnsiStringToUnicodeString); R(RtlUnicodeStringToAnsiString); R(RtlFreeAnsiString); R(RtlFreeUnicodeString);
    R(RtlMultiByteToUnicodeN); R(RtlUnicodeToMultiByteN); R(RtlNtStatusToDosError);
    R(RtlTimeToTimeFields); R(RtlTimeFieldsToTime); R(RtlUnwind); R(RtlGetCallersAddress); R(RtlCaptureContext);
    R(RtlRip); R(RtlAssert);
    R(XcSHAInit); R(XcSHAUpdate); R(XcSHAFinal); R(XcRC4Key); R(XcRC4Crypt); R(XcHMAC); R(NtUserIoApcDispatcher); R(XcDESKeyParity);
    R(PhyInitialize); R(PhyGetLinkState); R(IoQueryVolumeInformation);
    pthread_t t;
    pthread_create(&t, NULL, ticker, NULL);
    pthread_create(&t, NULL, dpc_thread, NULL);
}

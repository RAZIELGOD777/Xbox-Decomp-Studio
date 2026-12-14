/* Xbox Studio native runtime: runs an original Xbox game's x86 code directly on the PC's CPU, in a
 * 32-bit Linux process, with the Xbox kernel replaced by our own implementation (kernel.c).
 * Written from scratch for Xbox Studio (MIT). No Microsoft code; no code from other emulators. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef int32_t i32;
typedef uint64_t u64;
typedef int64_t i64;

#define STDCALL __attribute__((stdcall))

/* NTSTATUS values the games look at */
#define ST_OK               0x00000000u
#define ST_TIMEOUT          0x00000102u
#define ST_PENDING          0x00000103u
#define ST_NO_MORE_FILES    0x80000006u
#define ST_UNSUCCESSFUL     0xC0000001u
#define ST_NOT_IMPLEMENTED  0xC0000002u
#define ST_INVALID_HANDLE   0xC0000008u
#define ST_INVALID_PARAM    0xC000000Du
#define ST_END_OF_FILE      0xC0000011u
#define ST_NO_MEMORY        0xC0000017u
#define ST_ACCESS_DENIED    0xC0000022u
#define ST_NAME_NOT_FOUND   0xC0000034u
#define ST_NAME_COLLISION   0xC0000035u
#define ST_PATH_NOT_FOUND   0xC000003Au

/* ---- the loaded game (main.c) */
typedef struct {
    u32 base, image_size, header_size, entry, kthunks, tls_dir;
    u32 d3d_build;     /* the Direct3D library's build number (0: none found) */
    u32 stack_size;
    char title[64];
    u32 title_id;
    int nsections;
    struct { u32 flags, va, vsize, raw, rsize; char name[16]; int loaded; } sec[64];
} Xbe;
extern Xbe xbe;
extern const char *game_path;      /* folder, .iso or .xbe the game came from */
extern const char *saves_dir;      /* where T:, U:, E: … live on the PC */
extern volatile int quitting;

/* ---- threads: each has its own Xbox processor block, reached through fs */
typedef struct KThreadInfo {
    u8 *kpcr;          /* KPCR + KPRCB, what fs points to */
    u8 *kthread;       /* KTHREAD/ETHREAD the game sees at fs:[0x28] */
    u8 *tls;           /* this thread's copy of the game's TLS data */
    u32 id;
    int ldt_entry;
    int live_slot;     /* in the sampler's list */
    u32 stack_hi;      /* top of its stack, for crash call traces */
    volatile u32 last_eip;   /* where the sampler last saw it in the game's code */
    volatile int in_call;    /* kernel export it is inside (ordinal), or -1 */
    volatile u32 call_from;  /* the game's return address for that call */
    volatile u32 call_ebp;   /* and the game's frame pointer then */
    volatile u32 samples;
    u32 apc[16][4];          /* user APCs waiting for an alertable wait: routine and 3 arguments */
    volatile int napc;
} KThreadInfo;
extern KThreadInfo *all_threads[64];
extern int n_threads;
void thread_setup_current(KThreadInfo *t, u32 stack_top, u32 stack_size);
u32 thread_start(u32 system_routine, u32 start_routine, u32 start_context, u32 *thread_id, int suspended);  /* → KTHREAD */
void kernel_thread_exited(u8 *kthread);
void thread_leaving(void);
void rt_reboot(const void *launch_page);

/* ---- the graphics chip (gpu.c) */
extern volatile u32 *gpu;            /* our view of its registers: no traps */
extern volatile u32 gpu_bytes;
void *gpu_thread(void *arg);
void gpu_update_pmc(void);
void gpu_summary(void);
extern volatile u8 *ac97;          /* our untrapped view of the AC97 registers */
/* ---- the audio processor (apu.c) */
extern volatile u32 *apu;          /* our untrapped view of its registers */
void apu_write(u32 off, u32 old);
void apu_tick(void);
void apu_summary(void);
void *apu_thread(void *arg);
void kernel_memory_summary(void);
u32 gpu_stat(int which);           /* 0 frames, 1 vblanks, 2 clears */
void gpu_display_mode(u32 fb, u32 pitch, u32 format);
void gpu_save_frame(void);
extern const char *frame_path, *live_path;   /* --frame: where the picture goes; --live: the studio's live view */
void kernel_interrupt(u32 vector);

/* one CPU: game code runs on one thread at a time, as on the Xbox. A thread holds the CPU while it
 * runs game code and lets go when it blocks (waits, sleeps, yields) or its time slice ends. */
void sha_init(void *ctx);
void sha_update(void *ctx, const u8 *p, u32 n);
void sha_final(void *ctx, u8 *out);
void hmac_sha1(const u8 *key, u32 klen, const u8 *d1, u32 n1, const u8 *d2, u32 n2, u8 *out);
void rc4_key(u8 *st, u32 klen, const u8 *key);
void rc4_crypt(u8 *st, u32 n, u8 *data);
void cpu_take(void);
void cpu_give(void);   /* run the game's handler for an interrupt, if it connected one */
extern __thread KThreadInfo *cur_thread;
int thread_count(void);

/* ---- reporting */
void note_call(int ord);
void note_unimplemented(int ord);
void note_file(const char *path, int found);
void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void finish(const char *status, const char *detail);   /* writes the report and exits */

/* ---- kernel (kernel.c) */
u64 hle_dispatch(u32 ord, u32 *args, u32 ecx, u32 edx);
u32 hle_data_export(int ord);   /* address of a data export, 0 when unknown */
void kernel_init(void);
u32 tick_ms(void);
u64 perf_counter(void);
void *guest_alloc(u32 size, u32 align, int contiguous);
void guest_free(u32 addr);

/* ---- files (disc.c) */
int disc_open(const char *game);                  /* the game's D: drive */
typedef struct DFile DFile;
DFile *dfile_open(const char *xpath, u32 disposition, int want_dir, u32 *status, int *created);
i64 dfile_read(DFile *f, void *buf, u32 len, i64 off);
i64 dfile_write(DFile *f, const void *buf, u32 len, i64 off);
i64 dfile_size(DFile *f);
int dfile_is_dir(DFile *f);
int dfile_set_size(DFile *f, i64 size);
void dfile_close(DFile *f);
int dfile_next_entry(DFile *dir, const char *pattern, char *name, int namesz, i64 *size, int *is_dir);
void disc_symlink(const char *link, const char *target);

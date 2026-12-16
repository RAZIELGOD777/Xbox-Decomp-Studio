/* Per-game patches: small changes to a game's own data, made from the 60 Hz vertical blank.
 *
 * Black (45410083, USA, entry 0x25A3F): its films (logos, the attract film, the opening credits)
 * end on a press of A or Start, and with XR_SKIP_INTROS=1 the logos and the film after pressing
 * Start end by themselves. The film player's layout (game object 0x2D45F0, front end +0x20220,
 * film player +0x4C: name +0x84, state +0x1A8, stop +0x1B9; current film +0x2042C; film table
 * 0x29D9C0, 12-byte entries, "behind a menu" byte +8) comes from TGP482's BLACK-XBERecomp
 * (src/game/layout.h, src/game/hooks.cpp; MIT, Copyright (c) 2026 TGP482).
 *
 * Guest memory is read and written through process_vm_readv/writev on ourselves, so an address
 * that is not mapped (or is a trapped device page) just fails instead of faulting. */
#define _GNU_SOURCE
#include "xbox.h"
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>
#include <unistd.h>

u32 usb_pad_buttons(void);   /* usb.c: bit 0 A, bit 1 Start (any pressure) */

static int rd(u32 va, void *out, u32 n) {
    struct iovec l = {out, n}, r = {(void *)(uintptr_t)va, n};
    return va && process_vm_readv(getpid(), &l, 1, &r, 1, 0) == (ssize_t)n;
}
static int wr(u32 va, const void *in, u32 n) {
    struct iovec l = {(void *)in, n}, r = {(void *)(uintptr_t)va, n};
    return va && process_vm_writev(getpid(), &l, 1, &r, 1, 0) == (ssize_t)n;
}
static u32 r32(u32 va) { u32 v = 0; return rd(va, &v, 4) ? v : 0; }

/* ---- Black ---- */
#define BLACK_GAME          0x2D45F0u
#define BLACK_FRONT_END     0x20220u
#define BLACK_FILM_PLAYER   0x4Cu
#define BLACK_CURRENT_FILM  0x2042Cu
#define BLACK_FILM_TABLE    0x29D9C0u
#define BLACK_FILM_ENTRY    12u
#define BLACK_BEHIND_MENU   8u
#define BLACK_FILMS         27u
#define FILM_NAME           0x84u
#define FILM_STATE          0x1A8u
#define FILM_STOP           0x1B9u
#define FILM_PLAYING        0x1Cu      /* the last playing state */

static void black_vblank(void) {
    static int held = 1, skip = -1;
    static u32 logged_film = ~0u;
    if (skip < 0) skip = getenv("XR_SKIP_INTROS") && atoi(getenv("XR_SKIP_INTROS")) != 0;
    u32 b = usb_pad_buttons();
    int down = b != 0, pressed = down && !held;
    held = down;

    u32 game = r32(BLACK_GAME);
    if (!game) return;
    u32 player = game + BLACK_FRONT_END + BLACK_FILM_PLAYER;
    u32 film = r32(game + BLACK_CURRENT_FILM), state = r32(player + FILM_STATE);
    u8 behind = 0;
    if (film < BLACK_FILMS) rd(BLACK_FILM_TABLE + film * BLACK_FILM_ENTRY + BLACK_BEHIND_MENU, &behind, 1);
    if (behind || state < 2 || state > FILM_PLAYING) return;
    char name[9] = {0};
    if (!rd(player + FILM_NAME, name, 8)) return;
    int intro = !strncmp(name, "LO_", 3) || !strncmp(name, "02_", 3);
    if (pressed || (skip && intro)) {
        u8 one = 1;
        if (wr(player + FILM_STOP, &one, 1) && logged_film != film) {
            logged_film = film;
            rt_log("patch: Black film %u (%s) ends (%s)", film, name, pressed ? "press" : "skip intros");
        }
    }
}

/* called from the GPU thread at every vertical blank */
void patches_vblank(void) {
    static int which = -1;
    if (which < 0) {
        which = 0;
        if (getenv("XR_NO_PATCHES")) return;
        if (xbe.title_id == 0x45410083u && xbe.entry == 0x25A3Fu) which = 1;
        if (which) rt_log("patch: game patches on for %s", xbe.title);
    }
    if (which == 1) black_vblank();
}

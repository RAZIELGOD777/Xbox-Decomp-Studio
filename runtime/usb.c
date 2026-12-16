/* USB: the first OHCI host controller (registers at 0xFED00000, IRQ 1) with an Xbox gamepad plugged
 * into its root hub, as the console's player 1 port.
 *
 * Every game carries its own USB stack (host controller driver, USB driver, the XID gamepad driver
 * behind XInputGetState), which drives the controller the way the OHCI 1.0 specification describes:
 * operational registers; a memory block (the HCCA) with the 32 periodic list heads, the frame number
 * and the done queue; lists of endpoint descriptors (ED) each with a queue of transfer descriptors
 * (TD). Here a thread plays the controller: once a millisecond it counts a frame and works through
 * the lists, the gamepad answering what is sent to it. Written from the OHCI specification and
 * public descriptions of the Xbox gamepad (XID) protocol.
 *
 * Input comes from a 32-byte file the studio writes (--input: "XRIN", sequence, the XID report's
 * buttons, triggers and sticks) or, for tests, XR_PRESS=button@seconds[+held],… */
#include "xbox.h"
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

volatile u32 *usbr;                       /* the registers, our untrapped view */
const char *input_path;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int trace = -1;
#define TR(...) do { if (trace > 0) { trace--; rt_log(__VA_ARGS__); } } while (0)

/* the controller's memory access. Games hand it physical addresses (MmGetPhysicalAddress); for the
 * game image, which here is its own memory and not part of physical RAM, that is the address itself */
static inline u8 *mem(u32 pa) {
    if (pa >= xbe.base && pa < xbe.base + xbe.image_size) return (u8 *)(uintptr_t)pa;
    return (u8 *)(uintptr_t)(0x80000000u | (pa & 0x03FFFFFFu));
}
static inline u32 rd32(u32 pa) { u32 v; memcpy(&v, mem(pa), 4); return v; }
static inline void wr32(u32 pa, u32 v) { memcpy(mem(pa), &v, 4); }

enum {
    REV = 0x00, CONTROL = 0x04, CMDSTATUS = 0x08, INTSTATUS = 0x0C, INTENABLE = 0x10, INTDISABLE = 0x14,
    HCCA = 0x18, PERIODCUR = 0x1C, CTRLHEAD = 0x20, CTRLCUR = 0x24, BULKHEAD = 0x28, BULKCUR = 0x2C,
    DONEHEAD = 0x30, FMINTERVAL = 0x34, FMREMAINING = 0x38, FMNUMBER = 0x3C, PERIODICSTART = 0x40,
    LSTHRESHOLD = 0x44, RHDESCA = 0x48, RHDESCB = 0x4C, RHSTATUS = 0x50, RHPORT = 0x54,
};
#define R(o) usbr[(o) / 4]
#define NPORTS 4
#define PAD_PORT 2                         /* root port 3: the console's player 1 */

/* interrupt status bits */
enum { SO = 1, WDH = 2, SF = 4, RD = 8, UE = 16, FNO = 32, RHSC = 64, OC = 1u << 30, MIE = 1u << 31 };

static u32 inten;                          /* HcInterruptEnable/Disable read back the same mask */
static u32 port[NPORTS];                   /* root hub port status (connect, enable, … and changes) */
static u32 done_head, done_delay = 7;      /* the done queue not yet written to the HCCA */
static u32 frames, irqs, tds, reports;

/* ---- the devices: the controller's built-in hub on root port 3, the gamepad (XID) on its port 1.
 * Descriptors as Microsoft's controller ("Duke") gives them: vendor 0x045E, product 0x0202. */
static const u8 pad_dev_desc[18] = {18, 1, 0x10, 0x01, 0, 0, 0, 64, 0x5E, 0x04, 0x02, 0x02, 0x00, 0x01, 0, 0, 0, 1};
static const u8 pad_cfg_desc[32] = {
    9, 2, 32, 0, 1, 1, 0, 0x80, 50,                    /* configuration: 1 interface, 100 mA */
    9, 4, 0, 0, 2, 0x58, 0x42, 0, 0,                   /* interface: class 0x58 (XID), subclass 0x42 */
    7, 5, 0x81, 3, 32, 0, 4,                           /* endpoint 1 IN, interrupt, 32 bytes, every 4 ms */
    7, 5, 0x02, 3, 32, 0, 4,                           /* endpoint 2 OUT, interrupt (rumble) */
};
static const u8 xid_desc[16] = {16, 0x42, 0x00, 0x01, 1, 1, 20, 6, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
static const u8 caps_in[20] = {0x00, 0x14, 0xFF, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                               0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
static const u8 caps_out[6] = {0x00, 0x06, 0xFF, 0xFF, 0xFF, 0xFF};
/* a full-speed hub with 3 ports (the gamepad, two memory card slots), one status-change endpoint */
static const u8 hub_dev_desc[18] = {18, 1, 0x10, 0x01, 9, 0, 0, 8, 0x5E, 0x04, 0x01, 0x00, 0x00, 0x01, 0, 0, 0, 1};
static const u8 hub_cfg_desc[25] = {
    9, 2, 25, 0, 1, 1, 0, 0xE0, 50,                    /* configuration: self powered */
    9, 4, 0, 0, 1, 9, 0, 0, 0,                         /* interface: class 9 (hub) */
    7, 5, 0x81, 3, 1, 0, 0xFF,                         /* endpoint 1 IN, interrupt, 1 byte */
};
static const u8 hub_class_desc[9] = {9, 0x29, 3, 0x00, 0x00, 50, 100, 0x00, 0xFF};
#define HUB_PORTS 3
enum { HUB, PAD, NDEV };
typedef struct {
    int address, config, pending_address;
    u8 reply[64]; int nreply, sent;        /* control transfer: what the data stage returns */
} Dev;
static Dev dev[NDEV];
static u32 hub_port[HUB_PORTS];            /* wPortStatus | wPortChange << 16 (USB 1.1 chapter 11) */
static struct {
    u8 report[20];                         /* the latest input report */
    int report_new;                        /* changed since the game last took it */
    u8 rumble[6];
} pad;

static int present(int d) {
    if (d == HUB) return (port[PAD_PORT] & 2) != 0;                   /* root port 3 enabled */
    return present(HUB) && dev[HUB].config && (hub_port[0] & 2);      /* hub port 1 enabled */
}
static void dev_reset(int d) { dev[d].address = 0; dev[d].config = 0; dev[d].pending_address = -1; dev[d].nreply = dev[d].sent = 0; }

/* the input: 20-byte XID report. Buttons (byte 2): d-pad up 1, down 2, left 4, right 8, start 16,
 * back 32, left stick 64, right stick 128; bytes 4-11: A B X Y black white (0-255), left and right
 * triggers; 12-19: left stick x y, right stick x y (signed 16-bit, up is positive) */
static void set_report(const u8 *r) {
    if (memcmp(pad.report, r, 20)) { memcpy(pad.report, r, 20); pad.report_new = 1; }
}
/* for game patches (patches.c): bit 0 A pressed, bit 1 Start */
u32 usb_pad_buttons(void) { return (pad.report[4] > 0x20 ? 1u : 0u) | ((pad.report[2] & 16) ? 2u : 0u); }
static struct { char name[8]; int byte, mask; } names[] = {
    {"up", 2, 1}, {"down", 2, 2}, {"left", 2, 4}, {"right", 2, 8}, {"start", 2, 16}, {"back", 2, 32},
    {"ls", 2, 64}, {"rs", 2, 128}, {"a", 4, 0}, {"b", 5, 0}, {"x", 6, 0}, {"y", 7, 0}, {"black", 8, 0},
    {"white", 9, 0}, {"lt", 10, 0}, {"rt", 11, 0},
};
static void scripted_input(double t, u8 *r) {
    const char *e = getenv("XR_PRESS");
    while (e && *e) {
        char nm[16]; double at = 0, held = 0.15; int n = 0;
        if (sscanf(e, "%15[a-z]@%lf%n", nm, &at, &n) < 2) break;
        e += n;
        if (*e == '+') { char *end; held = strtod(e + 1, &end); e = end; }
        if (*e == ',') e++;
        if (t < at || t >= at + held) continue;
        for (unsigned i = 0; i < sizeof names / sizeof names[0]; i++)
            if (!strcmp(nm, names[i].name)) { if (names[i].mask) r[names[i].byte] |= (u8)names[i].mask; else r[names[i].byte] = 0xFF; }
    }
}
static void poll_input(double t) {
    u8 r[20] = {0x00, 0x14};
    static u8 *in;
    if (input_path && !in) {
        int fd = open(input_path, O_RDONLY);
        if (fd >= 0) { void *m = mmap(NULL, 32, PROT_READ, MAP_SHARED, fd, 0); close(fd); if (m != MAP_FAILED) in = m; }
    }
    if (in && !memcmp(in, "XRIN", 4)) memcpy(r + 2, in + 8, 18);
    scripted_input(t, r);
    set_report(r);
}

/* a control request (the 8-byte SETUP packet) to device d */
static void setup(int d, const u8 *s) {
    u8 type = s[0], req = s[1];
    u16 value = (u16)(s[2] | s[3] << 8), index = (u16)(s[4] | s[5] << 8), len = (u16)(s[6] | s[7] << 8);
    Dev *v = &dev[d];
    v->nreply = 0; v->sent = 0;
    const u8 *src = NULL; int n = 0;
    static u8 tmp[8];
    if (type == 0x80 && req == 6) {                                  /* GET_DESCRIPTOR */
        if (value >> 8 == 1) { src = d == HUB ? hub_dev_desc : pad_dev_desc; n = 18; }
        else if (value >> 8 == 2) { src = d == HUB ? hub_cfg_desc : pad_cfg_desc; n = d == HUB ? (int)sizeof hub_cfg_desc : (int)sizeof pad_cfg_desc; }
    } else if (type == 0x80 && req == 0) { tmp[0] = d == HUB ? 1 : 0; tmp[1] = 0; src = tmp; n = 2; }   /* GET_STATUS */
    else if (type == 0x80 && req == 8) { tmp[0] = (u8)v->config; src = tmp; n = 1; }                    /* GET_CONFIGURATION */
    else if (type == 0x00 && req == 5) v->pending_address = value & 0x7F;                               /* SET_ADDRESS: after the status stage */
    else if (type == 0x00 && req == 9) v->config = value & 0xFF;                                        /* SET_CONFIGURATION */
    else if (d == HUB) {
        int p = index - 1;
        if (type == 0xA0 && req == 6) { src = hub_class_desc; n = sizeof hub_class_desc; }            /* hub descriptor */
        else if (type == 0xA0 && req == 0) { memset(tmp, 0, 4); src = tmp; n = 4; }                    /* hub status */
        else if (type == 0xA3 && req == 0 && p >= 0 && p < HUB_PORTS) {                               /* port status */
            tmp[0] = (u8)hub_port[p]; tmp[1] = (u8)(hub_port[p] >> 8); tmp[2] = (u8)(hub_port[p] >> 16); tmp[3] = (u8)(hub_port[p] >> 24);
            src = tmp; n = 4;
        } else if (type == 0x23 && (req == 3 || req == 1) && p >= 0 && p < HUB_PORTS) {               /* SET / CLEAR_FEATURE */
            u32 *ps = &hub_port[p];
            if (req == 3) {
                if (value == 8) { *ps |= 1u << 8; if (p == 0 && !(*ps & 1)) *ps |= 1 | 1u << 16; }  /* power: the pad shows up */
                else if (value == 4 && (*ps & 1)) { *ps |= 2 | 1u << 20; if (p == 0) dev_reset(PAD); }   /* reset: done at once */
                else if (value == 2) *ps |= 4;
            } else {
                if (value == 1) *ps &= ~2u;
                else if (value == 2) *ps &= ~4u;
                else if (value == 8) *ps &= ~0x103u;
                else if (value >= 16 && value <= 20) *ps &= ~(1u << value);                         /* C_PORT_*: bit 16+ */
            }
        }
    } else {
        if (type == 0xC1 && req == 6 && value == 0x4200) { src = xid_desc; n = sizeof xid_desc; }       /* XID descriptor */
        else if (type == 0xC1 && req == 1) {                                                            /* XID capabilities */
            if (value == 0x0100) { src = caps_in; n = sizeof caps_in; } else if (value == 0x0200) { src = caps_out; n = sizeof caps_out; }
        } else if (type == 0xA1 && req == 1) { src = pad.report; n = 20; }                             /* HID GET_REPORT */
    }
    TR("usb: %s: request %02X %02X value %04X index %04X length %u -> %d bytes", d == HUB ? "hub" : "pad", type, req, value, index, len, n);
    if (src) { if (n > len) n = len; memcpy(v->reply, src, (size_t)n); v->nreply = n; }
}

/* the bytes of a TD's buffer: from CBP to BE inclusive, which may cross into a second page */
static u32 td_len(u32 cbp, u32 be) {
    if (!cbp) return 0;
    if ((cbp & ~0xFFFu) == (be & ~0xFFFu)) return be - cbp + 1;
    return (0x1000 - (cbp & 0xFFF)) + (be & 0xFFF) + 1;
}
static u32 td_addr(u32 cbp, u32 be, u32 i) {   /* byte i of the buffer */
    u32 first = 0x1000 - (cbp & 0xFFF);
    return i < first ? cbp + i : (be & ~0xFFFu) + (i - first);
}

/* one TD; returns 1 when it is finished (moved to the done queue), 2 finished with an error, 0 to
 * leave it (NAK), -1 when no device answers */
enum { CC_OK = 0, CC_STALL = 4, CC_NO_RESPONSE = 5, CC_UNDERRUN = 9, CC_NOT_ACCESSED = 15 };
static int do_td(u32 ed, u32 td) {
    u32 e0 = rd32(ed), fa = e0 & 0x7F, en = (e0 >> 7) & 15, dir_ed = (e0 >> 11) & 3;
    u32 t0 = rd32(td), cbp = rd32(td + 4), be = rd32(td + 12);
    u32 dp = dir_ed == 1 ? 1 : dir_ed == 2 ? 2 : (t0 >> 19) & 3;   /* 0 SETUP, 1 OUT, 2 IN */
    u32 len = td_len(cbp, be), moved = 0, cc = CC_OK;
    int d = -1;
    for (int i = 0; i < NDEV; i++) if (present(i) && (u32)dev[i].address == fa) { d = i; break; }
    if (d < 0) return -1;
    Dev *v = &dev[d];
    if (en == 0) {
        if (dp == 0) {
            u8 s[8] = {0};
            for (u32 i = 0; i < 8 && i < len; i++) s[i] = *mem(td_addr(cbp, be, i));
            setup(d, s);
            moved = len;
        } else if (dp == 2) {
            u32 n = (u32)(v->nreply - v->sent);
            if (n > len) n = len;
            for (u32 i = 0; i < n; i++) *mem(td_addr(cbp, be, i)) = v->reply[v->sent + i];
            v->sent += (int)n;
            moved = n;
            if (!len && v->pending_address >= 0) { v->address = v->pending_address; v->pending_address = -1; }   /* status stage */
        } else {
            if (d == PAD) for (u32 i = 0; i < len && i < 6; i++) pad.rumble[i] = *mem(td_addr(cbp, be, i));
            moved = len;
        }
    } else if (en == 1 && dp == 2 && d == HUB) {                     /* hub: which ports changed */
        u8 bits = 0;
        for (int p = 0; p < HUB_PORTS; p++) if (hub_port[p] >> 16) bits |= (u8)(2 << p);
        if (!bits || !len) return 0;
        *mem(cbp) = bits;
        moved = 1;
    } else if (en == 1 && dp == 2 && d == PAD) {
        if (!pad.report_new) return 0;                               /* nothing new: NAK, ask again later */
        u32 n = len < 20 ? len : 20;
        for (u32 i = 0; i < n; i++) *mem(td_addr(cbp, be, i)) = pad.report[i];
        pad.report_new = 0;
        moved = n;
        reports++;
        if (getenv("XR_TRACE_INPUT")) rt_log("usb: input report %u: buttons %02X, A %02X B %02X X %02X Y %02X", reports, pad.report[2], pad.report[4], pad.report[5], pad.report[6], pad.report[7]);
    } else if (en == 2 && dp == 1 && d == PAD) {
        for (u32 i = 0; i < len && i < 6; i++) pad.rumble[i] = *mem(td_addr(cbp, be, i));
        moved = len;
    } else cc = CC_STALL;
    tds++;
    /* the TD is done: condition code, buffer pointer (0 when all of it moved), into the done queue */
    if (cc == CC_OK && moved < len && !(t0 & (1u << 18))) cc = CC_UNDERRUN;
    t0 = (t0 & 0x0FFFFFFFu & ~(3u << 26)) | cc << 28;
    t0 = (t0 & ~(3u << 24)) | (2u | (((t0 >> 24) & 1) ^ 1)) << 24;  /* data toggle from the TD, flipped */
    wr32(td, t0);
    wr32(td + 4, moved >= len ? 0 : cbp + moved);
    TR("usb: TD %08X (address %u endpoint %u, %s) buffer %08X, %u of %u bytes, condition %u", td, fa, en,
       dp == 0 ? "setup" : dp == 1 ? "out" : "in", cbp, moved, len, cc);
    return cc == CC_OK ? 1 : 2;
}

static void retire(u32 ed, u32 td, int halt) {
    u32 next = rd32(td + 8) & ~0xFu, head = rd32(ed + 8);
    u32 carry = head & 2;
    wr32(ed + 8, next | carry | (halt ? 1 : 0));
    u32 di = (rd32(td) >> 21) & 7;
    wr32(td + 8, done_head);
    done_head = td;
    if (di < done_delay) done_delay = di;
}

/* one list of EDs; control/bulk lists remember where they were (current pointers) — here they are
 * simply worked through from the head each frame */
static int run_list(u32 ed, int periodic) {
    int work = 0;
    for (int guard = 0; ed && guard < 64; guard++) {
        u32 e0 = rd32(ed), tail = rd32(ed + 4) & ~0xFu, head = rd32(ed + 8);
        if (!(e0 & (1u << 14)) && !(head & 1) && !(e0 & (1u << 15))) {   /* not skipped, not halted, general TDs */
            for (int k = 0; k < 16 && (head & ~0xFu) != tail; k++) {
                u32 td = head & ~0xFu;
                int r = do_td(ed, td);
                if (r == 0) break;                                       /* NAK */
                if (r < 0) {                                             /* no device: device not responding */
                    wr32(td, (rd32(td) & 0x0FFFFFFFu) | (u32)CC_NO_RESPONSE << 28);
                    retire(ed, td, 1);
                    work = 1;
                    break;
                }
                retire(ed, td, r == 2);
                work = 1;
                head = rd32(ed + 8);
                if (head & 1) break;
                if (periodic) break;                                     /* one packet a frame */
            }
        }
        ed = rd32(ed + 12) & ~0xFu;
    }
    return work;
}

static void raise(u32 bits) { R(INTSTATUS) |= bits; }

static void reset_controller(void) {
    R(CONTROL) = 0; R(INTSTATUS) = 0; inten = 0; R(INTENABLE) = R(INTDISABLE) = 0;
    R(HCCA) = 0; R(CTRLHEAD) = R(CTRLCUR) = R(BULKHEAD) = R(BULKCUR) = R(PERIODCUR) = R(DONEHEAD) = 0;
    R(FMINTERVAL) = 0x27782EDF; R(FMNUMBER) = 0; R(PERIODICSTART) = 0; R(LSTHRESHOLD) = 0x628;
    R(RHDESCA) = NPORTS | 1u << 9 | 1u << 24;          /* 4 ports, no power switching, 2 ms power-on */
    R(RHDESCB) = 0; R(RHSTATUS) = 0;
    done_head = 0; done_delay = 7;
    dev_reset(HUB); dev_reset(PAD);
    memset(hub_port, 0, sizeof hub_port);
    for (int i = 0; i < NPORTS; i++) port[i] = 1u << 8;                /* powered */
    port[PAD_PORT] |= 1 | 1u << 16;                                    /* the pad: connected (and changed) */
}
static void publish_ports(void) { for (int i = 0; i < NPORTS; i++) R(RHPORT + 4 * i) = port[i]; }

/* a write the game made (from the trap; the register already holds the written value) */
void usb_write(u32 off, u32 v, u32 old) {
    if (trace < 0) trace = getenv("XR_TRACE_USB") ? atoi(getenv("XR_TRACE_USB")) : 0;
    pthread_mutex_lock(&lock);
    switch (off) {
    case CMDSTATUS:
        R(CMDSTATUS) = (old | v) & ~1u;
        if (v & 1) { reset_controller(); TR("usb: controller reset"); }
        break;
    case INTSTATUS: R(INTSTATUS) = old & ~v; TR("usb: interrupt status %08X cleared -> %08X", v, R(INTSTATUS)); break;   /* write 1 to clear */
    case INTENABLE: inten |= v; R(INTENABLE) = R(INTDISABLE) = inten; TR("usb: interrupts enabled %08X -> %08X", v, inten); break;
    case INTDISABLE: inten &= ~v; R(INTENABLE) = R(INTDISABLE) = inten; TR("usb: interrupts disabled %08X -> %08X", v, inten); break;
    case REV: case PERIODCUR: case DONEHEAD: case FMREMAINING: case FMNUMBER: R(off) = old; break;
    case CONTROL: TR("usb: control %08X (state %u, lists %s%s%s)", v, (v >> 6) & 3, v & 4 ? "periodic " : "", v & 16 ? "control " : "", v & 32 ? "bulk" : ""); break;
    case RHSTATUS: R(RHSTATUS) = old & ~(v & (1u << 17)); break;
    default:
        if (off >= RHPORT && off < RHPORT + 4 * NPORTS) {
            int i = (int)(off - RHPORT) / 4;
            u32 p = port[i];
            if (v & 1) p &= ~2u;                                       /* clear port enable */
            if ((v & 2) && (p & 1)) p |= 2;                            /* set port enable */
            if (v & 4) p |= 4;                                         /* suspend */
            if (v & 8) p &= ~4u;
            if ((v & 16) && (p & 1)) {                                 /* reset: done at once, port enabled */
                p |= 2 | 1u << 20; p &= ~16u;
                if (i == PAD_PORT) { dev_reset(HUB); memset(hub_port, 0, sizeof hub_port); }
                raise(RHSC);
                TR("usb: port %d reset", i + 1);
            }
            if (v & (1u << 8)) p |= 1u << 8;
            p &= ~(v & 0x001F0000u);                                   /* changes: write 1 to clear */
            TR("usb: port %d write %08X: %08X -> %08X", i + 1, v, port[i], p);
            port[i] = p;
            publish_ports();
        }
    }
    pthread_mutex_unlock(&lock);
}

static u64 now_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (u64)t.tv_sec * 1000000u + (u64)t.tv_nsec / 1000u; }

void *usb_thread(void *arg) {
    (void)arg;
    if (!usbr) return NULL;
    if (trace < 0) trace = getenv("XR_TRACE_USB") ? atoi(getenv("XR_TRACE_USB")) : 0;
    KThreadInfo *t = calloc(1, sizeof *t);
    thread_setup_current(t, 0, 0);
    pthread_mutex_lock(&lock);
    reset_controller();
    R(REV) = 0x10;
    publish_ports();
    pthread_mutex_unlock(&lock);
    u64 start = now_us(), next = start + 1000;
    int announced = 0;
    while (!quitting) {
        u64 now = now_us();
        if (now < next) { usleep((useconds_t)(next - now)); continue; }
        next += 1000;
        if (now > next + 100000) next = now + 1000;
        pthread_mutex_lock(&lock);
        u32 ctl = R(CONTROL);
        if (((ctl >> 6) & 3) == 2) {                                   /* operational */
            frames++;
            u32 fn = (R(FMNUMBER) + 1) & 0xFFFF;
            R(FMNUMBER) = fn;
            R(FMREMAINING) = R(FMINTERVAL) & 0x3FFF;
            u32 hcca = R(HCCA) & ~0xFFu;
            poll_input((double)(now - start) / 1e6);
            if (hcca) {
                *(u16 *)mem(hcca + 0x80) = (u16)fn;
                *(u16 *)mem(hcca + 0x82) = 0;
                if (ctl & 4) { u32 ed = rd32(hcca + 4 * (fn & 31)); R(PERIODCUR) = ed; run_list(ed, 1); }
                if ((ctl & 16) && R(CTRLHEAD)) { if (run_list(R(CTRLHEAD), 0)) {} R(CMDSTATUS) &= ~2u; }
                if ((ctl & 32) && R(BULKHEAD)) { run_list(R(BULKHEAD), 0); R(CMDSTATUS) &= ~4u; }
                /* the done queue goes out when its delay is up and the last one was taken */
                if (done_head && done_delay != 7) {
                    if (done_delay) done_delay--;
                    else if (!(R(INTSTATUS) & WDH)) {
                        TR("usb: done queue %08X handed back (frame %u)", done_head, fn);
                        wr32(hcca + 0x84, done_head | ((R(INTSTATUS) & inten & ~WDH) ? 1 : 0));
                        R(DONEHEAD) = 0;
                        done_head = 0; done_delay = 7;
                        raise(WDH);
                    }
                } else if (done_head && !(R(INTSTATUS) & WDH)) {
                    /* delay 7: no interrupt asked for, but it still has to be handed back sometime */
                    wr32(hcca + 0x84, done_head); done_head = 0; raise(WDH);
                }
            }
            raise(SF);
            if (!announced && (port[PAD_PORT] & (1u << 16))) { raise(RHSC); announced = 1; }
        }
        publish_ports();
        u32 pending = R(INTSTATUS) & inten & 0x7F;
        int fire = pending && (inten & MIE);
        pthread_mutex_unlock(&lock);
        if (fire) {
            irqs++;
            TR("usb: interrupt (status %08X)", pending);
            u8 oldirql = *(u8 *)(t->kpcr + 0x24);
            *(u8 *)(t->kpcr + 0x24) = 0x1B;
            cpu_take();
            kernel_interrupt(0x31);                                     /* USB 0 is IRQ 1 */
            cpu_give();
            *(u8 *)(t->kpcr + 0x24) = oldirql;
        }
    }
    return NULL;
}

void usb_summary(void) {
    if (!usbr) return;
    rt_log("usb: %u frames, %u transfers, %u interrupts, %u input reports; hub at address %d (configuration %d), gamepad at address %d (configuration %d); controller state %u",
           frames, tds, irqs, reports, dev[HUB].address, dev[HUB].config, dev[PAD].address, dev[PAD].config, (R(CONTROL) >> 6) & 3);
    if (getenv("XR_TRACE_USB")) {
        rt_log("usb: control %08X, interrupts on %08X status %08X, HCCA %08X, command %08X", R(CONTROL), inten, R(INTSTATUS), R(HCCA), R(CMDSTATUS));
        const char *nm[2] = {"control", "bulk"};
        u32 heads[2] = {R(CTRLHEAD), R(BULKHEAD)};
        for (int l = 0; l < 2; l++)
            for (u32 ed = heads[l] & ~0xFu, g = 0; ed && g < 16; g++, ed = rd32(ed + 12) & ~0xFu) {
                rt_log("usb: %s ED %08X: %08X tail %08X head %08X next %08X", nm[l], ed, rd32(ed), rd32(ed + 4), rd32(ed + 8), rd32(ed + 12));
                for (u32 td = rd32(ed + 8) & ~0xFu, k = 0; td && td != (rd32(ed + 4) & ~0xFu) && k < 8; k++, td = rd32(td + 8) & ~0xFu)
                    rt_log("usb:    TD %08X: %08X %08X %08X %08X", td, rd32(td), rd32(td + 4), rd32(td + 8), rd32(td + 12));
            }
        u32 hcca = R(HCCA) & ~0xFFu;
        if (hcca) for (int i = 0; i < 32; i++) { u32 ed = rd32(hcca + 4 * i); if (ed && i < 4) rt_log("usb: periodic %d: ED %08X: %08X tail %08X head %08X next %08X", i, ed, rd32(ed), rd32(ed + 4), rd32(ed + 8), rd32(ed + 12)); }
    }
}

/* The game's drives. D: is the disc: the game's folder, or its .iso (XDVDFS, read in place).
 * T: (title data), U: (user saves), Z: (cache), E: (hard disk) and the \Device\Harddisk0 partitions
 * are folders on the PC under the saves directory. Xbox paths are case-insensitive; so is this. */
#define _GNU_SOURCE
#include "xbox.h"
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <ftw.h>

struct DFile {
    int fd;            /* host file (folder games, save drives) or the iso */
    int iso;           /* 1: a file inside the iso */
    i64 start, size;   /* iso: where the file is */
    int dir, raw;
    int del;           /* deleted when closed */
    int trunc;         /* opened to be overwritten: emptied at its first use, unless that sets its length */
    char host[512];    /* host path (folders) */
    /* directory listing */
    DIR *dh;
    u32 dsector, dsize;  /* iso directory */
    int dpos;
    u8 *intro;
};

static int iso_fd = -1;
static char disc_folder[512];
static u32 root_sector, root_size;
static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;

static struct { char link[64]; char target[160]; } links[32];
static int nlinks;

void disc_symlink(const char *link, const char *target) {
    pthread_mutex_lock(&lk);
    for (int i = 0; i < nlinks; i++)
        if (!strcasecmp(links[i].link, link)) { snprintf(links[i].target, sizeof links[i].target, "%s", target); pthread_mutex_unlock(&lk); return; }
    if (nlinks < 32) {
        snprintf(links[nlinks].link, sizeof links[nlinks].link, "%s", link);
        snprintf(links[nlinks].target, sizeof links[nlinks].target, "%s", target);
        nlinks++;
    }
    pthread_mutex_unlock(&lk);
}

static int iso_read(void *buf, u32 n, i64 off) { return pread(iso_fd, buf, n, off) == (ssize_t)n; }

int disc_open(const char *game) {
    struct stat st;
    if (stat(game, &st)) return 0;
    if (S_ISDIR(st.st_mode)) { snprintf(disc_folder, sizeof disc_folder, "%s", game); return 1; }
    const char *dot = strrchr(game, '.');
    if (dot && !strcasecmp(dot, ".xbe")) {
        snprintf(disc_folder, sizeof disc_folder, "%s", game);
        char *s = strrchr(disc_folder, '/');
        if (s) *s = 0;
        return 1;
    }
    iso_fd = open(game, O_RDONLY);
    if (iso_fd < 0) return 0;
    static const i64 parts[] = {0, 0x18300000, 0xFD90000, 0x2080000};
    for (unsigned i = 0; i < 4; i++) {
        u8 v[28];
        if (iso_read(v, sizeof v, parts[i] + 32 * 2048) && !memcmp(v, "MICROSOFT*XBOX*MEDIA", 20)) {
            memcpy(&root_sector, v + 20, 4);
            memcpy(&root_size, v + 24, 4);
            /* sectors are counted from the start of the partition */
            root_sector += (u32)(parts[i] / 2048);
            for (unsigned j = 0; j < 4; j++) (void)j;
            rt_log("disc: %s (XDVDFS at %lld)", game, (long long)parts[i]);
            static i64 part_base;
            part_base = parts[i];
            (void)part_base;
            return 1;
        }
    }
    close(iso_fd);
    iso_fd = -1;
    return 0;
}

/* find one name in an XDVDFS directory (a binary tree of entries) */
static int iso_find(u32 sector, u32 size, const char *name, u32 *osec, u32 *osize, int *odir) {
    if (!size) return 0;
    u8 *d = malloc(size);
    if (!iso_read(d, size, (i64)sector * 2048)) { free(d); return 0; }
    u32 off = 0;
    for (int guard = 0; guard < 100000; guard++) {
        if (off + 14 > size) break;
        u16 l, r;
        memcpy(&l, d + off, 2);
        memcpy(&r, d + off + 2, 2);
        u8 nl = d[off + 13];
        if (l == 0xFFFF) break;
        char en[256];
        memcpy(en, d + off + 14, nl);
        en[nl] = 0;
        int c = strcasecmp(name, en);
        if (!c) {
            memcpy(osec, d + off + 4, 4);
            memcpy(osize, d + off + 8, 4);
            *odir = (d[off + 12] & 0x10) != 0;
            free(d);
            return 1;
        }
        u16 next = c < 0 ? l : r;
        if (!next) break;
        off = (u32)next * 4;
    }
    free(d);
    return 0;
}

/* "\Device\CdRom0\media\x.xmv", "D:\media\x.xmv", "\??\T:\save" … → which drive and the rest */
static int translate(const char *xpath, char *drive, char *rest, int restsz) {
    char p[512];
    snprintf(p, sizeof p, "%s", xpath);
    for (char *c = p; *c; c++) if (*c == '/') *c = '\\';
    char *s = p;
    if (!strncmp(s, "\\??\\", 4)) s += 4;
    /* symbolic links the game made (IoCreateSymbolicLink: \??\D: → \Device\CdRom0) */
    for (int i = 0; i < nlinks; i++) {
        const char *ln = links[i].link;
        if (!strncmp(ln, "\\??\\", 4)) ln += 4;
        size_t n = strlen(ln);
        if (!strncasecmp(s, ln, n) && (s[n] == '\\' || !s[n])) {
            char t[512];
            snprintf(t, sizeof t, "%s%s", links[i].target, s + n);
            snprintf(p, sizeof p, "%s", t);
            s = p;
            break;
        }
    }
    if (!strncasecmp(s, "\\Device\\CdRom0", 14)) { *drive = 'D'; s += 14; }
    else if (!strncasecmp(s, "\\Device\\Harddisk0\\Partition", 27)) {
        int n = atoi(s + 27);
        if (n == 0) { *drive = '@'; snprintf(rest, restsz, "%s", ""); return 1; }
        *drive = n == 1 ? 'E' : n == 2 ? 'Y' : n == 3 ? 'X' : n == 4 ? 'Y' : n == 5 ? 'Z' : 'F' + n - 6;
        s += 28;
        while (*s >= '0' && *s <= '9') s++;
        if (!*s) { *drive = 'R'; rest[0] = 0; return 1; }   /* the partition itself, not its files: raw */
    } else if (s[0] && s[1] == ':') { *drive = (char)(s[0] & ~0x20); if (*drive == 'C') *drive = 'Y'; s += 2; }
    else return 0;
    while (*s == '\\') s++;
    snprintf(rest, restsz, "%s", s);
    return 1;
}

/* a host path, matching each part case-insensitively */
static int host_resolve(const char *root, const char *rest, char *out, int outsz, int create_last) {
    char cur[1024];
    snprintf(cur, sizeof cur, "%s", root);
    char r[512];
    snprintf(r, sizeof r, "%s", rest);
    char *save;
    for (char *part = strtok_r(r, "\\", &save); part; part = strtok_r(NULL, "\\", &save)) {
        char next[1024];
        snprintf(next, sizeof next, "%s/%s", cur, part);
        struct stat st;
        if (stat(next, &st)) {
            DIR *dh = opendir(cur);
            int found = 0;
            if (dh) {
                struct dirent *e;
                while ((e = readdir(dh)))
                    if (!strcasecmp(e->d_name, part)) { snprintf(next, sizeof next, "%s/%s", cur, e->d_name); found = 1; break; }
                closedir(dh);
            }
            if (!found) {
                char *more = strtok_r(NULL, "\\", &save);
                if (more || !create_last) { if (more) return 0; snprintf(out, outsz, "%s", next); return 2; }
                snprintf(out, outsz, "%s", next);
                return 2;   /* the last part does not exist (yet) */
            }
        }
        snprintf(cur, sizeof cur, "%s", next);
    }
    snprintf(out, outsz, "%s", cur);
    return 1;
}

static const char *drive_dir(char d) {
    static __thread char buf[600];
    const char *base = *saves_dir ? saves_dir : "/tmp/xbox-studio-saves";
    snprintf(buf, sizeof buf, "%s/%c", base, d);
    char cmd[700];
    struct stat st;
    if (stat(buf, &st)) {
        snprintf(cmd, sizeof cmd, "%s", base);
        mkdir(cmd, 0755);
        mkdir(buf, 0755);
    }
    return buf;
}

/* Games check that the console's dashboard is at least as new as the dashupdate.xbe on their disc, and
 * "launch" the update if not. Y: gets header-only stand-ins (no code) carrying the highest version. */
static void dash_stub(const char *rel) {
    char p[700];
    snprintf(p, sizeof p, "%s/%s", drive_dir('Y'), rel);
    struct stat st;
    if (!stat(p, &st)) return;
    char *sl = strrchr(p, '/');
    *sl = 0; mkdir(p, 0755); *sl = '/';
    u8 b[0x178 + 0x1D0] = {0};
    memcpy(b, "XBEH", 4);
    u32 base = 0x10000, hsize = sizeof b, cert = base + 0x178, ver = 0xFFFFFFFFu;
    memcpy(b + 0x104, &base, 4);
    memcpy(b + 0x108, &hsize, 4);
    memcpy(b + 0x10C, &hsize, 4);
    memcpy(b + 0x118, &cert, 4);
    memcpy(b + 0x178 + 0xAC, &ver, 4);
    FILE *f = fopen(p, "wb");
    if (f) { fwrite(b, 1, sizeof b, f); fclose(f); }
}
/* The cache partitions (X:, Z:) only hold copies a game can make again. Copies written by older
 * runtimes may be wrong (before overwrite-and-extend kept its bytes, Forza's cabs came out as zeros,
 * and the game trusts what it finds), so they are emptied once whenever this number changes. */
#define CACHE_FORMAT 2
static int rm_entry(const char *path, const struct stat *st, int flag, struct FTW *ftw) {
    (void)st; (void)flag;
    if (ftw->level > 0) remove(path);
    return 0;
}
static void cache_check(void) {
    if (!*saves_dir) return;
    char mark[700], want[16];
    snprintf(mark, sizeof mark, "%s/.cache-format", saves_dir);
    snprintf(want, sizeof want, "%d\n", CACHE_FORMAT);
    char have[16] = "";
    FILE *f = fopen(mark, "r");
    if (f) { if (!fgets(have, sizeof have, f)) have[0] = 0; fclose(f); }
    if (!strcmp(have, want)) return;
    const char drives[] = "XZ";
    for (const char *d = drives; *d; d++) {
        char dir[700];
        snprintf(dir, sizeof dir, "%s/%c", saves_dir, *d);
        struct stat st;
        if (!stat(dir, &st) && S_ISDIR(st.st_mode)) { nftw(dir, rm_entry, 16, FTW_DEPTH | FTW_PHYS); rt_log("files: cache drive %c: emptied (cache format %d)", *d, CACHE_FORMAT); }
    }
    mkdir(saves_dir, 0755);
    f = fopen(mark, "w");
    if (f) { fputs(want, f); fclose(f); }
}
static void dash_stubs(void) {
    static int done;
    if (done) return;
    done = 1;
    cache_check();
    dash_stub("xboxdash.xbe");
    dash_stub("XODash/xonlinedash.xbe");
}

/* 007 treats missing VP6s as disc errors. Expose a short, complete EA stream
 * using the original first frames. Unknown layouts fall back to the disc. */
static void bond_intro(DFile *f, const char *path) {
    if (xbe.title_id != 0x45410079 || f->dir || !getenv("XR_SKIP_INTROS") ||
        !atoi(getenv("XR_SKIP_INTROS")) ||
        (strcasecmp(path, "movies\\mgm.vp6") && strcasecmp(path, "movies\\eag_en.vp6") &&
         strcasecmp(path, "movies\\intro_en.vp6"))) return;
    u8 *b = malloc(65536);
    if (!b) return;
    i64 got = dfile_read(f, b, 65536, 0);
    if (got < 100 || memcmp(b, "SCHl", 4) || memcmp(b+29, "\x85\x03", 2)) goto fallback;
    u32 video, samples = 0, frames = 8;
    memcpy(&video, b+4, 4);
    if ((video != 40 && video != 44) || memcmp(b+video, "MVhd\x20\0\0\0vp60", 12) ||
        memcmp(b+video+32, "SCCl\x0c\0\0\0", 8)) goto fallback;
    u32 pos = video + 44;
    for (u32 i = 0; i < frames * 2; i++) {
        u32 len;
        if (pos + 12 > got || memcmp(b+pos, i%2 ? "SCDl" : i ? "MV0F" : "MV0K", 4)) goto fallback;
        memcpy(&len, b+pos+4, 4);
        if (len < 12 || len > got-pos) goto fallback;
        if (i%2) samples += __builtin_bswap32(*(u32 *)(b+pos+8));
        pos += len;
    }
    if (pos + 8 > got || samples > 65535) goto fallback;
    memcpy(b+pos, "SCEl\x08\0\0\0", 8);
    memcpy(b+video+16, &frames, 4);
    b[video+40] = b[video+41] = b[video+42] = 0;
    b[video+43] = frames;
    b[31] = 0; b[32] = samples >> 8; b[33] = samples;
    f->intro = b;
    f->size = pos + 8;
    rt_log("intro shortened: %s", path);
    return;
fallback:
    free(b);
}

DFile *dfile_open(const char *xpath, u32 disp, int want_dir, u32 *status, int *created) {
    char drive = 0, rest[512];
    *created = 0;
    dash_stubs();
    if (!translate(xpath, &drive, rest, sizeof rest)) { *status = ST_PATH_NOT_FOUND; note_file(xpath, 0); return NULL; }
    if (drive == 'D' && getenv("XR_SKIP_INTROS") && atoi(getenv("XR_SKIP_INTROS")) &&
        ((xbe.title_id == 0x544D000B && (!strcasecmp(rest, "data\\xb\\video\\tdk[ntsc].xmv") ||
          !strcasecmp(rest, "data\\xb\\video\\monkeys[ntsc].xmv") || !strcasecmp(rest, "data\\xb\\video\\intro[ntsc].xmv"))) ||
         (xbe.title_id == 0x54540012 && (!strncasecmp(rest, "destineer-", 10) || !strcasecmp(rest, "OpeningMovie.xmv"))) ||
         (xbe.title_id == 0x54540088 && (!strcasecmp(rest, "data\\fmv\\NTSC\\GSFadeLogo.xmv") || !strcasecmp(rest, "data\\fmv\\NTSC\\Dest.xmv"))))) {
        rt_log("intro skip: %s", rest);
        *status = ST_NAME_NOT_FOUND;
        return NULL;
    }
    DFile *f = calloc(1, sizeof *f);
    f->fd = -1;
    if (drive == 'D' && iso_fd >= 0) {
        u32 sec = root_sector, size = root_size;
        int dir = 1;
        char r[512];
        snprintf(r, sizeof r, "%s", rest);
        char *save;
        for (char *part = strtok_r(r, "\\", &save); part; part = strtok_r(NULL, "\\", &save)) {
            if (!dir || !iso_find(sec, size, part, &sec, &size, &dir)) {
                note_file(xpath, 0);
                free(f);
                *status = strtok_r(NULL, "\\", &save) ? ST_PATH_NOT_FOUND : ST_NAME_NOT_FOUND;
                return NULL;
            }
        }
        f->iso = 1;
        f->start = (i64)sec * 2048;
        f->size = size;
        f->dir = dir;
        f->dsector = sec;
        f->dsize = size;
        bond_intro(f, rest);
        note_file(xpath, 1);
        *status = ST_OK;
        return f;
    }
    if (drive == '@' || drive == 'R') {
        /* \Device\Harddisk0\Partition0 (or a partition opened whole): the raw disk; reads give zeros */
        f->raw = 1;
        f->fd = open("/dev/zero", O_RDONLY);
        note_file(xpath, 1);
        *status = ST_OK;
        return f;
    }
    const char *root = drive == 'D' ? disc_folder : drive_dir(drive);
    char host[1024];
    int r = host_resolve(root, rest, host, sizeof host, 1);
    if (!r) { note_file(xpath, 0); free(f); *status = ST_PATH_NOT_FOUND; return NULL; }
    int exists = r == 1;
    /* FILE_SUPERSEDE 0, OPEN 1, CREATE 2, OPEN_IF 3, OVERWRITE 4, OVERWRITE_IF 5 */
    if (!exists && (disp == 1 || disp == 4 || drive == 'D')) { note_file(xpath, 0); free(f); *status = ST_NAME_NOT_FOUND; return NULL; }
    if (exists && disp == 2) { free(f); *status = ST_NAME_COLLISION; return NULL; }
    struct stat st;
    if (!exists && want_dir) { mkdir(host, 0755); *created = 1; }
    if (!stat(host, &st) && S_ISDIR(st.st_mode)) {
        f->dir = 1;
    } else {
        int flags = drive == 'D' ? O_RDONLY : O_RDWR | O_CREAT;
        /* overwriting: like FATX, which hands the freed clusters back when the file grows again without
         * clearing them, a length set straight after keeps the old bytes (Forza rewrites its cache files so) */
        if (drive != 'D' && exists && (disp == 0 || disp == 4 || disp == 5)) f->trunc = 1;
        f->fd = open(host, flags, 0644);
        if (f->fd < 0) { note_file(xpath, 0); free(f); *status = ST_ACCESS_DENIED; return NULL; }
        if (!exists) *created = 1;
    }
    if (drive == 'D') bond_intro(f, rest);
    snprintf(f->host, sizeof f->host, "%s", host);
    note_file(xpath, 1);
    *status = ST_OK;
    return f;
}

static void settle(DFile *f) { if (f->trunc) { f->trunc = 0; if (f->fd >= 0 && ftruncate(f->fd, 0)) { } } }
i64 dfile_read(DFile *f, void *buf, u32 len, i64 off) {
    if (f->dir) return -1;
    settle(f);
    if (f->iso || f->intro) {
        if (off < 0) return -1;
        if (off >= f->size) return 0;
        if (off + len > f->size) len = (u32)(f->size - off);
        if (f->intro) { memcpy(buf, f->intro + off, len); return len; }
        return pread(iso_fd, buf, len, f->start + off);
    }
    return pread(f->fd, buf, len, off);
}

i64 dfile_write(DFile *f, const void *buf, u32 len, i64 off) {
    if (f->raw) return len;
    if (f->iso || f->dir || f->fd < 0) return -1;
    settle(f);
    return pwrite(f->fd, buf, len, off);
}

i64 dfile_size(DFile *f) {
    if (f->iso || f->intro) return f->size;
    if (f->dir) return 0;
    if (f->raw) return 8ll << 30;
    if (f->trunc) return 0;
    struct stat st;
    return fstat(f->fd, &st) ? 0 : st.st_size;
}

int dfile_is_dir(DFile *f) { return f->dir; }
int dfile_set_size(DFile *f, i64 size) { if (f->iso || f->fd < 0) return -1; f->trunc = 0; return ftruncate(f->fd, size); }

void dfile_close(DFile *f) {
    if (!f) return;
    free(f->intro);
    settle(f);
    if (f->fd >= 0) close(f->fd);
    if (f->dh) closedir(f->dh);
    if (f->del && !f->iso && !f->raw && f->host[0]) { if (f->dir) rmdir(f->host); else unlink(f->host); }
    free(f);
}
/* delete when closed (FileDispositionInformation, FILE_DELETE_ON_CLOSE); the disc is never changed */
int dfile_set_delete(DFile *f, int on) {
    if (f->iso || f->raw || !f->host[0] || (disc_folder[0] && !strncmp(f->host, disc_folder, strlen(disc_folder)))) return -1;
    f->del = on;
    return 0;
}
/* rename to another Xbox path on a writable drive */
int dfile_rename(DFile *f, const char *xpath, int replace) {
    char drive = 0, rest[512], host[1024];
    if (f->iso || f->raw || !f->host[0] || !translate(xpath, &drive, rest, sizeof rest) || drive == 'D' || drive == '@' || drive == 'R') return -1;
    int r = host_resolve(drive_dir(drive), rest, host, sizeof host, 1);
    if (!r) return -1;
    if (r == 1 && !replace) return -2;
    if (rename(f->host, host)) return -1;
    snprintf(f->host, sizeof f->host, "%s", host);
    return 0;
}

static int match(const char *pat, const char *s) {
    if (!pat || !*pat || !strcmp(pat, "*") || !strcmp(pat, "*.*")) return 1;
    if (*pat == '*') { for (; ; s++) { if (match(pat + 1, s)) return 1; if (!*s) return 0; } }
    if (!*s) return 0;
    if (*pat != '?' && ((*pat | 0x20) != (*s | 0x20))) return 0;
    return match(pat + 1, s + 1);
}

/* the next entry of a directory listing (NtQueryDirectoryFile) */
int dfile_next_entry(DFile *f, const char *pattern, char *name, int namesz, i64 *size, int *is_dir) {
    if (!f->dir) return 0;
    if (f->iso) {
        /* walk the directory's entries in order (the sector is a flat list of tree nodes) */
        u8 *d = malloc(f->dsize ? f->dsize : 1);
        if (!f->dsize || !iso_read(d, f->dsize, (i64)f->dsector * 2048)) { free(d); return 0; }
        u32 off = (u32)f->dpos;
        while (off + 14 <= f->dsize) {
            u16 l;
            memcpy(&l, d + off, 2);
            if (l == 0xFFFF) {           /* padding to the end of a sector */
                off = (off / 2048 + 1) * 2048;
                continue;
            }
            u8 nl = d[off + 13];
            char en[256];
            memcpy(en, d + off + 14, nl);
            en[nl] = 0;
            u32 sz;
            memcpy(&sz, d + off + 8, 4);
            int dir = (d[off + 12] & 0x10) != 0;
            off = (off + 14 + nl + 3) & ~3u;
            if (match(pattern, en)) {
                f->dpos = (int)off;
                snprintf(name, namesz, "%s", en);
                *size = sz;
                *is_dir = dir;
                free(d);
                return 1;
            }
        }
        f->dpos = (int)off;
        free(d);
        return 0;
    }
    if (!f->dh) f->dh = opendir(f->host);
    if (!f->dh) return 0;
    struct dirent *e;
    while ((e = readdir(f->dh))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (!match(pattern, e->d_name)) continue;
        char p[1100];
        snprintf(p, sizeof p, "%s/%s", f->host, e->d_name);
        struct stat st;
        stat(p, &st);
        snprintf(name, namesz, "%s", e->d_name);
        *size = st.st_size;
        *is_dir = S_ISDIR(st.st_mode);
        return 1;
    }
    return 0;
}

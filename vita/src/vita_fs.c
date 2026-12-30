/* vita_fs.c
 * 1) The game opens "res/...", "umk3.ini", etc. with relative paths. The Vita has no useful cwd,
 *    so (through -Wl,--wrap) every relative path is redirected to ux0:data/umk3/.
 * 2) ASSET INDEX: on a real Vita every open of a file that does NOT exist takes ~130 ms,
 *    and the game tries ~12 variants (.pvr/.PVR/.png/.PNG, res/ and res/Textures/) per texture and
 *    retries dozens of times. Here each folder of res/ is listed ONCE, and files that are not
 *    in the list fail at once, without touching the card. Names are also resolved
 *    case-insensitively (as on Windows). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdarg.h>
#include <ctype.h>
#include <unistd.h>
#include <stdint.h>
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/stat.h>
#include <vitaGL.h>
#include <psp2/io/dirent.h>
#include <psp2/kernel/clib.h>
#include <psp2/io/fcntl.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>

#define ROOT   "ux0:data/umk3/"
#define ASSETS ROOT "res/"

char vita_last_open[256];                                        /* for vita_log.c */
volatile unsigned vita_open_count, vita_open_fail, vita_fast_miss, vita_idx_ms;
extern volatile int vita_prof;
extern volatile unsigned long long vita_prof_us[10];
extern volatile unsigned vita_prof_n[10];

static const char *fix(const char *p, char *buf, size_t n) {
  if (!p || p[0] == '/' || strchr(p, ':')) return p;      /* absolute, or with a device */
  while (p[0] == '.' && p[1] == '/') p += 2;
  snprintf(buf, n, ROOT "%s", p);
  return buf;
}

/* ---------------------------------------------------------------- folder index */
typedef struct { char *lower; char *actual; } ent_t;
typedef struct { char path[256]; ent_t *e; int n; int ok; } dirindex_t;
#define MAX_DIRS 32
static dirindex_t g_dirs[MAX_DIRS];
static int g_ndirs;
static volatile int g_lock;

static void lock(void)   { while (__sync_lock_test_and_set(&g_lock, 1)) sceKernelDelayThread(100); }
static void unlock(void) { __sync_lock_release(&g_lock); }

static void lower_copy(char *dst, const char *src, size_t n) {
  size_t i = 0;
  for (; src[i] && i + 1 < n; i++) dst[i] = (char)tolower((unsigned char)src[i]);
  dst[i] = 0;
}
static int cmp_ent(const void *a, const void *b) {
  return strcmp(((const ent_t *)a)->lower, ((const ent_t *)b)->lower);
}

static dirindex_t *get_dir(const char *dir) {              /* with g_lock held */
  for (int i = 0; i < g_ndirs; i++)
    if (strcmp(g_dirs[i].path, dir) == 0) return &g_dirs[i];
  if (g_ndirs >= MAX_DIRS) return NULL;
  dirindex_t *d = &g_dirs[g_ndirs++];
  memset(d, 0, sizeof *d);
  strncpy(d->path, dir, sizeof d->path - 1);
  unsigned long long t0 = sceKernelGetProcessTimeWide();
  SceUID h = sceIoDopen(dir);
  if (h < 0) {                                              /* could not be listed: do not filter... */
    extern int vita_pak_loaded(void);
    if (vita_pak_loaded()) d->ok = 1;                       /* ...unless there is a pack: folder missing, no loose files */
    return d;
  }
  int cap = 256;
  d->e = (ent_t *)malloc((size_t)cap * sizeof(ent_t));
  if (!d->e) { sceIoDclose(h); return d; }
  SceIoDirent de;
  for (;;) {
    memset(&de, 0, sizeof de);
    if (sceIoDread(h, &de) <= 0) break;
    if (d->n == cap) {
      cap *= 2;
      ent_t *ne = (ent_t *)realloc(d->e, (size_t)cap * sizeof(ent_t));
      if (!ne) break;
      d->e = ne;
    }
    char lo[256];
    lower_copy(lo, de.d_name, sizeof lo);
    d->e[d->n].lower = strdup(lo);
    d->e[d->n].actual = strdup(de.d_name);
    d->n++;
  }
  sceIoDclose(h);
  qsort(d->e, (size_t)d->n, sizeof(ent_t), cmp_ent);
  d->ok = 1;
  vita_idx_ms += (unsigned)((sceKernelGetProcessTimeWide() - t0) / 1000ull);
  return d;
}

/* Always fills out. Returns 0 = that file certainly does NOT exist; 1 = it exists, or it is unknown. */
static int asset_resolve(const char *q, char *out, size_t n) {
  snprintf(out, n, "%s", q);
  if (strncmp(q, ASSETS, sizeof(ASSETS) - 1) != 0) return 1;     /* not an asset */
  const char *slash = strrchr(q, '/');
  if (!slash || !slash[1]) return 1;
  size_t dl = (size_t)(slash - q);
  if (dl >= 256) return 1;
  char dir[256];
  memcpy(dir, q, dl);
  dir[dl] = 0;
  char lo[256];
  lower_copy(lo, slash + 1, sizeof lo);
  lock();
  dirindex_t *d = get_dir(dir);
  int ok = d && d->ok;
  ent_t *f = NULL;
  if (ok) {
    ent_t key = { lo, NULL };
    f = (ent_t *)bsearch(&key, d->e, (size_t)d->n, sizeof(ent_t), cmp_ent);
  }
  unlock();
  if (!ok) return 1;
  if (!f) return 0;
  snprintf(out, n, "%s/%s", dir, f->actual);                      /* the real case */
  return 1;
}


/* ---------------------------------------------------------------- umk3.pak asset pack
 * 3) PACK: opening a file in res/ on the Vita costs on the order of 100 ms (res/ has ~1900 entries in ONE folder and the
 *    card walks the directory on every open), and a fight opens hundreds: two fighters with their scenes, meshsets,
 *    events, lights and textures, plus the effects. vita/make_pak.py gathers the read-only files into
 *    ux0:data/umk3/umk3.pak; its index is read here ONCE, the file stays open, and every fopen("res/...", "r") of something
 *    in the pack is one sceIoPread into memory, without touching the directory. If umk3.pak does not exist, all works as before.
 *    What the pack does not have (saved games, .mp3 music, mods) is still read as loose files.
 *    vita.cfg pak=0 turns it off. Format (little endian):
 *      "UMK3PAK1"  u32 n  u32 names_bytes  { u32 name_off, u32 data_off, u32 size } x n  names (lower case, sorted)  data */
typedef struct { uint32_t name, off, size; } pak_ent_t;
static SceUID g_pak_fd = -1;
static pak_ent_t *g_pak_e;
static char *g_pak_names;
static uint32_t g_pak_n;
static unsigned char *g_pak_dead;          /* 1 = the game wrote that file loose: no longer served from the pack */
static int g_pak_tried;
static unsigned char **g_pak_ram;          /* each entry's copy in memory, or NULL (below) */
volatile unsigned vita_pak_hits, vita_pak_ms;
volatile int vita_pak_on = 1;              /* set from vita.cfg (pak=) */

int vita_pak_loaded(void) { return g_pak_fd >= 0; }

static void pak_init(void) {               /* with g_lock held */
  g_pak_tried = 1;
  {                                        /* pak=0 in vita.cfg: may be needed before vita_plat.c reads the settings */
    char cfg[4096];
    SceUID cf = sceIoOpen(ROOT "vita.cfg", SCE_O_RDONLY, 0);
    if (cf >= 0) {
      int n = sceIoRead(cf, cfg, sizeof cfg - 1);
      sceIoClose(cf);
      if (n > 0) {
        cfg[n] = 0;
        for (const char *l = cfg; l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL)
          if (strncmp(l, "pak=", 4) == 0) vita_pak_on = atoi(l + 4);
      }
    }
  }
  if (!vita_pak_on) return;
  SceUID fd = sceIoOpen(ROOT "umk3.pak", SCE_O_RDONLY, 0);
  if (fd < 0) return;
  char hdr[16];
  if (sceIoPread(fd, hdr, 16, 0) != 16 || memcmp(hdr, "UMK3PAK1", 8) != 0) { sceIoClose(fd); return; }
  uint32_t n, nb;
  memcpy(&n, hdr + 8, 4);
  memcpy(&nb, hdr + 12, 4);
  if (n == 0 || n > 100000 || nb > (16u << 20)) { sceIoClose(fd); return; }
  size_t eb = (size_t)n * sizeof(pak_ent_t);
  pak_ent_t *e = (pak_ent_t *)malloc(eb);
  char *names = (char *)malloc(nb + 1);
  unsigned char *dead = (unsigned char *)calloc(n, 1);
  g_pak_ram = (unsigned char **)calloc(n, sizeof *g_pak_ram);   /* without it there is just no copy */
  if (!e || !names || !dead
      || sceIoPread(fd, e, (SceSize)eb, 16) != (int)eb
      || sceIoPread(fd, names, (SceSize)nb, 16 + (SceOff)eb) != (int)nb) {
    free(e); free(names); free(dead); sceIoClose(fd); return;
  }
  names[nb] = 0;
  for (uint32_t i = 0; i < n; i++)
    if (e[i].name >= nb) { free(e); free(names); free(dead); sceIoClose(fd); return; }
  g_pak_fd = fd; g_pak_e = e; g_pak_names = names; g_pak_n = n; g_pak_dead = dead;
}

/* q: a full path (ux0:data/umk3/...). Returns the entry's index, or -1. */
static int pak_find(const char *q) {
  if (strncmp(q, ASSETS, sizeof(ASSETS) - 1) != 0) return -1;   /* res/ only: vita.cfg and the rest never come from the pack */
  char lo[256];
  lower_copy(lo, q + sizeof(ROOT) - 1, sizeof lo);
  lock();
  if (!g_pak_tried) pak_init();
  int r = -1;
  if (g_pak_fd >= 0) {
    uint32_t a = 0, b = g_pak_n;
    while (a < b) {
      uint32_t m = (a + b) / 2;
      int c = strcmp(g_pak_names + g_pak_e[m].name, lo);
      if (c == 0) { r = g_pak_dead[m] ? -1 : (int)m; break; }
      if (c < 0) a = m + 1; else b = m;
    }
  }
  unlock();
  return r;
}

static void pak_kill(const char *q) {       /* the game creates/writes that file: from now on, the loose one */
  int i = pak_find(q);
  if (i >= 0) g_pak_dead[i] = 1;
}

typedef struct { unsigned char *buf; uint32_t size, pos; } pak_file_t;
/* newlib's funopen: read, no write, seek and close (closing frees the copy in memory) */
#ifdef __LARGE64_FILES
typedef _fpos64_t pak_pos_t;
#else
typedef fpos_t pak_pos_t;
#endif
static int pak_read(void *c, char *buf, _READ_WRITE_BUFSIZE_TYPE n) {
  pak_file_t *f = (pak_file_t *)c;
  uint32_t left = f->size - f->pos;
  uint32_t k = (uint32_t)n > left ? left : (uint32_t)n;
  memcpy(buf, f->buf + f->pos, k);
  f->pos += k;
  return (int)k;
}
static pak_pos_t pak_seek(void *c, pak_pos_t off, int wh) {
  pak_file_t *f = (pak_file_t *)c;
  long long p = wh == SEEK_SET ? 0 : wh == SEEK_CUR ? (long long)f->pos : (long long)f->size;
  p += (long long)off;
  if (p < 0 || p > (long long)f->size) { errno = EINVAL; return (pak_pos_t)-1; }
  f->pos = (uint32_t)p;
  return (pak_pos_t)p;
}
static int pak_close(void *c) {
  pak_file_t *f = (pak_file_t *)c;
  free(f->buf);
  free(f);
  return 0;
}

/* 4) COPIES IN MEMORY: every return to the menus reads the same 345 files again (39 MB: every fighter's lighting, meshes and
 *    animation; 4.5 s from the card), and every fight the same effects. vitaGL's PHYCONT and RAM pools stay empty in this game
 *    (it draws from video memory), so what is read from the pack is kept there, first come first kept, until it is full.
 *    Textures are left out: the game keeps them itself and does not ask twice. RAM_KEEP stays free for vitaGL, which goes to
 *    that pool when video memory runs out. vita.cfg pakcache_mb= is the most to take; 0 = off. */
#define RAM_KEEP (24u << 20)
static struct { unsigned char *base; uint32_t size, used; } g_arena[2];
volatile unsigned vita_pak_ram_hits, vita_pak_ram_ms, vita_pak_ram_kb;
unsigned vita_pak_ram_max_kb;

void vita_pak_cache_init(unsigned mb) {    /* from the game's thread, once vitaGL is up */
  static const vglMemType pool[2] = { VGL_MEM_PHYCONT, VGL_MEM_RAM };
  uint32_t left = (mb > 256 ? 256 : mb) << 20;
  for (int k = 0; k < 2; k++) {
    uint32_t avail = (uint32_t)vglMemFree(pool[k]), keep = k ? RAM_KEEP : 0;
    uint32_t want = avail > keep ? avail - keep : 0;
    if (want > left) want = left;
    want &= ~0xFFFFFu;
    unsigned char *b = NULL;
    while (want && !(b = (unsigned char *)vglAlloc(want, pool[k]))) want -= 1u << 20;
    if (!b) continue;
    lock();
    g_arena[k].base = b; g_arena[k].used = 0; g_arena[k].size = want;
    unlock();
    left -= want;
    vita_pak_ram_max_kb += want >> 10;
  }
}

static void pak_keep(int i, const unsigned char *data) {
  const pak_ent_t *e = &g_pak_e[i];
  const char *dot = strrchr(g_pak_names + e->name, '.');
  uint32_t need = (e->size + 63) & ~63u;
  unsigned char *to = NULL;
  if (!g_pak_ram || !e->size || (dot && (!strcmp(dot, ".pvr") || !strcmp(dot, ".png")))) return;
  lock();
  if (!g_pak_ram[i])
    for (int k = 0; k < 2 && !to; k++)
      if (g_arena[k].size - g_arena[k].used >= need) { to = g_arena[k].base + g_arena[k].used; g_arena[k].used += need; }
  unlock();
  if (!to) return;
  sceClibMemcpy(to, data, e->size);        /* two threads on the same file at once: each to its own place, either serves */
  __sync_synchronize();
  g_pak_ram[i] = to;
  __sync_fetch_and_add(&vita_pak_ram_kb, need >> 10);
}

/* 5) READ AHEAD: the first load of the menus reads some 700 files, 5.9 s of its 8.7 on a real Vita, right after eight seconds of
 *    logos in which the card is idle. What a start-up opens, in its order, is noted in preload.lst; the next start-up reads
 *    those files on another core meanwhile. What goes to the copies above goes there; the rest (textures) waits in malloc
 *    memory, PF_MAX at most, and is handed to the game as it is when it asks. All of it ends with that load: what nobody asked
 *    for is freed, and the list is written again if the game opened something that was not in it. prefetch=0 turns it off.
 *    Then the same for the first fight, while the player is in the menus (fight.lst): of some 570 files it reads from the card
 *    about 410 are the same whoever fights and wherever. The list starts as what a fight's load opened, less what has a
 *    fighter's name (sounds aside), and each start-up keeps only what its own first fight opened too, so other stages' files drop out.
 *    And before every fight, the two fighters' own files (pf_watch): the player's from the moment the fighter is chosen, the
 *    rival's from the tower or the VS screen. Those are found by name: jax_decap.scene, mileena_suk_jax.scene. */
static const char *const g_pf_lists[2] = { ROOT "preload.lst", ROOT "fight.lst" };
#define PF_MAX  (32u << 20)
enum { PF_NONE, PF_READING, PF_READY, PF_TAKEN };   /* under g_lock */
static volatile unsigned char *g_pf;                /* each entry's state; NULL = no read ahead */
static unsigned char **g_pf_buf;
static uint32_t *g_pf_rec, g_pf_nrec;               /* what this start-up opened, in order */
static unsigned char *g_pf_seen, *g_pf_listed;
static volatile int g_pf_over;
static volatile int g_pf_phase;                     /* 0 the first load, 1 the first fight, 2 later ones */
static volatile int g_pf_rec_on = 1;                /* noting what is opened: always in phase 0, then during a load */
static volatile uint32_t g_pf_held;                 /* bytes waiting in malloc memory */
volatile unsigned vita_pf_files, vita_pf_kb, vita_pf_used, vita_pf_done_ms;   /* for the log */

static int pak_pread(const pak_ent_t *e, unsigned char *to) {   /* 1 = all of it */
  uint32_t got = 0;
  while (got < e->size) {                  /* in pieces: sceIoPread does not promise to read it all at once */
    uint32_t want = e->size - got;
    if (want > (4u << 20)) want = 4u << 20;
    int r = sceIoPread(g_pak_fd, to + got, want, (SceOff)e->off + got);
    if (r <= 0) return 0;
    got += (uint32_t)r;
  }
  return 1;
}

static void pf_note(int i) {               /* with g_lock held */
  if (g_pf_rec_on && !g_pf_seen[i]) { g_pf_seen[i] = 1; g_pf_rec[g_pf_nrec++] = (uint32_t)i; }
}

/* The game opens these twice in a row. */
static int pf_twice(int i) {
  const char *dot = strrchr(g_pak_names + g_pak_e[i].name, '.');
  return g_pak_e[i].size && dot && (!strcmp(dot, ".meshset") || !strcmp(dot, ".lighting"));
}

/* The game wants entry i: its contents if they were read ahead (the caller's to free), or NULL. */
static unsigned char *pf_take(int i) {
  unsigned char *b = NULL;
  if (!g_pf || g_pf_over) return NULL;
  for (;;) {
    lock();
    if (g_pf[i] != PF_READING) break;
    unlock();
    sceKernelDelayThread(200);             /* half read: the rest comes sooner than reading it again */
  }
  if (g_pf[i] == PF_READY && pf_twice(i)) {    /* a copy, and the file stays for the next time */
    if ((b = (unsigned char *)malloc(g_pak_e[i].size)) != NULL) { sceClibMemcpy(b, g_pf_buf[i], g_pak_e[i].size); vita_pf_used++; }
    pf_note(i);
    unlock();                              /* only now: pf_watch may free it */
    return b;
  }
  if (g_pf[i] == PF_READY) { b = g_pf_buf[i]; g_pf_buf[i] = NULL; g_pf_held -= g_pak_e[i].size; vita_pf_used++; }
  g_pf[i] = PF_TAKEN;
  pf_note(i);
  unlock();
  return b;
}

/* The .png among them are also decoded meanwhile, on a third thread: the two logos took 1.9 s on a real Vita, the two font
 * sheets as much, right after the logos. 22 MB decoded in all. Its states are those of the files, one array apart. */
static volatile unsigned char *g_png;
static struct { unsigned char *px; int w, h; } *g_png_out;
static int *g_png_list, g_png_n;           /* entries to decode, in the list's order */
static volatile int g_png_running;
volatile unsigned vita_png_done, vita_png_used;
int __real_lime_png_load(const void *path, void *px, void *w, void *h);

static int png_thread(SceSize a, void *b) {
  extern int vita_core4_join(const char *name, int level, int only4);
  (void)a; (void)b;
  vita_core4_join("png", 2, 0);
  for (int k = 0; k < g_png_n && !g_pf_over; k++) {
    int i = g_png_list[k], w = 0, h = 0;
    unsigned char *px = NULL;
    char q[300];
    lock();
    int mine = g_png[i] == PF_NONE;
    if (mine) g_png[i] = PF_READING;
    unlock();
    if (!mine) continue;
    snprintf(q, sizeof q, ROOT "%s", g_pak_names + g_pak_e[i].name);
    int ok = __real_lime_png_load(q, &px, &w, &h) & 0xff;     /* a bool */
    lock();
    g_png_out[k].px = ok ? px : NULL; g_png_out[k].w = w; g_png_out[k].h = h;
    g_png[i] = ok ? PF_READY : PF_NONE;
    unlock();
    vita_png_done += ok != 0;
  }
  while (!g_pf_over) sceKernelDelayThread(50000);
  sceKernelDelayThread(100000);            /* a load that was under way */
  lock();
  for (int k = 0; k < g_png_n; k++)
    if (g_png[g_png_list[k]] == PF_READY) { free(g_png_out[k].px); g_png_out[k].px = NULL; g_png[g_png_list[k]] = PF_TAKEN; }
  unlock();
  __sync_synchronize();
  g_png_running = 0;
  return sceKernelExitDeleteThread(0);
}

/* lime_png_load (vita_prof.c) asks here first: 1 = decoded already, and the picture is the caller's to free. */
int vita_png_take(const char *path, unsigned char **px, int *w, int *h) {
  char b[512];
  int i, got = 0;
  if (!g_png || g_pf_over || (i = pak_find(fix(path, b, sizeof b))) < 0) return 0;
  for (;;) {
    lock();
    if (g_png[i] != PF_READING) break;
    unlock();
    sceKernelDelayThread(500);
  }
  if (g_png[i] == PF_READY)
    for (int k = 0; k < g_png_n && !got; k++)
      if (g_png_list[k] == i) {
        *px = g_png_out[k].px; *w = g_png_out[k].w; *h = g_png_out[k].h;
        g_png_out[k].px = NULL; got = 1; vita_png_used++;
      }
  g_png[i] = PF_TAKEN;
  if (got) pf_note(i);                     /* the file itself was opened by png_thread, perhaps before the load */
  unlock();
  return got;
}

static void png_start(const char *list) {  /* list: the text of preload.lst */
  extern int vita_helper_cores(void);
  volatile unsigned char *st = (volatile unsigned char *)calloc(g_pak_n, 1);
  int most = 0;
  for (const char *p = list; (p = strstr(p, ".png\n")) != NULL; p += 5) most++;
  g_png_list = (int *)malloc((size_t)(most + 1) * sizeof *g_png_list);
  g_png_out = calloc((size_t)most + 1, sizeof *g_png_out);
  g_png_n = 0;
  if (!most || !st || !g_png_list || !g_png_out) { free((void *)st); return; }
  for (const char *l = list; *l && g_png_n < most;) {
    const char *e = strchr(l, '\n');
    size_t n = e ? (size_t)(e - l) : strlen(l);
    char q[300];
    if (n > 4 && n < 256 && memcmp(l + n - 4, ".png", 4) == 0) {
      snprintf(q, sizeof q, ROOT "%.*s", (int)n, l);
      int i = pak_find(q), twice = 0;
      for (int k = 0; k < g_png_n; k++) twice |= g_png_list[k] == i;
      if (i >= 0 && !twice) g_png_list[g_png_n++] = i;
    }
    if (!e) break;
    l = e + 1;
  }
  SceUID t = sceKernelCreateThread("umk3_png", png_thread, 0x10000100, 0x10000, 0, vita_helper_cores(), NULL);
  if (t < 0) { free((void *)st); return; }
  g_png_running = 1;
  __sync_synchronize();
  g_png = st;
  sceKernelStartThread(t, 0, NULL);
}

static void pf_read_one(int i, int keep) { /* keep: with the copies in memory, if it is not a texture and there is room */
  const pak_ent_t *e = &g_pak_e[i];
  if (g_pf_phase && !g_pf_rec_on) sceKernelDelayThread(2000);   /* the menus and their music are running */
  while (g_pf_held + e->size > PF_MAX && !g_pf_over) sceKernelDelayThread(5000);
  lock();
  int mine = !g_pf_over && g_pf[i] == PF_NONE && !(g_pak_ram && g_pak_ram[i]);
  if (mine) g_pf[i] = PF_READING;
  unlock();
  if (!mine) return;
  unsigned char *b = (unsigned char *)malloc(e->size ? e->size : 1);
  int ok = b && pak_pread(e, b);
  if (ok) { vita_pf_files++; vita_pf_kb += (e->size + 1023) >> 10; if (keep) pak_keep(i, b); }
  if (!ok || (g_pak_ram && g_pak_ram[i])) { free(b); b = NULL; }   /* failed, or a copy serves it */
  lock();
  g_pf_buf[i] = b;
  if (b) g_pf_held += e->size;
  g_pf[i] = b ? PF_READY : PF_NONE;
  unlock();
}

static void pf_read_list(const char *file) {
  SceUID fd = sceIoOpen(file, SCE_O_RDONLY, 0);
  if (fd < 0) return;                      /* the first time there is none */
  int size = (int)sceIoLseek(fd, 0, SCE_SEEK_END), n = 0;
  char *s = size > 0 && size < (1 << 20) ? (char *)malloc((size_t)size + 1) : NULL;
  if (s) n = sceIoPread(fd, s, (SceSize)size, 0);
  sceIoClose(fd);
  if (s && n > 0) {
    s[n] = 0;
    png_start(s);
    for (char *l = s, *next; l && *l && !g_pf_over; l = next) {
      char q[300];
      next = strchr(l, '\n');
      if (next) *next++ = 0;
      snprintf(q, sizeof q, ROOT "%s", l);
      int i = pak_find(q);
      if (i < 0) continue;
      g_pf_listed[i] = 1;
      pf_read_one(i, 1);
    }
  }
  free(s);
}

/* Whether a fighter's name is in entry i's: the names are those of res/<name>_standard.scene. */
static int pf_of_fighter(int i) {
  static const char tail[] = "_standard.scene";
  const char *me = g_pak_names + g_pak_e[i].name, *dot = strrchr(me, '.');
  if (dot && !strcmp(dot, ".wav")) return 0;   /* every fight loads everybody's: jaxwins.wav */
  for (uint32_t k = 0; k < g_pak_n; k++) {
    const char *n = g_pak_names + g_pak_e[k].name;
    size_t len = strlen(n);
    char who[64];
    if (len <= 4 + sizeof tail - 1 || strncmp(n, "res/", 4) || strcmp(n + len - (sizeof tail - 1), tail)) continue;
    len -= 4 + sizeof tail - 1;
    if (len >= sizeof who) continue;
    memcpy(who, n + 4, len);
    who[len] = 0;
    if (strstr(me, who)) return 1;
  }
  return 0;
}

static void pf_write_list(int phase) {     /* g_pf_over is set: nothing else touches the arrays */
  uint32_t listed = 0, both = 0, n = 0;
  size_t cap = 1, len = 0;
  for (uint32_t i = 0; i < g_pak_n; i++) listed += g_pf_listed[i];
  for (uint32_t k = 0; k < g_pf_nrec; k++) both += g_pf_listed[g_pf_rec[k]];
  int anew = phase == 0 || both < 50;      /* none yet, or useless */
  if (!g_pf_nrec || (phase == 0 ? both == g_pf_nrec : !anew && both == listed)) return;
  for (uint32_t k = 0; k < g_pf_nrec; k++) {
    uint32_t i = g_pf_rec[k];
    if (phase == 1 && (anew ? pf_of_fighter((int)i) : !g_pf_listed[i])) continue;
    g_pf_rec[n++] = i;
    cap += strlen(g_pak_names + g_pak_e[i].name) + 1;
  }
  char *s = (char *)malloc(cap);
  if (!s) return;
  for (uint32_t k = 0; k < n; k++) len += (size_t)sprintf(s + len, "%s\n", g_pak_names + g_pak_e[g_pf_rec[k]].name);
  sceIoRemove(g_pf_lists[phase]);          /* a shorter list over a longer one kept the old one's end (Vita3K ignores TRUNC) */
  SceUID fd = sceIoOpen(g_pf_lists[phase], SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
  if (fd >= 0) { sceIoWrite(fd, s, (SceSize)len); sceIoClose(fd); }
  free(s);
}

/* The fighters as PlayerDefs numbers them, by the name their files have. */
static const char *const g_who[26] = {
  "kano", "sonya", "jax", "nightwolf", "subzero", "stryker", "sindel", "sektor", "cyrax", "kunglao", "kabal", "sheeva",
  "shangtsung", "liukang", "smoke", "kitana", "jade", "mileena", "scorpion", "reptile", "ermac", "oldsubzero", "oldsmoke",
  "noobsaibot", "motaro", "shaokahn" };

/* Whether a fight with `who` in it loads entry i: what is his (jax_decap) and what is done to him (mileena_suk_jax), not what
 * he does to others (jax_dice_kano). Scenes and what goes with them only. A name missed is read by the game as ever. */
static int pf_his(int i, const char *who) {
  static const char *const ext[] = { "scene", "offsets", "lights", "lighting", "meshset", "events" };
  static const char *const stage[] = { "lair_", "subway_", "stryker_tazer_", "animality_" };   /* loaded elsewhere, or never */
  const char *me = strrchr(g_pak_names + g_pak_e[i].name, '/'), *dot, *last;
  size_t n = strlen(who);
  unsigned k;
  if (!me || !(dot = strrchr(++me, '.'))) return 0;
  for (k = 0; k < 6 && strcmp(dot + 1, ext[k]); k++) ;
  if (k == 6) return 0;
  for (k = 0; k < 4; k++) if (strncmp(me, stage[k], strlen(stage[k])) == 0) return 0;
  for (last = dot; last > me && last[-1] != '_'; last--) ;
  if (last == me) return 0;
  if ((size_t)(dot - last) == n && strncmp(last, who, n) == 0) return 1;
  if (strncmp(me, who, n) || me[n] != '_') return 0;
  for (k = 0; k < 26; k++)
    if (strlen(g_who[k]) == (size_t)(dot - last) && strncmp(last, g_who[k], (size_t)(dot - last)) == 0) return 0;
  return 1;
}

/* Until the next fight is loaded: keeps the files of the fighters it will have at hand. want[0] is the player, want[1] the
 * rival, the others the ones who come after him in an endurance match. */
#define PF_WHO 4
static void pf_watch(void) {
  extern int CurrentTask, FE_CurrentTask, Stage;
  extern long Character1, Character2, GameMode, Destiny, OpponentTowerList[], EnduranceTowerList[], EnduranceMatchTable2[];
  int have[PF_WHO] = { -1, -1, -1, -1 };
  while (!g_pf_over) {
    int want[PF_WHO], fe = FE_CurrentTask, p, k;
    memcpy(want, have, sizeof want);
    if (CurrentTask == 3) {                /* the front end */
      want[0] = (int)Character1;
      if (fe == 34) { want[1] = (int)Character2; want[2] = want[3] = -1; }       /* FE_Task_VS_Screen */
      if (GameMode == 0 && (fe == 28 || fe == 34)) {                             /* FE_Task_Tower */
        long d = Destiny < 0 ? 0 : Destiny, at = d * 11 + Stage;
        if (d < 4 && at >= 0 && at < 44) {
          long e = EnduranceTowerList[at];
          if (fe == 28) want[1] = (int)OpponentTowerList[at];                    /* FE_Task_VS_Screen_Init's rule */
          want[2] = want[3] = -1;
          if (e == 2) { want[1] = 18; want[2] = 5; want[3] = 15; }               /* InitEnduranceMatch's */
          else if (e) { want[1] = (int)EnduranceMatchTable2[d * 2]; want[2] = (int)EnduranceMatchTable2[d * 2 + 1]; }
        }
      }
    }
    sceKernelDelayThread(50000);
    for (p = 0; p < PF_WHO && !g_pf_over; p++) {
      int old = have[p], now = want[p], drop, add;
      if (now >= 26) now = -1;
      if (now == old || (now < 0 && p < 2)) continue;
      have[p] = now;
      drop = old >= 0; add = now >= 0;
      for (k = 0; k < PF_WHO; k++) {
        if (have[k] == old || want[k] == old) drop = 0;      /* he is still wanted in another place */
        if (k != p && have[k] == now) add = 0;               /* read already */
      }
      for (uint32_t i = 0; (drop || add) && i < g_pak_n && !g_pf_over; i++) {
        if (drop && g_pf[i] == PF_READY && pf_his((int)i, g_who[old]) && !g_pf_listed[i]) {
          lock();                          /* another was chosen in his place */
          if (g_pf[i] == PF_READY) { free(g_pf_buf[i]); g_pf_buf[i] = NULL; g_pf_held -= g_pak_e[i].size; g_pf[i] = PF_NONE; }
          unlock();
        }
        if (add && pf_his((int)i, g_who[now])) pf_read_one((int)i, 0);
      }
    }
  }
}

static int pf_thread(SceSize a, void *b) {
  extern int vita_core4_join(const char *name, int level, int only4);
  (void)a; (void)b;
  vita_core4_join("readahead", 2, 0);
  for (int phase = 0; ; phase = phase ? 2 : 1) {
    unsigned long long t0 = sceKernelGetProcessTimeWide();
    if (phase < 2) pf_read_list(g_pf_lists[phase]);
    vita_pf_done_ms = (unsigned)((sceKernelGetProcessTimeWide() - t0) / 1000ull);
    if (phase) pf_watch();
    while (!g_pf_over) sceKernelDelayThread(50000);
    sceKernelDelayThread(100000);          /* an open that was under way */
    while (g_png_running) sceKernelDelayThread(10000);
    lock();
    for (uint32_t i = 0; i < g_pak_n; i++)
      if (g_pf_buf[i]) { free(g_pf_buf[i]); g_pf_buf[i] = NULL; }
    free((void *)g_png); g_png = NULL;
    free(g_png_list); g_png_list = NULL;
    free(g_png_out); g_png_out = NULL;
    g_png_n = 0;
    unlock();
    if (phase < 2) pf_write_list(phase);
    lock();
    memset((void *)g_pf, PF_NONE, g_pak_n);
    memset(g_pf_seen, 0, g_pak_n);
    memset(g_pf_listed, 0, g_pak_n);
    g_pf_nrec = 0; g_pf_held = 0; g_pf_rec_on = 0;
    vita_pf_files = vita_pf_kb = vita_pf_used = vita_pf_done_ms = vita_png_done = vita_png_used = 0;
    g_pf_phase = phase ? 2 : 1;
    g_pf_over = 0;
    unlock();
  }
  return 0;
}

/* A load begins, and ends (vita_log.c). The end answers 1 when what was being read ahead was for it. */
void vita_prefetch_load(void) { if (g_pf && !g_pf_over && g_pf_phase) g_pf_rec_on = 1; }
int vita_prefetch_end(const char *what) {
  if (!g_pf || g_pf_over) return 0;
  if (g_pf_phase && strcmp(what, "fight") != 0) {   /* the menus again: not what is being read for */
    lock();
    g_pf_rec_on = 0; g_pf_nrec = 0; memset(g_pf_seen, 0, g_pak_n);
    unlock();
    return 0;
  }
  g_pf_over = 1;
  return 1;
}

void vita_prefetch_start(int on) {         /* after vita_pak_cache_init, whose memory it fills */
  extern int vita_helper_cores(void);
  if (!on) return;
  pak_find(ASSETS "x");                    /* opens the pack if nothing has */
  if (g_pak_fd < 0) return;
  volatile unsigned char *st = (volatile unsigned char *)calloc(g_pak_n, 1);
  g_pf_seen = (unsigned char *)calloc(g_pak_n, 1);
  g_pf_listed = (unsigned char *)calloc(g_pak_n, 1);
  g_pf_buf = (unsigned char **)calloc(g_pak_n, sizeof *g_pf_buf);
  g_pf_rec = (uint32_t *)malloc(g_pak_n * sizeof *g_pf_rec);
  if (!st || !g_pf_seen || !g_pf_listed || !g_pf_buf || !g_pf_rec) return;
  SceUID t = sceKernelCreateThread("umk3_readahead", pf_thread, 0x10000100, 0x4000, 0, vita_helper_cores(), NULL);
  if (t < 0) return;
  g_pf = st;
  __sync_synchronize();
  sceKernelStartThread(t, 0, NULL);
}

static FILE *pak_open(int i, const char *mode) {
  const pak_ent_t *e = &g_pak_e[i];
  unsigned long long t0 = sceKernelGetProcessTimeWide();
  pak_file_t *f = (pak_file_t *)malloc(sizeof *f);
  if (!f) return NULL;
  f->size = e->size; f->pos = 0;
  f->buf = pf_take(i);                     /* before looking for a copy: it waits for the one being made */
  const unsigned char *kept = !f->buf && g_pak_ram ? g_pak_ram[i] : NULL;
  if (!f->buf) {
    f->buf = (unsigned char *)malloc(e->size ? e->size : 1);
    if (!f->buf) { free(f); return NULL; }
    if (kept) { __sync_synchronize(); sceClibMemcpy(f->buf, kept, e->size); }
    else if (!pak_pread(e, f->buf)) { free(f->buf); free(f); return NULL; }
    else pak_keep(i, f->buf);
  }
  (void)mode;
  FILE *fp = funopen(f, pak_read, NULL, pak_seek, pak_close);
  if (!fp) { free(f->buf); free(f); return NULL; }
  vita_pak_hits++;
  {
    static unsigned long long us, ram_us;    /* added up in us: most of these take under 1 ms */
    unsigned long long d = sceKernelGetProcessTimeWide() - t0;
    us += d; vita_pak_ms = (unsigned)(us / 1000ull);
    if (kept) { ram_us += d; vita_pak_ram_ms = (unsigned)(ram_us / 1000ull); vita_pak_ram_hits++; }
  }
  return fp;
}

/* If the game CREATES a file inside res/, that folder's index is stale: it is switched off. */
static void invalidate_dir(const char *q) {
  if (strncmp(q, ASSETS, sizeof(ASSETS) - 1) != 0) return;
  const char *slash = strrchr(q, '/');
  if (!slash) return;
  size_t dl = (size_t)(slash - q);
  if (dl >= 256) return;
  char dir[256];
  memcpy(dir, q, dl);
  dir[dl] = 0;
  lock();
  for (int i = 0; i < g_ndirs; i++)
    if (strcmp(g_dirs[i].path, dir) == 0) g_dirs[i].ok = 0;
  unlock();
}

/* ---------------------------------------------------------------- wrappers */
FILE *__real_fopen(const char *, const char *);

/* DIAGNOSTIC logs (ani_bad, sleep_bad, cursor_bad, ani_site, corrupt, threads): opening and closing a file on the SD costs
 * on the order of 1 SECOND on the Vita, and each event landed in the middle of a combo (6 fps). Off by default; diag=1 in
 * vita.cfg turns them back on. The game does not notice: fopen returns NULL and the logs already handle that case. */
volatile int vita_diag = 0;
static int vita_diag_file(const char *q) {
  static const char *const names[] = { "ani_bad.txt", "sleep_bad.txt", "cursor_bad.txt", "ani_site.txt", "corrupt.txt", "threads.txt", 0 };
  const char *b = strrchr(q, '/');
  b = b ? b + 1 : q;
  for (int k = 0; names[k]; k++) if (!strcmp(b, names[k])) return 1;
  return 0;
}
int __real_open(const char *, int, ...);
int __real_stat(const char *, struct stat *);
int __real_access(const char *, int);
DIR *__real_opendir(const char *);
int __real_mkdir(const char *, mode_t);
int __real_remove(const char *);
int __real_rename(const char *, const char *);

/* DIAGNOSTIC: notes in ux0:data/umk3/missing.txt the files the game asked for that do NOT exist
   (not counting the .pvr/.png variants it tries blindly). Each name once. */
static char g_missed[300][180];
static int g_nmissed;
static void note_miss(const char *q) {
  if (!vita_diag) return;                   /* writing to the SD mid-game causes hitches: diag=1 only */
  const char *dot = strrchr(q, '.');
  if (dot && (strcasecmp(dot, ".pvr") == 0 || strcasecmp(dot, ".png") == 0)) return;
  lock();
  int seen = 0;
  for (int i = 0; i < g_nmissed && !seen; i++) seen = strcmp(g_missed[i], q) == 0;
  int idx = -1;
  if (!seen && g_nmissed < 300) { idx = g_nmissed++; snprintf(g_missed[idx], sizeof g_missed[idx], "%s", q); }
  unlock();
  if (idx >= 0) {
    FILE *f = __real_fopen("ux0:data/umk3/missing.txt", "a");
    if (f) { fprintf(f, "%s\n", g_missed[idx]); fclose(f); }
  }
}

FILE *__wrap_fopen(const char *p, const char *m) {
  char b[512], c[512];
  const char *q = fix(p, b, sizeof b);
  vita_open_count++;
  if (!vita_diag && m && m[0] != 'r' && vita_diag_file(q)) { errno = EACCES; return NULL; }
  strncpy(vita_last_open, q, sizeof vita_last_open - 1);
  if (m && m[0] == 'r' && !strchr(m, '+')) {                      /* read only */
    int pi = pak_find(q);
    if (pi >= 0) {
      FILE *pf = pak_open(pi, "rb");
      if (pf) return pf;
    }
    if (!asset_resolve(q, c, sizeof c)) {
      vita_fast_miss++; vita_open_fail++; note_miss(q); errno = ENOENT; return NULL;
    }
    q = c;
  }
  unsigned long long _p0 = vita_prof ? sceKernelGetProcessTimeWide() : 0;
  FILE *f = __real_fopen(q, m);
  if (vita_prof) { vita_prof_us[8] += sceKernelGetProcessTimeWide() - _p0; vita_prof_n[8]++; }
  if (!f) { vita_open_fail++; if (m && m[0] == 'r') note_miss(q); }
  else if (!(m && m[0] == 'r' && !strchr(m, '+'))) { invalidate_dir(q); pak_kill(q); }
  return f;
}
int __wrap_open(const char *p, int fl, ...) {
  char b[512], c[512];
  va_list ap; va_start(ap, fl); int mode = va_arg(ap, int); va_end(ap);
  const char *q = fix(p, b, sizeof b);
  if ((fl & O_ACCMODE) == O_RDONLY) {
    if (!asset_resolve(q, c, sizeof c)) { errno = ENOENT; return -1; }
    q = c;
  }
  int r = __real_open(q, fl, mode);
  if (r >= 0 && (fl & O_ACCMODE) != O_RDONLY) { invalidate_dir(q); pak_kill(q); }
  return r;
}
int __wrap_stat(const char *p, struct stat *st) {
  char b[512], c[512];
  const char *q = fix(p, b, sizeof b);
  int pi = pak_find(q);
  if (pi >= 0 && st) {
    memset(st, 0, sizeof *st);
    st->st_mode = S_IFREG | 0444;
    st->st_size = (off_t)g_pak_e[pi].size;
    return 0;
  }
  if (!asset_resolve(q, c, sizeof c)) { errno = ENOENT; return -1; }
  return __real_stat(c, st);
}
int __wrap_access(const char *p, int m) {
  char b[512], c[512];
  const char *q = fix(p, b, sizeof b);
  if (!(m & W_OK) && pak_find(q) >= 0) return 0;
  if (!asset_resolve(q, c, sizeof c)) { errno = ENOENT; return -1; }
  return __real_access(c, m);
}
DIR *__wrap_opendir(const char *p) { char b[512]; return __real_opendir(fix(p, b, sizeof b)); }
int __wrap_mkdir(const char *p, mode_t m) { char b[512]; return __real_mkdir(fix(p, b, sizeof b), m); }
int __wrap_remove(const char *p) { char b[512]; const char *q = fix(p, b, sizeof b); pak_kill(q); invalidate_dir(q); return __real_remove(q); }
int __wrap_rename(const char *a, const char *c) {
  char b1[512], b2[512];
  const char *qa = fix(a, b1, sizeof b1), *qc = fix(c, b2, sizeof b2);
  pak_kill(qa); pak_kill(qc); invalidate_dir(qa); invalidate_dir(qc);
  return __real_rename(qa, qc);
}

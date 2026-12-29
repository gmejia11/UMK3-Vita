/* vita_core4.c -- the Vita's fourth CPU core for background threads, when a plugin allows it.
 *
 * The system keeps core 3 (affinity 0x80000, SCE_KERNEL_CPU_MASK_SYSTEM) for itself and refuses that mask to a game.
 * GrapheneCt's CapUnlocker, a kernel plugin the player installs, lifts the check. Nothing here needs it: each thread
 * asks for core 3, reads its mask back, and goes back to the mask it had when it was refused.
 *
 * Only threads the game does not wait for on every frame go there: the system's own processes share that core.
 * vita.cfg core4=0 off, 1 the sound mixer only, 2 (default) also the display queue, the log and, with par=1, one more
 * texture decoding thread. The game's own thread never moves.
 *
 * The way of asking (move the thread, read the mask, fall back) is the one Halo CE's Vita port uses
 * (github.com/ChupathingyCE/halo-ce-vita); the code is this port's own. */
#include <stdio.h>
#include <string.h>
#include <vitaGL.h>
#include <psp2/kernel/cpu.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

volatile int vita_core4 = -1;         /* the level; -1 until vita.cfg has been read */

typedef struct { const char *name; SceUID id; int on4; unsigned long long run; volatile int used; } watched_t;
#define WATCH_MAX 8
static watched_t g_watch[WATCH_MAX];
static volatile int g_nwatch;

/* Adds the calling thread to the "cores:" line of the log. */
static void watch(const char *name, int on4) {
  int i = __sync_fetch_and_add(&g_nwatch, 1);
  if (i >= WATCH_MAX) return;
  g_watch[i].name = name;
  g_watch[i].id = sceKernelGetThreadId();
  g_watch[i].on4 = on4;
  __sync_synchronize();
  g_watch[i].used = 1;
}

/* The calling thread to core 3 if core4 is at `level` or above. 1 = it is there now. Call once per thread. */
int vita_core4_join(const char *name, int level) {
  extern void vita_log_line(const char *s);
  SceUID self = sceKernelGetThreadId();
  char line[160];
  int before, r, after;
  if (vita_core4 < level) { watch(name, 0); return 0; }
  before = sceKernelGetThreadCpuAffinityMask(self);
  r = sceKernelChangeThreadCpuAffinityMask(self, SCE_KERNEL_CPU_MASK_SYSTEM);
  after = sceKernelGetThreadCpuAffinityMask(self);
  if (r >= 0 && after == SCE_KERNEL_CPU_MASK_SYSTEM) {
    snprintf(line, sizeof line, "core4: %s on core 3 (mask was 0x%x)\n", name, (unsigned)before);
    vita_log_line(line);
    watch(name, 1);
    return 1;
  }
  if (after != before && before >= 0) sceKernelChangeThreadCpuAffinityMask(self, before);
  snprintf(line, sizeof line, "core4: %s stays on cores 0-2 (0x%08x; is CapUnlocker installed?)\n", name, (unsigned)r);
  vita_log_line(line);
  watch(name, 0);
  return 0;
}

/* SDL_mixer calls this at the end of every mix, on its audio thread. The mix itself is not touched. */
void vita_core4_audio(void *udata, unsigned char *stream, int len) {
  static SceUID asked;                /* the thread that asked: a new one when the audio is opened again */
  SceUID self = sceKernelGetThreadId();
  (void)udata; (void)stream; (void)len;
  if (vita_core4 < 0 || self == asked) return;       /* vita.cfg not read yet: at the next mix */
  asked = self;
  vita_core4_join("audio", 1);
}

/* vitaGL calls this on GXM's display queue thread, before each flip. */
static void on_display(void *framebuf) {
  static int done;
  (void)framebuf;
  if (!done && vita_core4 >= 0) { done = 1; vita_core4_join("display", 2); }
}

/* From plat_open, once vita.cfg is read and vitaGL is up; on the game's thread. */
void vita_core4_start(int level) {
  watch("game", 0);
  __sync_synchronize();
  vita_core4 = level < 0 ? 0 : level > 2 ? 2 : level;
  vglSetDisplayCallback(on_display);
}

/* The log's "cores:" line (prof=1): how busy each core was since the last one, and each watched thread's share of one
 * core. From the kernel's idle clocks and run clocks (microseconds). Empty the first time. Log thread only. */
void vita_core4_report(char *out, int size) {
  static SceKernelSystemInfo old;
  static unsigned long long old_t;
  SceKernelSystemInfo now;
  unsigned long long t = sceKernelGetProcessTimeWide(), dt = t - old_t;
  int first = old_t == 0, n = 0, i, count = g_nwatch < WATCH_MAX ? g_nwatch : WATCH_MAX;

  out[0] = 0;
  memset(&now, 0, sizeof now);
  now.size = sizeof now;
  if (sceKernelGetSystemInfo(&now) < 0) return;
  if (!first) n = snprintf(out, size, "  cores:");
  for (i = 0; i < 4 && !first && n < size; i++) {
    unsigned long long idle = now.cpuInfo[i].idleClock - old.cpuInfo[i].idleClock;
    n += snprintf(out + n, size - n, " %d=%u%%", i, idle >= dt ? 0u : (unsigned)(100 - idle * 100 / dt));
  }
  if (!first && n < size) n += snprintf(out + n, size - n, "  threads:");
  for (i = 0; i < count; i++) {
    SceKernelThreadInfo ti;
    if (!g_watch[i].used) continue;
    memset(&ti, 0, sizeof ti);
    ti.size = sizeof ti;
    if (sceKernelGetThreadInfo(g_watch[i].id, &ti) < 0) continue;
    if (!first && g_watch[i].run && n < size)
      n += snprintf(out + n, size - n, " %s%s=%u%%", g_watch[i].name, g_watch[i].on4 ? "[core 3]" : "",
                    (unsigned)((ti.runClocks - g_watch[i].run) * 100 / dt));
    g_watch[i].run = ti.runClocks;
  }
  if (!first && n < size) snprintf(out + n, size - n, "\n");
  old = now;
  old_t = t;
}

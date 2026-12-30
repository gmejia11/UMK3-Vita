/* vita_core4.c -- which CPU cores the port's threads run on, and the Vita's fourth core when a plugin allows it.
 *
 * cores=1 (vita.cfg, default): the game's thread, where nearly all the work is, has core 0 to itself; the sound mixer, the
 * display queue, the log, vitaGL's garbage collector and the workers of vita_par.c run on cores 1-2 and never put it off.
 * cores=0 leaves every thread on cores 0-2, as the system hands them out.
 *
 * The system keeps core 3 (affinity 0x80000, SCE_KERNEL_CPU_MASK_SYSTEM) for itself and refuses a mask with it to a game.
 * GrapheneCt's CapUnlocker, a kernel plugin the player installs, lifts the check. With it the helpers may run on core 3 as
 * well. It is added to their cores, never their only choice: the system's own processes share it. Without it the mask is
 * refused and they keep cores 1-2. core4=0 off, 1 the sound mixer only, 2 (default) also the display queue, the log and, with
 * par=1, one more texture decoding thread.
 *
 * The placement is the one the maintainer's other Vita ports use (Ridge Racer Slipstream, Halo Spartan Assault, BioShock). */
#include <stdio.h>
#include <string.h>
#include <vitaGL.h>
#include <psp2/kernel/cpu.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

volatile int vita_core4 = -1;         /* the level; -1 until vita.cfg has been read */
static int g_helpers = SCE_KERNEL_CPU_MASK_USER_ALL;   /* the helpers' cores, core 3 aside */

typedef struct { const char *name; SceUID id; int on4; unsigned long long run; volatile int used; } watched_t;
#define WATCH_MAX 12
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

/* Moves the calling thread to `mask`; 1 = done. A mask with core 3 is refused without the plugin. */
static int move(int mask) {
  SceUID self = sceKernelGetThreadId();
  return sceKernelChangeThreadCpuAffinityMask(self, mask) >= 0 && sceKernelGetThreadCpuAffinityMask(self) == mask;
}

/* The calling thread to the helpers' cores, and core 3 too if core4 is at `level` or above. only4 = core 3 or nothing (an
 * extra worker is of no use on the others' cores). 1 = it may use core 3. Call once per thread, once vita.cfg is read. */
int vita_core4_join(const char *name, int level, int only4) {
  extern void vita_log_line(const char *s);
  char line[160];
  int ok = 0;
  if (vita_core4 >= level) {
    ok = move(only4 ? SCE_KERNEL_CPU_MASK_SYSTEM : g_helpers | SCE_KERNEL_CPU_MASK_SYSTEM);
    snprintf(line, sizeof line, ok ? "core4: %s may use core 3\n" : "core4: %s: no core 3 (is CapUnlocker installed?)\n", name);
    vita_log_line(line);
  }
  if (!ok && !only4) move(g_helpers);
  watch(name, ok);
  return ok;
}

/* SDL_mixer calls this at the end of every mix, on its audio thread. The mix itself is not touched. */
void vita_core4_audio(void *udata, unsigned char *stream, int len) {
  static SceUID asked;                /* the thread that asked: a new one when the audio is opened again */
  SceUID self = sceKernelGetThreadId();
  (void)udata; (void)stream; (void)len;
  if (vita_core4 < 0 || self == asked) return;       /* vita.cfg not read yet: at the next mix */
  asked = self;
  vita_core4_join("audio", 1, 0);
}

/* vitaGL calls this on GXM's display queue thread, before each flip. */
static void on_display(void *framebuf) {
  static int done;
  (void)framebuf;
  if (!done && vita_core4 >= 0) { done = 1; vita_core4_join("display", 2, 0); }
}

/* From plat_open, before vglInit, which starts the garbage collector's thread. */
void vita_cores_setup(int pin) {
  if (!pin) return;
  g_helpers = SCE_KERNEL_CPU_MASK_USER_1 | SCE_KERNEL_CPU_MASK_USER_2;
  vglSetupGarbageCollector(0x10000100, g_helpers);     /* vitaGL's own priority */
}
int vita_helper_cores(void) { return g_helpers; }      /* for vita_par.c's workers */

/* From plat_open, once vita.cfg is read and vitaGL is up; on the game's thread. */
void vita_core4_start(int level) {
  extern void vita_log_line(const char *s);
  if (g_helpers != SCE_KERNEL_CPU_MASK_USER_ALL)
    vita_log_line(move(SCE_KERNEL_CPU_MASK_USER_0) ? "cores: game on core 0, the rest on 1-2\n" : "cores: the game's thread was not moved\n");
  watch("game", 0);
  __sync_synchronize();
  vita_core4 = level < 0 ? 0 : level > 2 ? 2 : level;
  vglSetDisplayCallback(on_display);
}

/* The log's "cores:" line (prof=1): how busy each core was since the last one, and each watched thread's share of one
 * core and the core it last ran on ("+" = it may use core 3). From the kernel's idle clocks and run clocks (microseconds). Empty the first time. Log thread only. */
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
      n += snprintf(out + n, size - n, " %s%s(cpu %d)=%u%%", g_watch[i].name, g_watch[i].on4 ? "+" : "",
                    (int)ti.lastExecutedCpuId, (unsigned)((ti.runClocks - g_watch[i].run) * 100 / dt));
    g_watch[i].run = ti.runClocks;
  }
  if (!first && n < size) snprintf(out + n, size - n, "\n");
  old = now;
  old_t = t;
}

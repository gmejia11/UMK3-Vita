/* vita_par.c -- a thread pool for lime_par_for (texture decoding) on the Vita.
 * Enabled with par=1 in ux0:data/umk3/vita.cfg; off, everything goes through par.c's own implementation.
 * The calling thread works too (with NW=2 workers that is 3 threads, the 3 cores the Vita gives an app).
 * vita_par_frame is the same for work a frame waits for (blood, draw_gl.c), whatever par= says: cores 0-2 only, since the
 * system's own processes can hold a thread up on the 4th.
 * With CapUnlocker and core4=2 there is one more worker, on the 4th core; without them it ends as it starts. */
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

typedef void (*par_fn)(void *ctx, int lo, int hi);

volatile int vita_par = 0;

void __real_lime_par_for(int n, par_fn fn, void *ctx);
int  __real_lime_par_threads(void);

#define NW 2
static SceUID g_go, g_go4, g_ack;
static par_fn g_fn;
static void *g_ctx;
static int g_n, g_chunk, g_chunks;
static volatile int g_next;
static int g_nw = -1;                 /* workers on cores 0-2; -1 = not started */
static int g_n4;                      /* 1 = and one on core 3 */

static void run_chunks(void) {
  for (;;) {
    int c = __sync_fetch_and_add(&g_next, 1);
    if (c >= g_chunks) return;
    int lo = c * g_chunk;
    int hi = lo + g_chunk < g_n ? lo + g_chunk : g_n;
    g_fn(g_ctx, lo, hi);
  }
}

static int worker(SceSize args, void *argp) {
  SceUID go = args == sizeof(SceUID) ? *(SceUID *)argp : g_go;
  for (;;) {
    sceKernelWaitSema(go, 1, 0);
    run_chunks();
    sceKernelSignalSema(g_ack, 1);    /* each worker signals when done: nobody is left "halfway" when the job ends */
  }
  return 0;
}

/* The worker for core 3: refused there, it would only compete with the other three, so it does not stay. Its priority is
 * one below theirs: the sound mixer shares that core. */
static volatile int g_w4;             /* 0 = asking, 1 = there, -1 = no */
static int worker4(SceSize args, void *argp) {
  extern int vita_core4_join(const char *name, int level, int only4);
  int ok = vita_core4_join("decode", 2, 1);
  g_w4 = ok ? 1 : -1;
  sceKernelSignalSema(g_ack, 1);
  if (!ok) return sceKernelExitDeleteThread(0);
  (void)args; (void)argp;
  return worker(sizeof g_go4, &g_go4);
}

static void start(void) {
  extern int vita_helper_cores(void);
  g_nw = 0;
  g_go = sceKernelCreateSema("umk3_par_go", 0, 0, 64, 0);
  g_ack = sceKernelCreateSema("umk3_par_ack", 0, 0, 64, 0);
  if (g_go < 0 || g_ack < 0) return;
  int prio = sceKernelGetThreadCurrentPriority();
  for (int i = 0; i < NW; i++) {
    SceUID t = sceKernelCreateThread("umk3_par", worker, prio, 0x40000, 0, vita_helper_cores(), 0);
    if (t < 0) break;
    sceKernelStartThread(t, 0, 0);
    g_nw++;
  }
}

static void start4(void) {
  extern volatile int vita_core4;
  static int asked;
  if (asked) return;
  asked = 1;
  if (g_nw < 0) start();
  if (g_nw > 0 && vita_core4 >= 2) {
    g_go4 = sceKernelCreateSema("umk3_par_go4", 0, 0, 64, 0);
    if (g_go4 < 0) return;
    SceUID t = sceKernelCreateThread("umk3_par4", worker4, sceKernelGetThreadCurrentPriority() + 1, 0x40000, 0, 0, 0);
    if (t >= 0 && sceKernelStartThread(t, 0, 0) >= 0) {
      sceKernelWaitSema(g_ack, 1, 0);                 /* its answer */
      if (g_w4 == 1) g_n4 = 1;
    }
  }
}

static void run(int n, par_fn fn, void *ctx, int use4) {
  int w = g_nw + use4;
  if (n <= 0) return;
  if (w <= 0 || n < 2) { fn(ctx, 0, n); return; }
  int chunks = (w + 1) * 4;                          /* four pieces per thread: a slow one does not hold the others back */
  if (chunks > n) chunks = n;
  g_fn = fn; g_ctx = ctx; g_n = n;
  g_chunk = (n + chunks - 1) / chunks;
  g_chunks = (n + g_chunk - 1) / g_chunk;
  g_next = 0;
  __sync_synchronize();
  for (int i = 0; i < g_nw; i++) sceKernelSignalSema(g_go, 1);
  if (use4) sceKernelSignalSema(g_go4, 1);
  run_chunks();                                      /* the caller works too */
  for (int i = 0; i < w; i++) sceKernelWaitSema(g_ack, 1, 0);
  __sync_synchronize();
}

int __wrap_lime_par_threads(void) {
  if (!vita_par) return __real_lime_par_threads();
  start4();
  return g_nw + g_n4 + 1;
}

void __wrap_lime_par_for(int n, par_fn fn, void *ctx) {
  if (!vita_par) { __real_lime_par_for(n, fn, ctx); return; }
  start4();
  run(n, fn, ctx, g_n4);
}

/* From the game's thread only, as lime_par_for is: there is one job at a time. */
void vita_par_frame(int n, par_fn fn, void *ctx) {
  if (g_nw < 0) start();
  run(n, fn, ctx, 0);
}

unsigned vita_us(void) { return (unsigned)sceKernelGetProcessTimeWide(); }

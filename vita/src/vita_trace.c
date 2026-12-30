/* vita_trace.c -- diagnostics: marks which audio function the main thread is in.
   Enabled through -Wl,--wrap (see vita.cmake). vita_log.c prints vita_stage every 2 s. */
const char *volatile vita_stage = "";

#define ENTER(n)  (vita_stage = n)
#define LEAVE(n)  (vita_stage = "after:" n)

/* MUSIC FROM MEMORY. SDL_mixer reads the .mp3 as it plays, on its own thread, with the audio lock held, and the game's thread
   waits for that lock at every sound. On a real Vita one such read of 114 KB took 4.9 s in the middle of a fight, and the game
   stood still. So a song is read whole when it is loaded (the longest is 5.6 MB) and its memory freed with it.
   Not through fopen and a stream of our own: SDL_RWFromFile refuses what is not a real file.
   vita.cfg musicmem=0, or anything that fails here = the ordinary way. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <SDL.h>
#include <SDL_mixer.h>
volatile int vita_musicmem = 1;
static void *g_song;                       /* the music whose bytes are in g_song_buf: the game has one at a time */
static unsigned char *g_song_buf;

static void *music_from_memory(const char *path) {
  const char *dot = path ? strrchr(path, '.') : NULL;
  if (!vita_musicmem || g_song || !dot || strcasecmp(dot, ".mp3") != 0) return NULL;
  FILE *fp = fopen(path, "rb");
  if (!fp) return NULL;
  setvbuf(fp, NULL, _IONBF, 0);            /* straight into the buffer, in big reads */
  long n = fseek(fp, 0, SEEK_END) == 0 ? ftell(fp) : 0;
  unsigned char *b = n > 0 && n <= (16 << 20) && fseek(fp, 0, SEEK_SET) == 0 ? (unsigned char *)malloc((size_t)n) : NULL;
  int ok = b && fread(b, 1, (size_t)n, fp) == (size_t)n;
  fclose(fp);
  void *m = NULL;
  if (ok) {
    SDL_RWops *rw = SDL_RWFromConstMem(b, (int)n);
    if (rw) m = Mix_LoadMUSType_RW(rw, MUS_MP3, 1);
  }
  if (!m) { free(b); return NULL; }
  g_song = m;
  g_song_buf = b;
  return m;
}

void *__real_Mix_LoadMUS(const char *);
void *__wrap_Mix_LoadMUS(const char *f) {
  ENTER("Mix_LoadMUS");
  void *r = music_from_memory(f);
  if (!r) r = __real_Mix_LoadMUS(f);
  LEAVE("Mix_LoadMUS");
  return r;
}
void __real_Mix_FreeMusic(void *);
void __wrap_Mix_FreeMusic(void *m) {
  ENTER("Mix_FreeMusic");
  __real_Mix_FreeMusic(m);
  if (m && m == g_song) { free(g_song_buf); g_song_buf = NULL; g_song = NULL; }
  LEAVE("Mix_FreeMusic");
}
int __real_Mix_PlayMusic(void *, int);
int __wrap_Mix_PlayMusic(void *m, int l) { ENTER("Mix_PlayMusic"); int r = __real_Mix_PlayMusic(m, l); LEAVE("Mix_PlayMusic"); return r; }
int __real_Mix_FadeInMusic(void *, int, int);
int __wrap_Mix_FadeInMusic(void *m, int l, int ms) { ENTER("Mix_FadeInMusic"); int r = __real_Mix_FadeInMusic(m, l, ms); LEAVE("Mix_FadeInMusic"); return r; }
int __real_Mix_HaltMusic(void);
int __wrap_Mix_HaltMusic(void) { ENTER("Mix_HaltMusic"); int r = __real_Mix_HaltMusic(); LEAVE("Mix_HaltMusic"); return r; }
int __real_Mix_FadeOutMusic(int);
int __wrap_Mix_FadeOutMusic(int ms) { ENTER("Mix_FadeOutMusic"); int r = __real_Mix_FadeOutMusic(ms); LEAVE("Mix_FadeOutMusic"); return r; }
void __real_SDL_LockAudio(void);
void __wrap_SDL_LockAudio(void) { ENTER("SDL_LockAudio"); __real_SDL_LockAudio(); LEAVE("SDL_LockAudio"); }
void __real_SDL_LockAudioDevice(unsigned);
void __wrap_SDL_LockAudioDevice(unsigned d) { ENTER("SDL_LockAudioDevice"); __real_SDL_LockAudioDevice(d); LEAVE("SDL_LockAudioDevice"); }
void __real_SDL_CloseAudioDevice(unsigned);
void __wrap_SDL_CloseAudioDevice(unsigned d) { ENTER("SDL_CloseAudioDevice"); __real_SDL_CloseAudioDevice(d); LEAVE("SDL_CloseAudioDevice"); }
void __real_SDL_PauseAudioDevice(unsigned, int);
void __wrap_SDL_PauseAudioDevice(unsigned d, int p) { ENTER("SDL_PauseAudioDevice"); __real_SDL_PauseAudioDevice(d, p); LEAVE("SDL_PauseAudioDevice"); }
void __real_SDL_WaitThread(void *, int *);
void __wrap_SDL_WaitThread(void *t, int *s) { ENTER("SDL_WaitThread"); __real_SDL_WaitThread(t, s); LEAVE("SDL_WaitThread"); }

/* --- vitaGL: gpu_alloc_mapped_temp (temporary GPU memory for vertex arrays) --- */
volatile unsigned vita_alloc_in, vita_alloc_kb, vita_alloc_max_kb, vita_alloc_n;
/* (wrapper removed: gpu_alloc_mapped_temp is not a linkable symbol, it is a macro or inline) */

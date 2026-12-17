#ifndef FAKESDL_H
#define FAKESDL_H
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

typedef uint32_t Uint32;
typedef struct SDL_Window SDL_Window;
typedef struct SDL_Event SDL_Event;
typedef struct SDL_KeyboardEvent SDL_KeyboardEvent;

static inline Uint32 SDL_GetTicks(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (Uint32)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
}

static inline void SDL_Delay(Uint32 ms) {
  struct timespec req = { (time_t)(ms / 1000u), (long)(ms % 1000u) * 1000000L };
  nanosleep(&req, NULL);
}

static inline char *SDL_GetBasePath(void) {
  const char *d = getenv("HPROXY_LIB_DIR");
  if (!d || !*d) d = "./";
  size_t n = strlen(d);
  int needSlash = d[n - 1] != '/';
  char *out = (char *)malloc(n + (size_t)needSlash + 1);
  if (!out) return NULL;
  memcpy(out, d, n);
  if (needSlash) out[n++] = '/';
  out[n] = '\0';
  return out;
}

static inline void SDL_free(void *p) { free(p); }
#endif

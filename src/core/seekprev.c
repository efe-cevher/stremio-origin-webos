/* Seek previews (see seekprev.h). One context per film: the main thread owns the picture side (lookups, the one
   texture), a fetch thread reads keyframes one at a time, a decode thread turns them into small pictures. Both
   threads hold the context until they see it closed, so closing never waits on a read in flight. */
#include "core/seekprev.h"
#include "core/prevspike.h"
#include "core/sbdts.h"
#include "core/net.h"
#include "core/store.h"
#include "core/video.h"
#include "platform/plat.h"
#include "ui/gfx.h"
#include <SDL2/SDL.h>
#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/resource.h>
#include <sys/syscall.h>
#endif

int stbi_write_jpg_to_func(void (*fn)(void *, void *, int), void *ctx, int x, int y, int comp, const void *data, int quality);
unsigned char *stbi_load_from_memory(const unsigned char *buf, int len, int *x, int *y, int *comp, int req);
void stbi_image_free(void *p);
int (*sp_metered)(void); /* set by a platform that knows its link is metered (a phone on mobile data) */

static NetRange *pool[10]; static int npool; static pthread_mutex_t poolMu = PTHREAD_MUTEX_INITIALIZER; static MkvSession *warmFor;
static __thread NetRange *fnet; static __thread long fguess = 192 * 1024; /* (each fetch thread its own connection: a film closing while the next opens never shares one) */
#ifdef SB_PHONE
#define RING 64     /* pictures kept ready to draw (64 x 256 x 144: about 7 MB) */
#else
#define RING 24     /* a TV: pictures kept ready to draw (24 x 384 x 216: about 6 MB) */
#endif
#define SPREAD 96   /* the first pass over the film (8, 24, 48, 96 evenly) */
#define DENSE 60.0  /* the slide across the picture: every keyframe within this of the finger */
#define WIFI_CAP (3L << 20)
#define METER_CAP (1L << 20)

static double mono(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static double cpu_ms(void) { struct timespec t; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static void nice_to(int n) { /* this thread only: background fill on the small cores, a picture for the finger at once */
#ifdef __linux__
  setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), n);
#else
  (void)n;
#endif
}

/* ---- the decoder library (loaded once, off the main thread) ---- */
static const sbd_prev_api *api; static volatile int apiKnown;
static void load_once(void) {
  void *h = NULL;
#ifdef __ANDROID__
  h = dlopen("libsbprev.so", RTLD_NOW | RTLD_LOCAL); if (!h) h = dlopen("libsbdts.so", RTLD_NOW | RTLD_LOCAL);
#else
  char *base = SDL_GetBasePath(), p[1200];
#ifdef __APPLE__
  snprintf(p, sizeof p, "%slibsbdts.dylib", base ? base : "");
#else
  snprintf(p, sizeof p, "%slibsbdts.so", base ? base : "");
#endif
  SDL_free(base); h = dlopen(p, RTLD_NOW | RTLD_LOCAL);
#endif
  if (!h) return; const sbd_prev_api *(*get)(void) = (const sbd_prev_api *(*)(void))dlsym(h, "sbd_prev_get");
  const sbd_prev_api *a = get ? get() : NULL; if (a && a->api() == SBD_PREV_VERSION) api = a; }
static void *load_bg(void *x) { (void)x; static pthread_once_t once = PTHREAD_ONCE_INIT; pthread_once(&once, load_once); apiKnown = 1; return NULL; }
static int lib_ready(void) { static int asked; if (!asked) { asked = 1; pthread_t t; if (!pthread_create(&t, NULL, load_bg, NULL)) pthread_detach(t); } return apiKnown && api; }

/* ---- one film ---- */
typedef struct { unsigned char *jpg; int len; unsigned char st; } Ent;          /* st: 0 not yet, 1 being read, 2 a picture, 3 none, 4 made then let go for memory (counted, never read again; its neighbour shows) */
#define HELD(st) ((st) == 1 || (st) == 2 || (st) == 4)
typedef struct { int k; unsigned char *frame; long len; int focus; } Job;
typedef struct Ctx {
  pthread_mutex_t mu; pthread_cond_t cv; int refs, stop;
  MkvSession *m; int nk; double *kt; Ent *e; char codec[32]; unsigned char *priv; long privLen; char key[200];
  int partial, tor, torGo, torOut, strict; double torSince; /* tor: a torrent through the engine's preview reads (pieces far off only on a steady, healthy play, 96 at most) */
  double pos, dur, ahead, maxAhead, prevAhead, seekAt, nextBgAt, lastTick; int buffering, paused;
  double focusT; int focusOn, dense, dir;
  double slot; int W, H, hSet, tier, nDec, nDecT; double meanMs;                        /* tier 0 the whole grid, 1 the spread and the finger, 2 the finger only */
  Job q[32]; int nq, nFetch, solo, plain; int wantRgb[8]; int nWant;
  int lanes, clean, failRow, multi; double backUntil, backS, steadySince; long winMax; /* lanes: readers allowed now (3, one more per 2 clean reads, 4 while it plays, 8 paused); multi: -1 not known, 1 the server answers many ranges at once, 0 not */
  struct { int k; unsigned char *rgb; double used; } ring[RING];
  long jpgBytes, jpgMax; /* the pictures kept in memory and the most this device's memory allows (mem_thin) */
  long bytes, guess, capBytes; int got, fails, heavy, ultra, saved, prep, tight, roomy; double t0, playSince, fillUntil, bufBack; /* tight: the link under 3x the film's bitrate (while it plays only the finger's pictures); roomy: 6x or more (3 readers); ultra: >= 40 Mbps (only fills when paused) */
  long fsz[64]; int nfsz; int npl, npl2; int exhausted, ph; /* ph: the plan's stage last picked (the dev log) */ /* exhausted: the plan has nothing left to read (every place it fills has its picture or can't have one) */ /* npl: keyframes read with no known place in their Cluster, npl2: those the first window didn't hold */ /* the last keyframes' sizes: the read window fits most of them (85 %), never the biggest seen */
  long srcPx, qBytes; int bigSaid, memSaid; /* qBytes: the keyframes waiting in q; the source's picture (width x height) once known: the player's, else the first picture made */
  int ask[8], nAsk; /* keyframes asked for first (another release's check: the film's pictures where its kept ones meet) */
  int barT, barB, barN; /* the film's black bars (rows of the small picture), the least seen over its first pictures with something in them */ /* prep: the next episode's, made ahead (48 pictures, kept on this device) */
} Ctx;
static Ctx *cur; static pthread_mutex_t gmu = PTHREAD_MUTEX_INITIALIZER;
/* Memory. Decoding one keyframe of a film above 1080p takes far more than its picture: on the Android TV emulator
   (1 GB) two decoders on a 4K HEVC remux took the app from about 120 MB to 245-270 MB and the TV down to 14 MB free,
   where the system ends the app. So: a source above 1080p has one decoder, never two; while the app's memory guard
   says the TV is nearly out (level 2) nothing is decoded and the decoders are closed (their memory let go) until it
   eases; and on an Android TV box under 2.5 GB, a source above 1080p makes no pictures of its own at all (a lighter
   copy still can), its size taken from the player before the first decode so not even one is risked. */
#define SP_BIG_PX (1920L * 1088L * 11 / 10)
static volatile int spMemLvl, spHold;
void sp_mem_level(int lvl) { spMemLvl = lvl; }
/* a conversion opening (DTS, Dolby Vision): nothing read or made beside it but the finger's pictures until its stream
   plays (a one-core Samsung spent 6 s of its core on 28 pictures while the converter needed it, and the film never came) */
void sp_hold(int on) { if (spHold != on) { spHold = on; fprintf(stderr, "[seekprev] %s\n", on ? "a conversion opening: the pictures wait" : "the conversion plays: the pictures go on"); } }
static int sp_low_ram(void) {
#ifdef SB_ANDROIDTV
  int mb = plat_mem_total_mb(); return mb > 0 && mb < 2500;
#else
  return 0;
#endif
}
#ifdef SB_PHONE
#define NTEX 11
#else
#define NTEX 15 /* (a TV: four more for the row, so a picture still fading out keeps its texture: 1.8 MB) */
#endif
static unsigned texA[NTEX]; static int texKA[NTEX] = { [0 ... NTEX - 1] = -1 }, texWA[NTEX], texHA[NTEX], shownK = -1; static double texUse[NTEX]; /* 0-2: the picture shown and its neighbours on either side; 3-10: the TV row's pictures (sp_get_cell), the least used one taken */
static void cache_save(Ctx *c);
static void ctx_drop(Ctx *c) { int last; pthread_mutex_lock(&c->mu); last = --c->refs == 0; pthread_mutex_unlock(&c->mu); if (!last) return;
  if (c->m) mkv_release(c->m); for (int i = 0; i < c->nk; i++) free(c->e[i].jpg); for (int i = 0; i < c->nq; i++) free(c->q[i].frame); for (int i = 0; i < RING; i++) free(c->ring[i].rgb);
  free(c->kt); free(c->e); free(c->priv); pthread_mutex_destroy(&c->mu); pthread_cond_destroy(&c->cv); free(c); }

static int key_at_or_before(Ctx *c, double t) { int lo = 0, hi = c->nk - 1, r = 0; while (lo <= hi) { int m = (lo + hi) / 2; if (c->kt[m] <= t) { r = m; lo = m + 1; } else hi = m - 1; } return r; }
static int key_near(Ctx *c, double t) { int k = key_at_or_before(c, t); if (k + 1 < c->nk && fabs(c->kt[k + 1] - t) < fabs(c->kt[k] - t)) k++; return k; }
static int near_play(Ctx *c, double t) { double hi = c->ahead > 0 ? fmin(120, c->ahead + 12) : 12; return t >= c->pos - 10 && t <= c->pos + hi; }
static int in_window(Ctx *c, double t) { if (!c->partial || near_play(c, t)) return 1; return c->tor && c->torGo && !c->strict; } /* (a torrent: what's downloaded around the playhead costs nothing; further only while torGo) */
/* the keyframe to read for a slot at ts: its nearest, else (that one unreadable) a neighbour in the slot; -1 none to do (done, or nothing left) */
static int slot_pick(Ctx *c, double ts) { int k = key_near(c, ts); double h = c->slot * 0.5;
  /* done when a picture is made (or being read) within half a slot of it by time, whichever keyframe it is (a keyframe
     every 2 s: counting the 5 nearest keyframes only, a picture 6 s off left its slot open and the bar asked twice) */
  for (int j = k; j >= 0 && ts - c->kt[j] <= h; j--) if (HELD(c->e[j].st)) return -1;
  for (int j = k + 1; j < c->nk && c->kt[j] - ts <= h; j++) if (HELD(c->e[j].st)) return -1;
  for (int d = 0; d < c->nk; d++) { int any = 0; for (int s = -1; s <= 1; s += 2) { int j = k + d * s; if (j < 0 || j >= c->nk || (d == 0 && s > 0)) continue; if (fabs(c->kt[j] - ts) > c->slot * 0.6) continue; any = 1;
      if (c->e[j].st == 0 && in_window(c, c->kt[j])) return j; } if (!any) break; } /* (the nearest readable one in the slot) */
  return -1; }
/* a picture for ts with its own reach: done when one is made (or being read) within half a step of it (a TV: the remote's
   step, so every press finds a picture of its own), else the nearest readable keyframe within that reach */
static int fine_pick(Ctx *c, double ts, double h) { if (ts < 0 || ts > c->dur) return -1; int k = key_near(c, ts);
  for (int j = k; j >= 0 && ts - c->kt[j] <= h; j--) if (HELD(c->e[j].st)) return -1;
  for (int j = k + 1; j < c->nk && c->kt[j] - ts <= h; j++) if (HELD(c->e[j].st)) return -1;
  for (int d = 0; d < c->nk; d++) { int any = 0; for (int s = -1; s <= 1; s += 2) { int j = k + d * s; if (j < 0 || j >= c->nk || (d == 0 && s > 0)) continue; if (fabs(c->kt[j] - ts) > h) continue; any = 1;
      if (c->e[j].st == 0 && in_window(c, c->kt[j])) return j; } if (!any) break; }
  return -1; }
static double step_s(void) { int s = atoi(store_get("seekStep", "10")); return s > 0 ? s : 10; }
static double spread_t(Ctx *c, int j) { double t = c->dur * (j + 0.5) / SPREAD; return c->slot > 0 ? floor(t / c->slot + 0.5) * c->slot : t; } /* (the first pass on the grid: its pictures are the grid's too) */
static int sp_order(int i) { static int ord[SPREAD], made; if (!made) { int n = 0; char used[SPREAD] = { 0 }; for (int step = SPREAD; step >= 1 && n < SPREAD; step /= 2) for (int j = step / 2; j < SPREAD && n < SPREAD; j += step) if (!used[j]) { used[j] = 1; ord[n++] = j; } for (int j = 0; j < SPREAD && n < SPREAD; j++) if (!used[j]) { used[j] = 1; ord[n++] = j; } made = 1; } return ord[i]; }
/* what to read next: the finger (or the paused place), around the playhead, the spread, the grid; *focus: for the finger */
static int pick(Ctx *c, int *focus) {
  double f = c->focusOn ? c->focusT : c->paused ? c->pos : -1; *focus = f >= 0;
  if (f >= 0) {
    if (c->focusOn && c->dense) { int k0 = key_near(c, f); for (int d = 0; d < c->nk; d++) { int any = 0; for (int s = -1; s <= 1; s += 2) { int j = k0 + d * s; if (j < 0 || j >= c->nk || (d == 0 && s > 0)) continue; if (fabs(c->kt[j] - f) > DENSE) continue; any = 1;
            if (c->e[j].st == 0 && in_window(c, c->kt[j])) { c->ph = 1; return j; } } if (!any) break; } }
#ifndef SB_PHONE
    if (c->focusOn) { double st = step_s(); int dir = c->dir ? c->dir : 1; for (int d = 0; d <= 6; d++) for (int s2 = 0; s2 < 2; s2++) { double ts = f + (s2 ? -d : d) * dir * st; if (s2 && d > 1) continue; int k = fine_pick(c, ts, st * 0.5); if (k >= 0) { c->ph = 2; return k; } } } /* (a TV: a picture for every press: where it is, the next six presses the way it moves, one back) */
#endif
    if (c->focusOn && c->dir) for (int d = 0; d <= 2; d++) { double ts = f + d * c->dir * c->slot; if (ts < 0 || ts > c->dur) break; int k = slot_pick(c, ts); if (k >= 0) { c->ph = 3; return k; } } /* (where the finger is, then the next two the way it moves) */
    for (int d = 0; d <= (c->focusOn ? 3 : 1); d++) for (int s = -1; s <= 1; s += 2) { if (d == 0 && s > 0) continue; double ts = f + d * s * c->slot; /* (held or paused: just around it, the film coarse comes next) */ if (ts < 0 || ts > c->dur) continue; int k = slot_pick(c, ts); if (k >= 0) { c->ph = 3; return k; } } }
  *focus = 0; if (c->tier >= 2) return -1;
  if (c->tor) { /* a torrent: the downloaded stretch first (free), then the next 20 minutes (played anyway), then the film coarse, 24 -> 48 -> 96; never the fine grid far off */
    double a = fmax(0, c->pos - 10), b = fmin(c->dur, c->pos + (c->ahead > 0 ? fmin(120, c->ahead + 12) : 12)); int n = (int)((b - a) / c->slot) + 1, top = 1; while (top < n) top <<= 1;
    c->strict = 1; for (int st = top; st >= 1; st >>= 1) for (int i = 0; i < n; i += st) { int k = slot_pick(c, a + i * c->slot); if (k >= 0) { c->strict = 0; return k; } } c->strict = 0;
    if (!c->torGo) return -1;
    for (int i = 0; i < SPREAD; i++) { int j = sp_order(i); int k = slot_pick(c, spread_t(c, j)); if (k >= 0) return k; } /* (the film coarse first, 24 -> 48 -> 96: a scrub lands anywhere) */
    { double a2 = b, b2 = fmin(c->dur, c->pos + 1200); double sl = c->slot * 3; int n2 = (int)((b2 - a2) / sl) + 1; for (int i = 0; i < n2; i++) { int k = slot_pick(c, a2 + i * sl); if (k >= 0) return k; } }
    return -1; }
#ifndef SB_PHONE
  { double st = step_s(); for (int i = 0; i <= 3; i++) for (int s2 = 0; s2 < 2; s2++) { if (s2 && i > 1) continue; int k = fine_pick(c, c->pos + (s2 ? -i : i) * st, st * 0.5); if (k >= 0) { c->ph = 4; return k; } } } /* (the first presses from where it plays: three ahead, one back) */
  for (int a = 0; a < c->nAsk; a++) { int k = c->ask[a]; if (k >= 0 && k < c->nk && c->e[k].st == 0) { c->ph = 8; return k; } } /* (then the few another release's check asked for) */ /* (a TV: the first presses from where it plays, every step 2 minutes ahead and one back, before the film coarse) */
  for (int i = 0; i < 48; i++) { int j = sp_order(i); int k = slot_pick(c, spread_t(c, j)); if (k >= 0) { c->ph = 5; return k; } }
  { double st = step_s(); for (int i = 4; i <= 12; i++) for (int s2 = 0; s2 < 2; s2++) { if (s2 && i > 6) continue; int k = fine_pick(c, c->pos + (s2 ? -i : i) * st, st * 0.5); if (k >= 0) { c->ph = 4; return k; } } } /* (then the rest of the presses near it: 2 minutes ahead, one back) */ /* (then the film coarse, 48) */
#endif
  for (int a = 0; a < c->nAsk; a++) { int k = c->ask[a]; if (k >= 0 && k < c->nk && c->e[k].st == 0) { c->ph = 8; return k; } }
  for (int i = 0; i < SPREAD; i++) { int j = sp_order(i); int k = slot_pick(c, spread_t(c, j)); if (k >= 0) { c->ph = 6; return k; } } /* (the whole film first, 96 evenly: a seek anywhere, the end too, lands near one; then where it plays) */
  { double a = fmax(0, c->pos - 600), b = fmin(c->dur, c->pos + 1200); int n = (int)((b - a) / c->slot) + 1, top = 1; while (top < n) top <<= 1; /* (10 min before to 20 min after where it plays, coarse to fine: where a seek most likely goes) */
    for (int st = top; st >= 1; st >>= 1) for (int i = 0; i < n; i += st) { int k = slot_pick(c, a + i * c->slot); if (k >= 0) { c->ph = 7; return k; } } }
  for (int i = 0; i < SPREAD; i++) { int j = sp_order(i); int k = slot_pick(c, spread_t(c, j)); if (k >= 0) return k; } /* (coarse to fine: the whole film covered within seconds, then the gaps halved) */
  if (c->tier >= 1) return -1;
  int n = (int)(c->dur / c->slot) + 1, top = 1; while (top < n) top <<= 1; for (int st = top; st >= 1; st >>= 1) for (int i = 0; i < n; i += st) { int k = slot_pick(c, i * c->slot); if (k >= 0) { c->ph = 9; return k; } } /* (the rest of the grid coarse to fine over the whole film: every part sharper at once, never one end first) */
  return -1; }
/* may the background fill read now: never while it buffers or just after a seek; playing, only while the buffer is
   well ahead (60 % of the most seen) and not falling, at the pace the decodes cost (about a fifth of a small core) */
static int may_fill(Ctx *c, double now) { /* the film first, always: no fill while it buffers or starts, just after a seek, or unless its buffer is well filled and holding; the buffer falling stops it a while; paused, at once */
  if (spHold) return 0; /* (a conversion opening: sp_hold) */
  if (sp_metered && sp_metered()) return 0; if (now < c->backUntil) return 0;
  if (c->paused) return 1;
  if (c->ultra && !c->tor) return 0; /* (>= 40 Mbps stream: background fill only while paused, never competing with playback) */
  if (c->buffering || now - c->seekAt < 3) { c->steadySince = 0; return 0; }
  if (c->tight && !c->tor) return 0; /* (a tight link: nothing beside the film while it plays) */
#ifdef SB_PHONE
  if (now < c->fillUntil || now - c->playSince < (c->roomy ? 2 : 10)) return 0;
#else
  if (now < c->fillUntil || now - c->playSince < 2) return 0; /* (a TV: 2 s of play after a seek, then the buffer decides) */
#endif /* (playing without a stall first: 2 s on a roomy link, 10 s otherwise; after a stall, a while longer) */
  if (c->ahead < 0) { Ctx *p = c->prep == 1 ? cur : NULL; return !(p && (p->buffering || (p->ahead >= 0 && p->ahead < 18))); } /* (nothing plays it: a download, or the next episode, made only while the one playing has a good buffer) */
  if (c->ahead < c->prevAhead - 2) { c->steadySince = 0; c->backUntil = now + 10; return 0; } /* (the buffer draining: the readers step back) */
#ifdef SB_PHONE
  double need = c->tight || c->heavy ? 27 : 18; /* (seconds buffered: the player keeps at most 30) */
#else
  double need = c->tight || c->heavy ? 14 : 8; /* (a TV: 8 s buffered and holding; the draining check above steps the readers back at once) */
#endif
  if (c->ahead >= need) { if (!c->steadySince) c->steadySince = now; } else { c->steadySince = 0; return 0; }
  return now - c->steadySince >= (c->got < 24 ? 1 : 3); }

static void size_seen(Ctx *c, long fl) { c->fsz[c->nfsz++ % 64] = fl; if (fl > c->winMax) c->winMax = fl; }
static long win_fit(Ctx *c) { int n = c->nfsz < 64 ? c->nfsz : 64; if (n < 4) return c->winMax > 0 ? (long)(c->winMax * 1.25) + 65536 : 0; long a[64]; memcpy(a, c->fsz, n * sizeof *a);
  for (int i = 1; i < n; i++) { long v = a[i]; int j = i; while (j > 0 && a[j - 1] > v) { a[j] = a[j - 1]; j--; } a[j] = v; } return (long)(a[n * 85 / 100] * 1.15) + 32768; } /* (a bigger one is read on by a second request) */
static void enqueue(Ctx *c, int k, unsigned char *fr, long fl, int focus) { if (c->nq < 32) { int at = c->nq; if (focus) { at = 0; while (at < c->nq && c->q[at].focus) at++; memmove(c->q + at + 1, c->q + at, sizeof(Job) * (c->nq - at)); } /* (the finger's pictures first, ahead of the fill) */
    c->q[at].k = k; c->q[at].frame = fr; c->q[at].len = fl; c->q[at].focus = focus; c->nq++; c->qBytes += fl; pthread_cond_broadcast(&c->cv); } else { free(fr); c->e[k].st = 0; } }
static void went_ok(Ctx *c) { c->failRow = 0; c->backS = 0; int top = c->tight ? 1 : c->heavy ? 2 : 4; /* (a heavy film or a tight link: fewer readers beside the film) */ /* (four at most, paused too: a debrid account counts every connection, playback's with them; TorBox allows 8 in all) */ if (++c->clean >= 2 && c->lanes < top) { c->clean = 0; c->lanes++; } } /* (one more reader per 2 clean reads) */
static void went_busy(Ctx *c, const char *why) { c->lanes = 1; c->clean = 0; c->backS = c->backS > 0 ? fmin(30, c->backS * 2) : 2; c->backUntil = mono() + c->backS; c->failRow++;
  fprintf(stderr, "[seekprev] %s: one reader, waiting %.0f s\n", why, c->backS); if (c->failRow >= 5) { c->stop = 1; fprintf(stderr, "[seekprev] 5 refusals in a row: none for this film\n"); } }
static void ensure_net(void) { if (!fnet) { pthread_mutex_lock(&poolMu); if (npool) fnet = pool[--npool]; pthread_mutex_unlock(&poolMu); } if (!fnet) fnet = net_range_new(); }
#define BATCH 20
static void *fetch_run(void *arg) { Ctx *c = arg; nice_to(10);
  pthread_mutex_lock(&c->mu); int me = c->nFetch++; if (me == 0) fprintf(stderr, "[seekprev] reading (%s)\n", c->partial ? "near the playhead" : "the whole film");
  while (!c->stop) {
    if (c->prep == 1 && c->got >= 48) { cache_save(c); c->stop = 1; fprintf(stderr, "[seekprev] the next episode's 48 pictures made and kept\n"); break; }
    int room = c->nq < 24 && c->qBytes < (sp_low_ram() ? 8L << 20 : 16L << 20); /* (by count and by bytes: 24 keyframes of a 4K remux are 25-70 MB) */
    double now = mono(); int focus = 0, k = room ? pick(c, &focus) : -1; if (room) c->exhausted = k < 0 && c->tier == 0 && !c->partial;
    if (!focus && c->capBytes > 0 && c->bytes >= c->capBytes) { static int said; if (!said) { said = 1; fprintf(stderr, "[seekprev] %ld MB read: no more background fill for this film (the finger still gets its pictures)\n", c->bytes >> 20); } k = -1; }
    int rcap = c->paused ? 4 : c->tor ? 3 : c->roomy ? 3 : 1; /* (playing: few readers beside the film; paused: more) */
    int ok = k >= 0 && me < c->lanes && me < rcap && now >= c->backUntil && (focus || may_fill(c, now)) && !(c->focusOn && !focus && me > 0) && !(c->got < 48 && (c->buffering || c->paused) && me > 0); /* (the film still loading: one reader only) */ /* (the finger down: only one reader goes on filling) */
    if (!ok) { struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); ts.tv_nsec += 200000000; if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; } pthread_cond_timedwait(&c->cv, &c->mu, &ts); continue; }
    long cap = sp_metered && sp_metered() ? METER_CAP : WIFI_CAP;
    /* a batch: this one and the next ones the plan wants, all in one request, when the server answers that way */
    long long st0; long sl0; int fb = c->focusOn && focus && c->multi == 1; /* (the finger's spot and its neighbours in one request, where the server answers that way) */
#ifndef SB_PHONE
    fb = 0; /* (a TV: the finger's keyframe alone, at once, on each free reader: a batch of 8 for it took 4-6 s) */
#endif
    if ((fb || !c->focusOn) && c->multi != 0 && mkv_key_where(c->m, k, &st0, &sl0)) {
      int ks[BATCH], nb = 0, lim = c->got == 0 ? 2 : c->multi < 0 ? 4 : c->tight || c->heavy ? 8 : BATCH; /* (the first two alone: a first picture in seconds, even from a slow server) */ /* (smaller batches beside a heavy film: each ends sooner) */ long long sts[BATCH]; long lns[BATCH]; char npf[BATCH]; long win = win_fit(c); if (win <= 0) win = 196608;
#ifndef SB_PHONE
      if (c->nfsz < 4 && c->winMax <= 0) win = 448 * 1024; /* (a TV: the first window as big as a 1080p keyframe, or every one needs a second read) */
#endif
      if (win < 131072) win = 131072; if (win > 2L << 20) win = 2L << 20;
      if (fb) lim = 8;
      long tot = 0; /* (a batch of about 4 MB at most, so it ends in seconds and a seek never waits on one) */
#ifndef SB_PHONE
      if (lim > 8) lim = 8; /* (a TV: 8 at most, so pictures keep coming every few seconds, never one long wait) */
#endif
      MkvAim am[BATCH]; char aim[BATCH]; int wt = 0, nAim = 0; /* (aim: a keyframe with no place in its Cluster, read where it most likely lies: small reads, so two of them count as one) */
      while (nb < BATCH && wt < lim * 2) { long long st; long sl; if (nb && (k = pick(c, &focus)) < 0) break; if ((fb ? !focus : c->focusOn) || !mkv_key_where(c->m, k, &st, &sl)) break; c->e[k].st = 1; ks[nb] = k; sts[nb] = st; npf[nb] = sl < 0;
        aim[nb] = sl < 0 && mkv_aim_start(c->m, k, &am[nb]); wt += aim[nb] && (c->paused || c->ahead < 0) ? 1 : 2; /* (twice as many only while nothing plays beside them) */ if (aim[nb]) { sts[nb] = am[nb].at; lns[nb] = am[nb].len; nAim++; nb++; tot += 256 * 1024; if (tot >= (4L << 20)) break; continue; }
        { int fit = c->nfsz >= 4 && (c->npl < 8 || c->npl2 * 10 < c->npl * 3); /* (no place known: the window most keyframes need once seen, the rest read on; 1 MB while unknown, or when the first window misses 30 %) */
          lns[nb] = sl < 0 ? (fit ? win + 65536 : (win > (1L << 20) ? win : (1L << 20))) : win + sl; } nb++;
#ifndef SB_PHONE
        tot += lns[nb - 1]; if (tot >= (4L << 20)) break;
#else
        (void)tot;
#endif
      } /* (a keyframe with no place in its Cluster: 1 MB of it, most such keyframes lie within) */
      if (nb < 2) { if (nb) { k = ks[0]; c->e[k].st = 0; } goto single; } /* (one alone, aimed or not: mkv_key_read does the same on its own) */ /* (only one to ask: the plain way) */
      pthread_mutex_unlock(&c->mu); ensure_net(); unsigned char *parts[BATCH]; long plen[BATCH]; int hs = 0; double r0 = mono();
      int e = mkv_dead(c->m) ? NR_NET : net_range_multi(fnet, mkv_url(c->m), sts, lns, nb, parts, plen, &hs, 15000), eM = e; /* (eM: the batch's own answer, before the aimed rounds below) */
      int got = 0; long by = 0; for (int i = 0; i < nb; i++) if (parts[i]) by += plen[i];
      unsigned char *fr[BATCH]; long fl[BATCH]; int fr_r[BATCH];
      for (int i = 0; i < nb; i++) { fr[i] = NULL; fl[i] = 0; fr_r[i] = -1; if (!parts[i] || aim[i]) continue; long b2 = 0; int rq = 0; fr_r[i] = mkv_key_from_part(c->m, fnet, ks[i], parts[i], plen[i], cap, &fr[i], &fl[i], &b2, &rq); by += b2; free(parts[i]); if (!fr_r[i]) got++; if (npf[i] && !fr_r[i]) { pthread_mutex_lock(&c->mu); c->npl++; if (b2 > 0) c->npl2++; pthread_mutex_unlock(&c->mu); } }
      int aimParts = 0, aimOld = 0, aimRounds = 0; long aimBy = 0;
      if (nAim) { char pend[BATCH]; /* the aimed ones: each round feeds what came and asks for what each wants next, all in one request */
        for (int i = 0; i < nb; i++) { pend[i] = 0; if (!aim[i]) continue; if (parts[i]) { aimParts++; aimBy += plen[i]; fr_r[i] = mkv_aim_feed(c->m, &am[i], parts[i], plen[i], cap, &fr[i], &fl[i]); free(parts[i]); parts[i] = NULL; pend[i] = fr_r[i] == 1; } }
        for (int round = 0; round < 4; round++) { int ix[BATCH], m = 0; long long s2[BATCH]; long l2[BATCH]; unsigned char *p2[BATCH]; long pl2[BATCH]; for (int i = 0; i < nb; i++) if (pend[i]) { ix[m] = i; s2[m] = am[i].at; l2[m] = am[i].len; m++; } if (!m) break; aimRounds++;
          int e2; if (m == 1) { p2[0] = NULL; pl2[0] = 0; e2 = mkv_dead(c->m) ? NR_NET : mkv_range(c->m, fnet, s2[0], l2[0], &p2[0], &pl2[0]); } else { int h2 = 0; if (mkv_dead(c->m)) { e2 = NR_NET; for (int q = 0; q < m; q++) { p2[q] = NULL; pl2[q] = 0; } } else e2 = net_range_multi(fnet, mkv_url(c->m), s2, l2, m, p2, pl2, &h2, 15000);
            if (e2 == NR_NORANGE) { for (int q = 0; q < m; q++) { p2[q] = NULL; pl2[q] = 0; } for (int q = 0; q < m; q++) { e2 = mkv_range(c->m, fnet, s2[q], l2[q], &p2[q], &pl2[q]); if (e2 != NR_OK) break; } } } /* (ranges the server joined into one plain answer: each on its own) */
          for (int q = 0; q < m; q++) { int i = ix[q]; pend[i] = 0; if (!p2[q]) { fr_r[i] = -1; continue; } by += pl2[q]; aimBy += pl2[q]; fr_r[i] = mkv_aim_feed(c->m, &am[i], p2[q], pl2[q], cap, &fr[i], &fl[i]); free(p2[q]); pend[i] = fr_r[i] == 1; }
          if (e2 != NR_OK) { if (e == NR_OK) e = e2 == NR_NORANGE ? NR_NET : e2; for (int i = 0; i < nb; i++) pend[i] = 0; break; } }
        for (int i = 0; i < nb; i++) { if (!aim[i]) continue; if (pend[i]) fr_r[i] = -1; mkv_aim_end(&am[i]);
          if (fr_r[i] == -5) { long b2 = 0; int rq = 0; aimOld++; fr_r[i] = mkv_dead(c->m) ? -1 : mkv_key_read(c->m, fnet, ks[i], 1L << 20, cap, &fr[i], &fl[i], NULL, &b2, &rq); by += b2; } /* (not found where expected: its Cluster walked, as before) */
          if (!fr_r[i]) got++; } }
      pthread_mutex_lock(&c->mu); c->bytes += by;
      if (c->multi < 0 && nb >= 2 && (e == NR_OK || e == NR_NORANGE)) { /* (one range alone tells nothing: a server answers it plainly either way) */ c->multi = e == NR_OK && (got > 0 || aimParts > 0); fprintf(stderr, "[seekprev] this server %s many keyframes in one request\n", c->multi ? "answers" : "doesn't answer"); }
      int toSingle = 0; if (c->multi < 0 && nb >= 2 && eM != NR_OK && eM != NR_NORANGE && eM != NR_BUSY && !mkv_dead(c->m)) { c->multi = 0; toSingle = 1; fprintf(stderr, "[seekprev] many keyframes in one request: no answer (%d, HTTP %d), one at a time from now\n", eM, hs); } /* (never answered that way yet: a server that lets such a request hang (a debrid's) is asked one range at a time, as the finger's reads that work there; not a refusal) */
      if (getenv("SB_SPDBG")) { long fs = 0, ws = 0; int np = 0; for (int i = 0; i < nb; i++) { fs += fl[i]; ws += lns[i]; np += npf[i]; } fprintf(stderr, "[seekprev] batch of %d: %d pictures, %ld KB in %.0f ms (%d, HTTP %d); asked %ld KB, frames %ld KB, %d with no place, window %ld KB, misses %d/%d\n", nb, got, by / 1024, (mono() - r0) * 1000, e, hs, ws / 1024, fs / 1024, np, win / 1024, c->npl2, c->npl); }
      if (nAim && getenv("SB_SPDBG")) fprintf(stderr, "[seekprev] of them %d read where they should lie: %ld KB in %d more requests, %d walked the old way\n", nAim, aimBy / 1024, aimRounds, aimOld);
      for (int i = 0; i < nb; i++) { if (!fr_r[i]) { size_seen(c, fl[i]); enqueue(c, ks[i], fr[i], fl[i], fb); } else c->e[ks[i]].st = fr_r[i] == -3 || fr_r[i] == -4 ? 3 : 0; }
      if (e == NR_BUSY) went_busy(c, "the server asks to slow down"); else if (e == NR_OK && got) went_ok(c); else if (e != NR_NORANGE && !toSingle) went_busy(c, "a read failed");
      if (e == NR_NORANGE && c->multi == 1) { if (++c->plain >= 2) { c->multi = 0; fprintf(stderr, "[seekprev] this server stopped answering many keyframes in one request: one at a time\n"); } } else if (e == NR_OK) c->plain = 0; /* (never the same batch asked again and again) */
      continue; }
    /* one keyframe: the finger's, a server that takes one range at a time, or one whose place in its Cluster is still to find */
  single:
    c->e[k].st = 1; pthread_mutex_unlock(&c->mu); ensure_net();
    unsigned char *fr = NULL; long fl = 0, by = 0; double kt = 0, rt0 = mono(); int r = mkv_dead(c->m) ? -1 : sp_fetch_key(c->m, k, cap, &fr, &fl, &kt, &by);
    if (getenv("SB_SPDBG")) fprintf(stderr, "[seekprev] read #%d k%d (%s): %ld KB in %.0f ms, frame %ld KB, r %d\n", me, k, focus ? "finger" : "fill", by / 1024, (mono() - rt0) * 1000, fl / 1024, r);
    pthread_mutex_lock(&c->mu); c->bytes += by;
    if (r && c->fails < 5) fprintf(stderr, "[seekprev] keyframe %d at %.0f s not read (%d, %ld B)\n", k, c->kt[k], r, by);
    if (r == -1) { c->e[k].st = 0; went_busy(c, "a read failed"); continue; }
    if (r || c->stop) { free(fr); c->e[k].st = 3; c->fails++; if (r == -2 || (c->got == 0 && c->fails >= 3)) { c->stop = 1; fprintf(stderr, "[seekprev] its keyframes can't be read: none for this film\n"); } continue; }
    size_seen(c, fl); went_ok(c); if (c->tor && !near_play(c, c->kt[k])) c->torOut++; enqueue(c, k, fr, fl, focus);
  }
  pthread_mutex_unlock(&c->mu); if (fnet) { net_range_free(fnet); fnet = NULL; } ctx_drop(c); return NULL; }

/* the pictures of one film never take more memory than the device can spare (set from its RAM in ctx_make, the
   smallest TVs first). Over it, the ones far from where it plays are thinned: the picture closest to its neighbours
   goes (so what stays is spread evenly, every other one first), still counted as made, never read again; a scrub
   there shows the neighbour. Within 10 minutes of the playhead or the finger nothing goes. (the lock held) */
static void mem_thin(Ctx *c) { if (c->jpgMax <= 0 || c->jpgBytes <= c->jpgMax) return; int let = 0; long was = c->jpgBytes;
  for (int pass = 0; pass < 2 && c->jpgBytes > c->jpgMax / 10 * 9; pass++) { double keep = pass ? 60 : 600;
    while (c->jpgBytes > c->jpgMax / 10 * 9) { int best = -1, prev = -1, cand = -1; double bestGap = 1e18, prevT = 0, candPrevT = 0;
      for (int i = 0; i < c->nk; i++) { if (c->e[i].st != 2 || !c->e[i].jpg) continue;
        if (cand >= 0) { double gap = c->kt[i] - candPrevT; if (gap < bestGap) { bestGap = gap; best = cand; } cand = -1; } /* (cand: a picture with one made before it; i is the one after) */
        if (prev >= 0 && fabs(c->kt[i] - c->pos) > keep && !(c->focusOn && fabs(c->kt[i] - c->focusT) <= keep) && i != shownK) { cand = i; candPrevT = prevT; }
        prev = i; prevT = c->kt[i]; }
      if (best < 0) break; c->jpgBytes -= c->e[best].len; free(c->e[best].jpg); c->e[best].jpg = NULL; c->e[best].len = 0; c->e[best].st = 4; let++; } }
  if (let) fprintf(stderr, "[seekprev] memory: %d pictures far from the playhead let go (%ld of %ld KB kept, at most %ld)\n", let, c->jpgBytes / 1024, was / 1024, c->jpgMax / 1024); }
static void jw(void *ctx, void *data, int n) { struct { unsigned char *p; int len, cap; } *b = ctx; if (b->len + n > b->cap) { int nc = (b->len + n) * 2; unsigned char *q = realloc(b->p, nc); if (!q) return; b->p = q; b->cap = nc; } memcpy(b->p + b->len, data, n); b->len += n; }
static void ring_put(Ctx *c, int k, unsigned char *rgb) { int o = 0; for (int i = 0; i < RING; i++) { if (c->ring[i].k == k && c->ring[i].rgb) { free(rgb); c->ring[i].used = mono(); return; } if (!c->ring[i].rgb || c->ring[i].used < c->ring[o].used) o = i; if (!c->ring[o].rgb) break; }
  free(c->ring[o].rgb); c->ring[o].rgb = rgb; c->ring[o].k = k; c->ring[o].used = mono(); }

static int cache_dir(char *out, size_t cap);
static void *decode_run(void *arg) { Ctx *c = arg; void *dec = NULL; int lowered = 1; nice_to(10);
  pthread_mutex_lock(&c->mu); int me = c->nDecT++;
  while (!c->stop) {
    { /* memory first (see SP_BIG_PX): the size from the player while none is made yet (the film playing; the next
         episode's like it; never for a lighter copy, which is picked light) */
      if (!c->srcPx && c->prep != 3) { long vw = video_width(), vh = video_height(); if (vw > 0 && vh > 0) c->srcPx = vw * vh; }
      int big = c->srcPx > SP_BIG_PX, unknownHeavy = !c->srcPx && c->heavy && c->prep != 3;
      if (sp_low_ram() && big) { if (!c->bigSaid) { c->bigSaid = 1; fprintf(stderr, "[seekprev] a film above 1080p on a box with %d MB: no pictures of its own (memory)\n", plat_mem_total_mb()); } c->stop = 1; pthread_cond_broadcast(&c->cv); break; }
      int hold = spMemLvl >= 2 || (big && me > 0) || (sp_low_ram() && unknownHeavy && mono() - c->t0 < 20);
      if (sp_low_ram() && unknownHeavy && mono() - c->t0 >= 20) { if (!c->bigSaid) { c->bigSaid = 1; fprintf(stderr, "[seekprev] a heavy film whose size the player never told, on a box with %d MB: no pictures of its own (memory)\n", plat_mem_total_mb()); } c->stop = 1; pthread_cond_broadcast(&c->cv); break; }
      if (hold) { if (dec) { pthread_mutex_unlock(&c->mu); api->close(dec); dec = NULL; pthread_mutex_lock(&c->mu); }
        if (spMemLvl >= 2 && !c->memSaid && me == 0) { c->memSaid = 1; fprintf(stderr, "[seekprev] the TV is nearly out of memory: no pictures made until it eases\n"); } else if (spMemLvl < 2) c->memSaid = 0;
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); ts.tv_sec += 1; pthread_cond_timedwait(&c->cv, &c->mu, &ts); continue; } }
    if (me > 0 && (!c->hSet || (!(c->paused || c->ahead < 0) && c->nq < 6))) { if (dec) { pthread_mutex_unlock(&c->mu); api->close(dec); dec = NULL; pthread_mutex_lock(&c->mu); } struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); ts.tv_sec += 1; pthread_cond_timedwait(&c->cv, &c->mu, &ts); continue; } /* (the second decoder: only while nothing plays, the film is held or paused, or a queue builds) */
    if (!c->nq && !c->nWant) { if (dec) { pthread_mutex_unlock(&c->mu); api->close(dec); dec = NULL; pthread_mutex_lock(&c->mu); continue; } /* (nothing waiting: the decoder's memory let go at once) */
      pthread_cond_wait(&c->cv, &c->mu); continue; }
    if (c->nWant) { int k = c->wantRgb[--c->nWant]; if (k < 0 || k >= c->nk || c->e[k].st != 2) continue; int have = 0; for (int i = 0; i < RING; i++) if (c->ring[i].rgb && c->ring[i].k == k) have = 1; if (have) continue;
      int len = c->e[k].len; unsigned char *cp = malloc(len); if (!cp) continue; memcpy(cp, c->e[k].jpg, len); pthread_mutex_unlock(&c->mu);
      int x, y, n; unsigned char *px = stbi_load_from_memory(cp, len, &x, &y, &n, 3); free(cp); unsigned char *rgb = NULL; if (px) { rgb = malloc((size_t)x * y * 3); if (rgb) memcpy(rgb, px, (size_t)x * y * 3); stbi_image_free(px); }
      pthread_mutex_lock(&c->mu); if (rgb && x == c->W && y == c->H) ring_put(c, k, rgb); else free(rgb); continue; }
    Job j = c->q[0]; memmove(c->q, c->q + 1, sizeof(Job) * (--c->nq)); c->qBytes -= j.len; pthread_cond_broadcast(&c->cv); int W = c->W, H = c->H, hSet = c->hSet; pthread_mutex_unlock(&c->mu);
    if (j.focus == lowered) { nice_to(j.focus ? 0 : 10); lowered = !j.focus; } /* (a picture for the finger: at once, on any core) */
    if (getenv("SB_SPDUMP")) { static int nd; char d[1100]; if (nd < 40 && cache_dir(d, sizeof d)) { char f[1200]; snprintf(f, sizeof f, "%s/dump_k%05d.bin", d, j.k); FILE *o = fopen(f, "wb"); if (o) { fwrite(j.frame, 1, j.len, o); fclose(o); nd++; }
        if (nd == 1) { snprintf(f, sizeof f, "%s/dump_priv.bin", d); o = fopen(f, "wb"); if (o) { fwrite(c->priv, 1, c->privLen, o); fclose(o); } } } } /* (development: the frames as decoded, to check them elsewhere) */
    if (!dec) dec = api->open(c->codec, c->priv, (int)c->privLen);
    unsigned char *rgb = dec ? malloc((size_t)W * H * 3) : NULL; int sw = 0, sh = 0, dark = 0; float dar = 0; double c0 = cpu_ms();
    int r = rgb ? api->frame(dec, j.frame, (int)j.len, W, H, rgb, &sw, &sh, &dar, &dark) : -1;
    if (!r && !hSet && dar > 0.5f && dar < 3.5f) { int h2 = ((int)(W / dar + 0.5f)) & ~1; if (h2 >= 16 && abs(h2 - H) > 2) { H = h2; free(rgb); rgb = malloc((size_t)W * H * 3); r = rgb ? api->frame(dec, j.frame, (int)j.len, W, H, rgb, &sw, &sh, &dar, &dark) : -1; } } /* (its own shape, from the first picture: never a stretched one) */
    double ms = cpu_ms() - c0; free(j.frame);
    unsigned char *jpg = NULL; int jl = 0; if (!r) { struct { unsigned char *p; int len, cap; } b = { NULL, 0, 0 }; stbi_write_jpg_to_func(jw, &b, W, H, 3, rgb, 72); jpg = b.p; jl = b.len; }
    pthread_mutex_lock(&c->mu);
    if (!r && !c->hSet) { c->hSet = 1; c->H = H; }
    if (!r && sw > 0 && sh > 0) c->srcPx = (long)sw * sh;
    if (r || !jpg || H != c->H) { free(jpg); free(rgb); c->e[j.k].st = 3; c->fails++; continue; }
    c->e[j.k].jpg = jpg; c->e[j.k].len = jl; c->e[j.k].st = 2; c->got++; ring_put(c, j.k, rgb); c->jpgBytes += jl; mem_thin(c);
    c->meanMs = c->nDec < 3 ? (c->meanMs * c->nDec + ms) / (c->nDec + 1) : c->meanMs * 0.8 + ms * 0.2; c->nDec++;
    if (c->nDec >= 3) { int t = c->meanMs > 1500 ? 2 : c->meanMs > 600 ? 1 : 0; if (t != c->tier) { c->tier = t; fprintf(stderr, "[seekprev] %.0f ms a picture: %s\n", c->meanMs, t == 2 ? "only where the finger is" : t == 1 ? "the spread and the finger" : "the whole film"); } }
    if (c->got <= 3 || c->got % 25 == 0) fprintf(stderr, "[seekprev] %d pictures (%d none), %ld KB read, %.0f ms CPU each (last %.0f, %dx%d from %dx%d)\n", c->got, c->fails, c->bytes / 1024, c->meanMs, ms, W, H, sw, sh);
  }
  pthread_mutex_unlock(&c->mu); if (dec) api->close(dec); ctx_drop(c); return NULL; }

/* ---- the pictures kept on this device: a film opened again has its whole bar at once ----
   One file per film in the app's own storage, named by its title, episode, file size and keyframe count (never the
   link): the pictures as made (JPEG), with their keyframes. Written on pause and as the film closes, through a temporary
   file and a rename. All of them together at most 5 % of the free space and 200 MB, the least recently used going
   first; none at all with under 200 MB free. */
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <dirent.h>
#include <utime.h>
#define CACHE_MAX (200LL << 20)
#ifdef SB_PHONE
#define CACHE_FREE_MIN (200LL << 20)
#define CACHE_SHARE 20
#else
#define CACHE_FREE_MIN (40LL << 20)   /* (a TV with little free space keeps at least the last films: a few MB each) */
#define CACHE_SHARE 10
#endif
static int cache_dir(char *out, size_t cap) { const char *d = plat_data_dir(); if (!d || !*d) return 0; snprintf(out, cap, "%s/prev", d); mkdir(out, 0700); return 1; }
static unsigned key_hash(const char *key) { char k[256]; snprintf(k, sizeof k, "%s", key ? key : ""); { char *q = strchr(k, '|'); if (q) q = strchr(q + 1, '|'); if (q) *q = 0; } /* (the title and episode) */
  unsigned h = 2166136261u; for (const char *p = k; *p; p++) h = (h ^ (unsigned char)*p) * 16777619u; return h; }
static void name_for(const char *d, unsigned kh, int nk, char *out, size_t cap) { unsigned h = (kh ^ (unsigned)nk) * 16777619u; snprintf(out, cap, "%s/%08x-%d.sp", d, h, nk); } /* (the file itself told apart by its keyframe count) */
static void cache_name(Ctx *c, char *out, size_t cap) { char d[1100]; if (!cache_dir(d, sizeof d)) { out[0] = 0; return; } name_for(d, key_hash(c->key), c->nk, out, cap); }
/* the film's previews file found by the film alone (a download's, for its cast to a TV): a small note beside it names it */
static void ref_write(const char *d, unsigned kh, const char *fn) { char rf[1200], tmp[1300]; snprintf(rf, sizeof rf, "%s/k%08x.ref", d, kh); snprintf(tmp, sizeof tmp, "%s.tmp", rf); FILE *f = fopen(tmp, "wb"); if (!f) return; const char *b = strrchr(fn, '/'); fputs(b ? b + 1 : fn, f); if (fclose(f) || rename(tmp, rf)) unlink(tmp); }
int sp_cache_find(const char *key, char *out, size_t cap) { char d[1100]; if (!cache_dir(d, sizeof d)) return 0; unsigned kh = key_hash(key); char rf[1200]; snprintf(rf, sizeof rf, "%s/k%08x.ref", d, kh); FILE *f = fopen(rf, "rb");
  if (f) { char b[128] = ""; size_t n = fread(b, 1, sizeof b - 1, f); fclose(f); b[n] = 0; if (n && !strchr(b, '/')) { snprintf(out, cap, "%s/%s", d, b); struct stat st; if (!stat(out, &st) && st.st_size > 21) return 1; } }
  /* (kept before the note existed: a file whose name is this film's for its own keyframe count) */
  DIR *dd = opendir(d); if (!dd) return 0; struct dirent *e; int found = 0; time_t best = 0;
  while ((e = readdir(dd))) { unsigned h = 0; int nk = 0; if (sscanf(e->d_name, "%8x-%d.sp", &h, &nk) != 2 || nk < 4) continue; char fn[1200]; name_for(d, kh, nk, fn, sizeof fn); const char *b = strrchr(fn, '/'); if (!b || strcmp(b + 1, e->d_name)) continue;
    struct stat st; if (stat(fn, &st) || st.st_size <= 21) continue; if (!found || st.st_mtime > best) { best = st.st_mtime; snprintf(out, cap, "%s", fn); found = 1; } }
  closedir(dd); if (found) ref_write(d, kh, out); return found; }
/* a previews file from another device (a phone's download cast here): kept under this film's name, read when it opens */
static void cache_load(Ctx *c);
static void kt_name(const char *sp, char *out, size_t cap);
/* a kept file's head for this film: its keyframe count and how many pictures it holds (0: none) */
static int cache_peek(Ctx *c, int *nk, int *W, int *H) { char fn[1200]; cache_name(c, fn, sizeof fn); if (!fn[0]) return 0; FILE *f = fopen(fn, "rb"); if (!f) return 0; char mg[6] = ""; int n = 0;
  int ok = fread(mg, 1, 5, f) == 5 && !memcmp(mg, "SBPV1", 5) && fread(nk, 4, 1, f) == 1 && fread(W, 4, 1, f) == 1 && fread(H, 4, 1, f) == 1 && fread(&n, 4, 1, f) == 1; fclose(f); return ok && n > 0 ? n : 0; }
void sp_reload(const char *key) { pthread_mutex_lock(&gmu); Ctx *c = cur; if (c && key_hash(c->key) == key_hash(key)) { pthread_mutex_lock(&c->mu);
    /* the phone's set for this very film (its keyframe count), more than the few made here before it came (at this
       device's size, from the stream): those let go, the phone's whole set taken. Anything else: as it was */
    int fnk = 0, fW = 0, fH = 0, fn = cache_peek(c, &fnk, &fW, &fH);
    if (c->got && c->got < 64 && fn > c->got && fnk == c->nk && fW >= 64 && fW <= 1024 && fH >= 32 && fH <= 1024) { int was = c->got; for (int i = 0; i < c->nk; i++) if (c->e[i].st == 2) { free(c->e[i].jpg); c->e[i].jpg = NULL; c->e[i].len = 0; c->e[i].st = 0; } c->jpgBytes = 0; c->got = 0; c->saved = 0; fprintf(stderr, "[seekprev] %d pictures made here let go: the phone's whole set taken instead\n", was); }
    cache_load(c); pthread_mutex_unlock(&c->mu); } pthread_mutex_unlock(&gmu); } /* (taken while the film was already open: its pictures now) */
int sp_import(const char *key, const unsigned char *b, size_t n) { int nk = 0, W = 0, H = 0, cnt = 0; if (!b || n < 21 || memcmp(b, "SBPV1", 5)) return 0; memcpy(&nk, b + 5, 4); memcpy(&W, b + 9, 4); memcpy(&H, b + 13, 4); memcpy(&cnt, b + 17, 4);
  if (nk < 4 || nk > 200000 || W < 64 || W > 1024 || H < 32 || H > 1024 || cnt <= 0 || cnt > nk) return 0; char d[1100]; if (!cache_dir(d, sizeof d)) return 0; unsigned kh = key_hash(key); char fn[1200], tmp[1300]; name_for(d, kh, nk, fn, sizeof fn); snprintf(tmp, sizeof tmp, "%s.tmp", fn);
  FILE *f = fopen(tmp, "wb"); if (!f) return 0; int ok = fwrite(b, 1, n, f) == n; if (fclose(f)) ok = 0; if (!ok || rename(tmp, fn)) { unlink(tmp); return 0; } ref_write(d, kh, fn); fprintf(stderr, "[seekprev] %d pictures taken from the phone (%zu KB, %dx%d)\n", cnt, n / 1024, W, H); return 1; }
static long long cache_free(const char *d) { struct statvfs v; if (statvfs(d, &v)) return -1; return (long long)v.f_bavail * (long long)v.f_frsize; }
static void cache_trim(const char *d) { long long fr = cache_free(d), cap = fr > 0 ? fr / CACHE_SHARE : 0; if (cap > CACHE_MAX) cap = CACHE_MAX; /* (the least recently used go until all fit) */
  for (int round = 0; round < 64; round++) { DIR *dd = opendir(d); if (!dd) return; struct dirent *e; long long tot = 0; time_t old = 0; char oldN[512] = "";
    while ((e = readdir(dd))) { if (!strstr(e->d_name, ".sp")) continue; char f[1700]; snprintf(f, sizeof f, "%s/%s", d, e->d_name); struct stat st; if (stat(f, &st)) continue; tot += st.st_size; if (!oldN[0] || st.st_mtime < old) { old = st.st_mtime; snprintf(oldN, sizeof oldN, "%s", e->d_name); } }
    closedir(dd); if (tot <= cap || !oldN[0]) return; char f[1700]; snprintf(f, sizeof f, "%s/%s", d, oldN); unlink(f); { char kf[1700]; kt_name(f, kf, sizeof kf); if (strcmp(kf, f)) unlink(kf); } } } /* (its keyframe times with it) */
static void cache_load(Ctx *c) { char fn[1200]; cache_name(c, fn, sizeof fn); if (!fn[0]) return; FILE *f = fopen(fn, "rb"); if (!f) return; char mg[6] = ""; int nk = 0, W = 0, H = 0, n = 0, got = 0;
  if (fread(mg, 1, 5, f) != 5 || memcmp(mg, "SBPV1", 5) || fread(&nk, 4, 1, f) != 1 || fread(&W, 4, 1, f) != 1 || fread(&H, 4, 1, f) != 1 || fread(&n, 4, 1, f) != 1 || nk != c->nk || (W != c->W && c->got) || W < 64 || W > 1024 || H < 32 || H > 1024 || n < 0 || n > nk) { fclose(f); return; }
  if (W != c->W) { c->W = W; c->H = H; } /* (made elsewhere at another size, nothing made here yet: its size, so its pictures are used as they are) */
  for (int i = 0; i < n; i++) { int k = -1, len = 0; if (fread(&k, 4, 1, f) != 1 || fread(&len, 4, 1, f) != 1 || k < 0 || k >= nk || len <= 0 || len > (1 << 20)) break; unsigned char *j = malloc(len); if (!j || fread(j, 1, len, f) != (size_t)len) { free(j); break; }
    if (c->e[k].st == 2) { free(j); continue; } c->e[k].jpg = j; c->e[k].len = len; c->e[k].st = 2; c->jpgBytes += len; got++; }
  fclose(f); if (got) { c->H = H; c->hSet = 1; c->got += got; c->saved = got; utime(fn, NULL); fprintf(stderr, "[seekprev] %d pictures kept on this device: the whole bar at once\n", got); } }
/* black bars at the top and bottom of a picture (letterboxing): rows whose brightest pixel stays dark; a picture
   that is nearly all dark (a dark scene, a fade) tells nothing */
static void bars_of(const unsigned char *rgb, int W, int H, int *t, int *b) { int top = 0, bot = 0;
  for (int y = 0; y < H / 2; y++) { int mx = 0; const unsigned char *r = rgb + (size_t)y * W * 3; for (int x = 0; x < W * 3; x += 3) { int v = r[x] + r[x + 1] + r[x + 2]; if (v > mx) mx = v; } if (mx > 60) break; top++; }
  for (int y = H - 1; y >= H / 2; y--) { int mx = 0; const unsigned char *r = rgb + (size_t)y * W * 3; for (int x = 0; x < W * 3; x += 3) { int v = r[x] + r[x + 1] + r[x + 2]; if (v > mx) mx = v; } if (mx > 60) break; bot++; }
  *t = top; *b = bot; }
static void bars_learn(Ctx *c, const unsigned char *rgb) { int t, b; bars_of(rgb, c->W, c->H, &t, &b); if (t + b >= c->H * 3 / 4) return; /* (all dark: nothing learnt) */
  if (!c->barN) { c->barT = t; c->barB = b; } else { if (t < c->barT) c->barT = t; if (b < c->barB) c->barB = b; } c->barN++; }
typedef struct { char fn[1200]; int nk, W, H, n; unsigned kh; int *k, *len, *ktms; unsigned char **jpg; } SaveJob; /* ktms: the keyframe times (ms), kept beside the set (.kt) for another release of the title */
static int kt_write(const char *sp, const int *ms, int nk);
static void *sp_cache_write(void *a) { SaveJob *j = a; nice_to(10); char d[1100]; snprintf(d, sizeof d, "%s", j->fn); char *sl = strrchr(d, '/'); if (sl) *sl = 0;
  long long fr = cache_free(d); long long sz = 21; for (int i = 0; i < j->n; i++) sz += 8 + j->len[i];
  if (fr > CACHE_FREE_MIN + sz) { char tmp[1300]; snprintf(tmp, sizeof tmp, "%s.tmp", j->fn); FILE *f = fopen(tmp, "wb"); int ok = f != NULL;
    if (ok) { ok = fwrite("SBPV1", 1, 5, f) == 5 && fwrite(&j->nk, 4, 1, f) == 1 && fwrite(&j->W, 4, 1, f) == 1 && fwrite(&j->H, 4, 1, f) == 1 && fwrite(&j->n, 4, 1, f) == 1;
      for (int i = 0; ok && i < j->n; i++) ok = fwrite(&j->k[i], 4, 1, f) == 1 && fwrite(&j->len[i], 4, 1, f) == 1 && fwrite(j->jpg[i], 1, j->len[i], f) == (size_t)j->len[i]; if (fclose(f)) ok = 0; }
    if (ok && !rename(tmp, j->fn)) { if (j->ktms) kt_write(j->fn, j->ktms, j->nk); fprintf(stderr, "[seekprev] %d pictures kept on this device (%lld KB)\n", j->n, sz / 1024); ref_write(d, j->kh, j->fn); cache_trim(d); } else unlink(tmp); }
  for (int i = 0; i < j->n; i++) free(j->jpg[i]); free(j->k); free(j->len); free(j->ktms); free(j->jpg); free(j); return NULL; }
static void cache_save(Ctx *c) { /* (caller holds c->mu): a copy of what's made, written by a thread of its own */
  if (c->got <= c->saved || c->got < 4) return; SaveJob *j = calloc(1, sizeof *j); if (!j) return; cache_name(c, j->fn, sizeof j->fn); if (!j->fn[0]) { free(j); return; }
  int n = 0; for (int i = 0; i < c->nk; i++) if (c->e[i].st == 2 && c->e[i].jpg) n++; j->k = malloc(n * sizeof(int) + 1); j->len = malloc(n * sizeof(int) + 1); j->jpg = malloc(n * sizeof(void *) + 1); if (!j->k || !j->len || !j->jpg) { free(j->k); free(j->len); free(j->jpg); free(j); return; }
  for (int i = 0; i < c->nk; i++) if (c->e[i].st == 2 && c->e[i].jpg) { unsigned char *cp = malloc(c->e[i].len); if (!cp) continue; memcpy(cp, c->e[i].jpg, c->e[i].len); j->k[j->n] = i; j->len[j->n] = c->e[i].len; j->jpg[j->n] = cp; j->n++; }
  j->nk = c->nk; j->W = c->W; j->H = c->H; j->kh = key_hash(c->key); if (c->kt && (j->ktms = malloc(sizeof(int) * c->nk))) for (int i = 0; i < c->nk; i++) j->ktms[i] = (int)lround(c->kt[i] * 1000);
  c->saved = c->got; pthread_t t; if (pthread_create(&t, NULL, sp_cache_write, j)) { for (int i = 0; i < j->n; i++) free(j->jpg[i]); free(j->k); free(j->len); free(j->ktms); free(j->jpg); free(j); } else pthread_detach(t); }

/* ---- the fetch: the MKV reader's own ranged read, on a kept-alive connection of this module ---- */
/* connections opened and warmed while the film's index is read, taken by the readers as they start */
static void *warm_one(void *a) { MkvSession *m = a; nice_to(10); for (int i = 0; i < 60 && !net_led_known(mkv_url(m)) && !mkv_dead(m); i++) SDL_Delay(100); /* (once the film's own read has followed its link: each warm one goes straight there) */
  NetRange *r = mkv_dead(m) ? NULL : net_range_new(); if (r && mkv_net_warm(m, r) == 0) { pthread_mutex_lock(&poolMu); if (npool < 10) { pool[npool++] = r; r = NULL; } pthread_mutex_unlock(&poolMu); } if (r) net_range_free(r); mkv_release(m); return NULL; }
static void warm_start(MkvSession *m, int n) { if (warmFor == m) return; warmFor = m; pthread_mutex_lock(&poolMu); for (int i = 0; i < npool; i++) net_range_free(pool[i]); npool = 0; pthread_mutex_unlock(&poolMu);
  for (int i = 0; i < n; i++) { mkv_retain(m); pthread_t t; if (pthread_create(&t, NULL, warm_one, m)) mkv_release(m); else pthread_detach(t); } }
int sp_fetch_key(MkvSession *m, int k, long maxBytes, unsigned char **frame, long *flen, double *t, long *bytes) {
  if (!fnet) { pthread_mutex_lock(&poolMu); if (npool) fnet = pool[--npool]; pthread_mutex_unlock(&poolMu); } if (!fnet) fnet = net_range_new(); if (!fnet) return -1; int rq = 0;
  int r = mkv_key_read(m, fnet, k, fguess, maxBytes, frame, flen, t, bytes, &rq); if (!r) fguess = (long)(fguess * 0.7 + *flen * 1.25 * 0.3); return r; }

/* ---- the player's side ---- */
int sp_torrents(void) { return prev_enabled() && !strcmp(store_get("seekPreviewsTorrent", "false"), "true"); }
static void ctx_close(void) { spHold = 0; /* (the film gone: no conversion of it to wait for) */ pthread_mutex_lock(&gmu); Ctx *c = cur; cur = NULL; pthread_mutex_unlock(&gmu); if (!c) return;
  pthread_mutex_lock(&c->mu); if (!c->partial || c->tor) cache_save(c); c->stop = 1; pthread_cond_broadcast(&c->cv);
  fprintf(stderr, "[seekprev] closed: %d pictures, %d none, %ld KB read in %.0f s, %.0f ms CPU each\n", c->got, c->fails, c->bytes / 1024, mono() - c->t0, c->meanMs); pthread_mutex_unlock(&c->mu); ctx_drop(c);
  for (int i = 0; i < NTEX; i++) texKA[i] = -1; shownK = -1; }
void sp_close(void) { ctx_close(); }
static void link_for(Ctx *c, double mbps);
static void reuse_start(Ctx *c);
static Ctx *ctx_make(MkvSession *m, const char *key, int partial, int prep, double off) {
  static MkvSession *said; int nk = mkv_key_count(m); if (nk < 4) { if (said != m) { said = m; fprintf(stderr, "[seekprev] waiting: %d keyframes known\n", nk); } return NULL; } char codec[32]; unsigned char *pv = NULL; long pl = 0; int vt = mkv_video_track(m, codec, sizeof codec, &pv, &pl); if (vt != 1) { if (said != m) { said = m; fprintf(stderr, "[seekprev] the video can't be read as stored (%d)\n", vt); } return NULL; }
  Ctx *c = calloc(1, sizeof *c); if (!c) return NULL; c->kt = calloc(nk, sizeof *c->kt); c->e = calloc(nk, sizeof *c->e); if (!c->kt || !c->e) { free(c->kt); free(c->e); free(c); return NULL; }
  for (int i = 0; i < nk; i++) { mkv_key_time(m, i, &c->kt[i]); c->kt[i] += off; } /* (off: another copy of the film, its times as the film's) */
  if (pl > 0) { c->priv = malloc(pl); if (c->priv) { memcpy(c->priv, pv, pl); c->privLen = pl; } }
  int mb = plat_mem_total_mb();
#ifdef SB_PHONE
  c->W = prep == 2 ? 480 : mb >= 6000 ? 320 : 256; /* (a download's: a TV's size, for when it is cast to one) */
#else
  c->W = mb >= 1500 ? 480 : 384; /* (a TV: a picture of about a third of the screen: 256 px came out blurred, magnified 2.7x) */
#endif
  c->H = (c->W * 9 / 16) & ~1;
  { const char *dv = getenv("SB_PREV_MEM"); long m = dv ? atol(dv) : mb <= 0 ? 32 : mb < 800 ? 16 : mb < 1100 ? 24 : mb < 1600 ? 32 : mb < 3100 ? 48 : 96; c->jpgMax = m << 20; } /* (the film's pictures in memory: 16 MB on a TV under 800 MB of RAM (about 900 of them), more with more; SB_PREV_MEM: development) */
#ifdef SB_PHONE
  c->slot = mb <= 0 || mb >= 4000 ? 10 : mb >= 2000 ? 15 : 30;
#else
  c->slot = step_s(); /* a TV, a hard rule: one picture every seek step (Settings > Playback), so every press has its own */
#endif
  { double sz = 0, du = 0; const char *q = key ? strrchr(key, '|') : NULL; if (q) { du = atof(q + 1); const char *p2 = q - 1; while (p2 > key && *p2 != '|') p2--; sz = atof(p2 + 1); } if (!(du > 0)) du = c->kt[nk - 1];
    double mbps = du > 0 && sz > 0 ? sz * 8 / du / 1e6 : 0; c->heavy = mbps >= 20; c->ultra = mbps >= 40;
#ifdef SB_PHONE
    if (c->heavy && c->slot < 30) c->slot = 30;
#endif /* (a heavy file, a remux, 4K: its keyframes are big, a picture every 30 s) */
    link_for(c, mbps);
    { long long lo = (mbps >= 35 ? 500LL : 300LL) << 20, cap = sz > 0 ? (long long)(sz * 0.10) : lo; if (cap < lo) cap = lo; if (cap > (800LL << 20)) cap = 800LL << 20; c->capBytes = (long)cap; } /* (a tenth of the file, 300 to 800 MB: some services count what is read) */ fprintf(stderr, "[seekprev] %.0f Mbit/s: a picture every %.0f s, at most %ld MB read\n", mbps, c->slot, c->capBytes >> 20); } /* (memory decides: the picture's width and how close the slots are) */
  snprintf(c->codec, sizeof c->codec, "%s", codec); snprintf(c->key, sizeof c->key, "%s", key ? key : ""); c->m = m; mkv_retain(m); c->nk = nk; c->partial = partial; c->t0 = mono(); c->seekAt = -10; c->guess = 192 * 1024;
  for (int i = 0; i < RING; i++) c->ring[i].k = -1;
  if (partial && !prep && sp_torrents() && !strncmp(mkv_url(m), "http://127.0.0.1", 16)) { /* a torrent through the engine: its keyframes read as previews (lowest priority, never the playhead) */
    char u[600]; snprintf(u, sizeof u, "%s%spreview", mkv_url(m), strchr(mkv_url(m), '?') ? "&" : "?"); mkv_set_key_url(m, u); c->tor = 1; c->multi = 0; c->capBytes = 500L << 20; }
  c->prep = prep; if (!partial || c->tor) cache_load(c); /* (opened before: its pictures at once) */
  pthread_mutex_init(&c->mu, NULL); pthread_cond_init(&c->cv, NULL); int nf = c->tor ? 3 : prep == 1 || partial || (sp_metered && sp_metered()) ? 1 : 4; /* (a torrent: three preview reads at once, each one piece at the lowest priority) */ c->lanes = nf < 3 ? nf : 3; if (c->tight) c->lanes = 1; else if (c->heavy && c->lanes > 2) c->lanes = 2; c->multi = c->tor ? 0 : -1; /* (the wait is the server's answer, not the phone: six at once for the first pass) */ c->refs = 1 + nf + 1;
  for (int i = 0; i < nf; i++) { pthread_t a; if (pthread_create(&a, NULL, fetch_run, c)) c->refs--; else pthread_detach(a); } { pthread_t b; if (pthread_create(&b, NULL, decode_run, c)) c->refs--; else pthread_detach(b); }
#ifndef SB_PHONE
  if (!partial) { c->refs++; pthread_t b2; if (pthread_create(&b2, NULL, decode_run, c)) c->refs--; else pthread_detach(b2); } /* (a TV: a second decoder for the held, paused or idle times) */
#endif
  fprintf(stderr, "[seekprev] %s, %d keyframes, slots of %.0f s, pictures %d px wide%s\n", codec, nk, c->slot, c->W, partial ? ", only near the playhead (a source still coming)" : "");
  if (!partial && !prep && !c->got) reuse_start(c); /* (none kept for this release: another release's, if it is the same cut) */
  return c; }
/* the link against the film that plays (another copy making the pictures: still the playing film's bitrate) */
static void link_for(Ctx *c, double mbps) { extern double best_net_mbps(void); double link = best_net_mbps();
  if (mbps >= 40) c->ultra = 1;
#ifdef SB_PHONE
  c->tight = (mbps > 0 && link > 0 && mbps * 3 > link) || (link <= 0 && mbps >= 20); c->roomy = !c->tight && link > 0 && mbps > 0 && link >= mbps * 6;
#else /* a TV: wired or a steady Wi-Fi, and the buffer guard (may_fill) stops the readers as soon as the film's buffer falls: tight under 1.5x the film's bitrate, roomy from 2x */
  c->tight = (mbps > 0 && link > 0 && mbps * 1.5 > link) || (link <= 0 && mbps >= 20); c->roomy = !c->tight && link > 0 && mbps > 0 && link >= mbps * 2;
#endif
  fprintf(stderr, "[seekprev] link %.0f Mbit/s for a %.0f Mbit/s film: %s\n", link, mbps, (c->tight || c->ultra) ? "while it plays only the finger's pictures, the rest paused" : c->roomy ? "3 readers beside it" : "1 reader beside it"); }
static double key_mbps(const char *key) { double sz = 0, du = 0; const char *q = key ? strrchr(key, '|') : NULL; if (q) { du = atof(q + 1); const char *p2 = q - 1; while (p2 > key && *p2 != '|') p2--; sz = atof(p2 + 1); } return du > 0 && sz > 0 ? sz * 8 / du / 1e6 : 0; }
static void ctx_open(MkvSession *m, const char *key, int partial) { Ctx *c = ctx_make(m, key, partial, 0, 0); if (!c) return; pthread_mutex_lock(&gmu); cur = c; pthread_mutex_unlock(&gmu); }

static Ctx *srcC; static MkvSession *srcM; static double srcOff; /* another copy of the film making its pictures (core/prevsrc), and how far its times sit from the film's */
/* what plays and how it goes, into a context (the film's, or another copy's making its pictures beside it) */
static void ctx_state(Ctx *c, double pos, double dur, double ahead, int buffering, int paused) {
  pthread_mutex_lock(&c->mu); double now = mono();
#ifndef SB_PHONE
  { double st = step_s(); if (st != c->slot) { fprintf(stderr, "[seekprev] the seek step is %.0f s now: a picture every %.0f s\n", st, st); c->slot = st; } }
#endif
  if (c->lastTick > 0 && !c->paused && fabs(pos - (c->pos + (now - c->lastTick))) > 5) c->seekAt = now; /* (a jump: a seek, its reading first) */
  int steady = c->lastTick > 0 && c->playSince > 0 && now - c->playSince >= 10; /* (it had played on for 10 s: a buffering now is a real stall, not the start or a seek's own loading) */
  if (c->lastTick <= 0 || paused || buffering || now - c->seekAt < 1) c->playSince = now; /* (since when it plays on without a pause, stall or seek) */
#ifdef SB_PHONE
  steady = 1;
#endif
  if (buffering && !c->buffering && !paused && steady && now - c->seekAt > 3) { c->bufBack = c->bufBack > 0 ? fmin(300, c->bufBack * 2) : 30; c->fillUntil = now + c->bufBack; c->playSince = now; fprintf(stderr, "[seekprev] the film stalled: no fill for %.0f s\n", c->bufBack); } /* (a stall while it plays: the readers step back, longer each time) */
  if (paused && !c->paused && (!c->partial || c->tor)) cache_save(c); /* (paused: what's made kept, in case the app goes) */
  c->prevAhead = c->ahead; c->pos = pos; c->dur = dur; c->ahead = ahead; c->buffering = buffering; c->paused = paused; c->lastTick = now;
  if (c->tor) { int ok = (paused || (ahead >= 30 && !buffering)) && !(sp_metered && sp_metered()); if (ok) { if (!c->torSince) c->torSince = now; } else c->torSince = 0; /* (a torrent: far pieces once it plays steadily, its buffer full for 8 s, or paused: nothing playing to starve) */
    int go = c->torSince && (paused || now - c->torSince >= 8) && now - c->seekAt >= 5 && c->torOut < SPREAD && (c->capBytes <= 0 || c->bytes < c->capBytes);
    if (go != c->torGo) { c->torGo = go; fprintf(stderr, "[seekprev] torrent: %s (%d far pictures)\n", go ? "steady, reading further pieces" : "only what's downloaded", c->torOut); } }
  if (ahead > c->maxAhead) c->maxAhead = ahead; if (buffering) c->seekAt = now > c->seekAt ? fmax(c->seekAt, now - 2) : c->seekAt;
  pthread_cond_broadcast(&c->cv); pthread_mutex_unlock(&c->mu); }
void sp_player_tick(MkvSession *m, const char *key, int partial, int live, double pos, double dur, double ahead, int buffering, int paused) {
  if (!(dur > 60) && m) { int nk = mkv_key_count(m); double lt = 0; if (nk >= 4 && mkv_key_time(m, nk - 1, &lt) && lt > 60) dur = lt + 5; } /* (the player not playing yet: the film's length from its last keyframe, so the pictures start as soon as the index is in) */
  if (m && !live && !partial && prev_enabled() && lib_ready() && mkv_key_count(m) < 4 && key_mbps(key) < 40) warm_start(m,
#ifdef SB_PHONE
    9
#else
    3 /* (a TV: three, less TLS work while the film loads) */
#endif
    ); int torOn = partial && sp_torrents() && m && !strncmp(mkv_url(m), "http://127.0.0.1", 16); /* (the index still coming: the readers' connections opened meanwhile) */
  int want = m && !live && (!partial || torOn) && dur > 60 && prev_enabled() && lib_ready(); /* (a direct file only for now: a torrent or a download still coming has none) */
  { static int lastWhy = -1; int why = !m ? 1 : live ? 2 : partial && !torOn ? 6 : !(dur > 60) ? 3 : !prev_enabled() ? 4 : !lib_ready() ? 5 : 0; { static double dbgAt; if (getenv("SB_SPDBG") && mono() - dbgAt > 5) { dbgAt = mono(); fprintf(stderr, "[seekprev] tick: m %p live %d pos %.0f dur %.0f ahead %.0f why %d cur %p\n", (void *)m, live, pos, dur, ahead, why, (void *)cur); } }
    if (why != lastWhy) { lastWhy = why; if (why) fprintf(stderr, "[seekprev] off: %s\n", why == 1 ? "no index reader for this source" : why == 2 ? "live" : why == 3 ? "no duration yet" : why == 4 ? "switched off" : why == 6 ? "a torrent or a download still coming" : "no decoder library yet"); } }
  if (want && srcC && srcM == m && (!cur || cur->m != m)) { if (cur) ctx_close(); Ctx *a = srcC; srcC = NULL; srcM = NULL; /* the copy verified: its pictures become the film's */
    pthread_mutex_lock(&a->mu); if (srcOff != 0) for (int i = 0; i < a->nk; i++) a->kt[i] += srcOff; a->prep = 0; link_for(a, key_mbps(key)); pthread_mutex_unlock(&a->mu);
    pthread_mutex_lock(&gmu); cur = a; pthread_mutex_unlock(&gmu); fprintf(stderr, "[seekprev] the pictures come from a lighter copy of the film (%d made, %+.3f s): %s, %d keyframes\n", a->got, srcOff, a->codec, a->nk); }
  if (!m && srcC && !live) { if (cur) ctx_close(); ctx_state(srcC, pos, dur, ahead, buffering, paused); return; } /* (waiting for the copy's check: the film's own not started; the copy minds the film's buffer) */
  if (cur && (!want || cur->m != m)) ctx_close();
  if (!want) return; if (!cur) ctx_open(m, key, partial); Ctx *c = cur; if (!c) return;
  ctx_state(c, pos, dur, ahead, buffering, paused); if (srcC && srcC != c) ctx_state(srcC, pos, dur, ahead, buffering, paused); }
int sp_active(void) { return cur != NULL; }
/* the next episode made ahead: its index read by the caller's own session, 48 pictures over it on one connection,
   kept on this device for when it opens; NULL stops it */
static Ctx *prepC; static MkvSession *prepM;
static void prep_stop(void) { Ctx *c = prepC; prepC = NULL; prepM = NULL; if (!c) return; pthread_mutex_lock(&c->mu); if (!c->stop) cache_save(c); c->stop = 1; pthread_cond_broadcast(&c->cv); pthread_mutex_unlock(&c->mu); ctx_drop(c); }
void sp_prepare(MkvSession *m, const char *key) { if (!m) { prep_stop(); return; } if (prepM == m || !prev_enabled() || !lib_ready() || (sp_metered && sp_metered())) return; if (mkv_key_count(m) < 4) return;
  prep_stop(); prepC = ctx_make(m, key, 0, 1, 0); if (prepC) { pthread_mutex_lock(&prepC->mu); prepC->dur = prepC->kt[prepC->nk - 1] + 5; prepC->ahead = -1; pthread_cond_broadcast(&prepC->cv); pthread_mutex_unlock(&prepC->mu); /* (its length from its last keyframe: nothing plays it to say) */ prepM = m; fprintf(stderr, "[seekprev] making the next episode's pictures ahead\n"); } }
/* a downloaded file's previews made before the download says it's finished: every picture of the grid read from the
   file on the phone (no network, no caps), kept on this device for when it plays. One job at a time */
typedef struct { char url[2100], key[300]; volatile int done; } MakeJob;
static MakeJob *mk;
static void *make_run(void *a) { MakeJob *j = a; nice_to(10); double t0 = mono(); mkvWantCues = 1; MkvSession *m = mkv_open(j->url, 0, 0);
  while (m && mkv_key_count(m) < 4 && !mkv_dead(m) && mono() - t0 < 30) SDL_Delay(200);
  lib_ready(); while (!apiKnown && mono() - t0 < 40) SDL_Delay(100);
  Ctx *c = m && api && mkv_key_count(m) >= 4 ? ctx_make(m, j->key, 0, 2, 0) : NULL;
  if (c) { pthread_mutex_lock(&c->mu); c->dur = c->kt[c->nk - 1] + 5; c->ahead = -1; c->capBytes = 0; pthread_cond_broadcast(&c->cv); pthread_mutex_unlock(&c->mu); int last = -1; double lastAt = mono();
    for (;;) { SDL_Delay(400); pthread_mutex_lock(&c->mu); int g = c->got + c->fails, n = (int)(c->dur / c->slot) + 1, st = c->stop; pthread_mutex_unlock(&c->mu); if (g != last) { last = g; lastAt = mono(); }
      if (st || g >= n || mono() - lastAt > 15 || mono() - t0 > 900) break; }
    pthread_mutex_lock(&c->mu); fprintf(stderr, "[seekprev] a download's previews: %d pictures in %.0f s\n", c->got, mono() - t0); cache_save(c); c->stop = 1; pthread_cond_broadcast(&c->cv); pthread_mutex_unlock(&c->mu); ctx_drop(c); }
  else fprintf(stderr, "[seekprev] a download's previews: none (no index or no decoder)\n");
  if (m) mkv_close(m); j->done = 1; return NULL; }
int sp_make_file(const char *url, const char *key) { if (!prev_enabled() || mk) return 0; lib_ready(); MakeJob *j = calloc(1, sizeof *j); if (!j) return 0; snprintf(j->url, sizeof j->url, "%s", url); snprintf(j->key, sizeof j->key, "%s", key);
  pthread_t t; if (pthread_create(&t, NULL, make_run, j)) { free(j); return 0; } pthread_detach(t); mk = j; return 1; }
int sp_make_busy(void) { if (!mk) return 0; if (mk->done) { free(mk); mk = NULL; return 0; } return 1; }
int sp_prepared(void) { Ctx *c = prepC; if (!c) return 0; pthread_mutex_lock(&c->mu); int d = c->stop; pthread_mutex_unlock(&c->mu); return d; }
/* how much of the film has its pictures, as a scrub finds them: the share of its length within 1.5 slots of a picture
   (the same "close" a scrub lands by, sp_snap), 0..100; -1 no previews. The grid goes on refining after 100 */
double sp_progress_f(void) { Ctx *c = cur ? cur : srcC; if (!c) return -1; static double at, last = -1; static Ctx *lc; if (lc == c && mono() - at < 0.25) return last; lc = c; at = mono();
  /* the share of the film that has its pictures, or never can: a place counts once a keyframe within reach (1.5 slots)
     has its picture or failed for good, or no keyframe reaches it at all; only places still waiting on a keyframe count
     against it, so a few unreadable keyframes or a film's last stretch never hold it at 99 % */
  pthread_mutex_lock(&c->mu); double r = c->slot * 1.5, step = c->slot / 4 > 0.5 ? c->slot / 4 : 0.5; long n = 0, wait = 0; int j0 = 0;
  for (double x = 0; x < c->dur && c->nk > 0; x += step) { n++; while (j0 < c->nk && c->kt[j0] < x - r) j0++; int done = 0, any = 0;
    for (int j = j0; j < c->nk && c->kt[j] <= x + r; j++) { any = 1; if (c->e[j].st >= 2) { done = 1; break; } }
    if (any && !done) wait++; }
  int ex = c->exhausted && !c->nq; pthread_mutex_unlock(&c->mu); last = n ? (n - wait) * 100.0 / n : 0; if (ex && (c->capBytes <= 0 || c->bytes < c->capBytes)) last = 100; /* (the plan done: whatever still "waits" is never read: all there is) */ else if (wait && last > 99.9) last = 99.9; return last; }
int sp_done(void) { Ctx *c = cur ? cur : srcC; if (!c) return 0; pthread_mutex_lock(&c->mu); int busy = c->nq > 0; for (int i = 0; i < c->nk && !busy; i++) if (c->e[i].st == 1) busy = 1;
  int d = (c->exhausted && !busy) || (c->capBytes > 0 && c->bytes >= c->capBytes) || c->stop; pthread_mutex_unlock(&c->mu); return d; } /* nothing more will be made in the background (all there is, or its reading limit) */
int sp_progress(void) { double f = sp_progress_f(); if (f < 0) return -1; int p = (int)f; return f < 100 && p > 99 ? 99 : p; }
int sp_may_make(void) { lib_ready(); return !apiKnown || api != NULL; } /* (asked as a film opens: a library still loading counts, its index is cheap) */
void sp_focus(double t, int dense) { Ctx *c = cur; if (!c) return; pthread_mutex_lock(&c->mu); if (t >= 0 && c->focusOn && fabs(t - c->focusT) > 0.2) c->dir = t > c->focusT ? 1 : -1; c->focusOn = t >= 0; if (t >= 0) c->focusT = t; c->dense = dense;
#ifndef SB_PHONE
  if (t >= 0) { /* a TV: the row's places four steps either side unpacked ahead by the decoder (the nearest last, so
       first: the asks are taken newest first), so a slide finds them ready and the drawing never has to */
    double st = atof(store_get("seekStep", "10")); if (st < 1) st = 10;
    static const int D[] = { 4, -4, 3, -3, 2, -2, 1, -1 };
    for (int i = 0; i < 8; i++) { double ct = t + D[i] * st; if (ct < 0 || (c->dur > 0 && ct > c->dur)) continue;
      int kb = key_at_or_before(c, ct), a2 = -1, b2 = -1; for (int j = kb; j >= 0 && a2 < 0; j--) if (c->e[j].st == 2) a2 = j; for (int j = kb + 1; j < c->nk && b2 < 0; j++) if (c->e[j].st == 2) b2 = j;
      int k = a2 < 0 ? b2 : b2 < 0 ? a2 : (ct - c->kt[a2] <= c->kt[b2] - ct ? a2 : b2); if (k < 0) continue;
      int have = 0; for (int r = 0; r < RING && !have; r++) if (c->ring[r].rgb && c->ring[r].k == k) have = 1; for (int r = 0; r < c->nWant && !have; r++) if (c->wantRgb[r] == k) have = 1; if (have) continue;
      if (c->nWant == 8) memmove(c->wantRgb, c->wantRgb + 1, 7 * sizeof(int)), c->nWant = 7; c->wantRgb[c->nWant++] = k; } }
#endif
 pthread_cond_broadcast(&c->cv); pthread_mutex_unlock(&c->mu); }
void sp_trim(void) { Ctx *c = cur; if (!c) return; pthread_mutex_lock(&c->mu); for (int i = 0; i < RING; i++) { free(c->ring[i].rgb); c->ring[i].rgb = NULL; c->ring[i].k = -1; } pthread_mutex_unlock(&c->mu); }
/* a picture into texture slot (the lock held): unpacked if need be, uploaded once; tol >= 0: while it unpacks, the
   slot's last picture stands in when that near */
static int tex_out(Ctx *c, int slot, int k, int kb, int exact, double t, double tol, SpPic *out) {
  unsigned tex = texA[slot]; int texK = texKA[slot], texW = texWA[slot], texH = texHA[slot];
  unsigned char *rgb = NULL; for (int i = 0; i < RING; i++) if (c->ring[i].rgb && c->ring[i].k == k) { rgb = c->ring[i].rgb; c->ring[i].used = mono(); }
  int W = c->W, H = c->H, ok = 0;
  /* not unpacked yet: here and now, but at most what a frame can take. The first one in each frame always (the middle
     is asked for first), more only while the frame has spent under 3 ms on them: a few cores take well under a
     millisecond each and go on as before; one slow core (8 ms each, two missed a frame) does one, the rest are
     unpacked by the decoder and their places keep what they showed meanwhile */
  static unsigned upF; static double upMs; if (gfx_frame() != upF) { upF = gfx_frame(); upMs = 0; }
  if (!rgb && texK != k && c->e[k].jpg && (upMs == 0 || upMs < 3)) { double u0 = mono(); int x, y, n; unsigned char *px = stbi_load_from_memory(c->e[k].jpg, c->e[k].len, &x, &y, &n, 3);
    if (px && x == W && y == H) { unsigned char *cp = malloc((size_t)x * y * 3); if (cp) { memcpy(cp, px, (size_t)x * y * 3); ring_put(c, k, cp); rgb = cp; } } if (px) stbi_image_free(px); upMs += (mono() - u0) * 1000 + 0.001; }
  if (rgb && texK != k) { if (!tex || texW != W || texH < H) { if (tex) gfx_tex_free(tex); unsigned char *z = calloc((size_t)W * W, 3); tex = z ? gfx_tex_create(z, W, W, 3, 1) : 0; free(z); texW = W; texH = W; }
    if (tex) { gfx_tex_update(tex, rgb, 0, 0, W, H, 3); texK = k; { static Ctx *bc; static int seen[16], ns; if (bc != c) { bc = c; ns = 0; } int dup = 0; for (int i = 0; i < ns; i++) if (seen[i] == k) dup = 1; /* (each picture learnt from once: the same dark one counted three times cropped to a band) */
        if (!dup && c->barN < 16) { if (ns < 16) seen[ns++] = k; bars_learn(c, rgb); } } } }
  if (texK == k) ok = 1;
  else { int q = 0; for (int i = 0; i < c->nWant; i++) if (c->wantRgb[i] == k) q = 1; if (!q) { if (c->nWant == 8) memmove(c->wantRgb, c->wantRgb + 1, 7 * sizeof(int)), c->nWant = 7; c->wantRgb[c->nWant++] = k; pthread_cond_broadcast(&c->cv); }
    if (texK >= 0 && texK < c->nk && fabs(c->kt[texK] - t) <= tol) { k = texK; exact = 0; ok = 1; } } /* (while its picture is unpacked: the one shown, if near) */
  if (ok) { int bt = c->barN >= 3 ? c->barT : 0, bb = c->barN >= 3 ? c->barB : 0; if (bt > H * 15 / 100) bt = H * 15 / 100; if (bb > H * 15 / 100) bb = H * 15 / 100; /* (never more than 15 % a side) */ /* (the bars cut off once 3 pictures agree: the rounded corners on the picture itself) */
    out->tex = tex; out->w = W; out->h = H - bt - bb; out->exact = exact && k == kb; out->t = c->kt[k]; out->u1 = 1; out->v0 = (float)bt / texH; out->v1 = (float)(H - bb) / texH; out->k = k; if (slot == 1) shownK = k; }
  texA[slot] = tex; texKA[slot] = texK; texWA[slot] = texW; texHA[slot] = texH; texUse[slot] = mono(); return ok; }
/* slot 1: the picture for t (the one a scrub lands on); 0 and 2: a neighbour, never the same picture as skip */
int sp_get_at(double t, int slot, int skip, SpPic *out) {
  Ctx *c = cur; if (!c || slot < 0 || slot > 2) return 0; pthread_mutex_lock(&c->mu);
  double tol = c->dur + 1; int kb = key_at_or_before(c, t), k = -1, exact = 0;
  /* steady as the finger moves: the middle picture is the last one made at or before t (else the first after), so it
     changes only when the finger passes another picture; its neighbours are the pictures made just before and just after
     it (slot 0 / 2, from skip), never ones found by a time window that jump with it */
  if (slot == 1 || skip < 0) {
#ifdef SB_PHONE
    for (int j = kb; j >= 0 && k < 0; j--) if (c->e[j].st == 2) k = j; for (int j = kb + 1; j < c->nk && k < 0; j++) if (c->e[j].st == 2) k = j;
#else /* a TV: the nearest picture made, either side (the remote jumps 10 s and more a press: the closest one at once, the exact one following) */
    int a = -1, b = -1; for (int j = kb; j >= 0 && a < 0; j--) if (c->e[j].st == 2) a = j; for (int j = kb + 1; j < c->nk && b < 0; j++) if (c->e[j].st == 2) b = j;
    k = a < 0 ? b : b < 0 ? a : (t - c->kt[a] <= c->kt[b] - t ? a : b);
#endif
    exact = k == kb; }
  else if (slot == 0) { for (int j = skip - 1; j >= 0 && k < 0; j--) if (c->e[j].st == 2) k = j; }
  else { for (int j = skip + 1; j < c->nk && k < 0; j++) if (c->e[j].st == 2) k = j; }
  if (k < 0) { pthread_mutex_unlock(&c->mu); return 0; }
  int ok = tex_out(c, slot, k, kb, exact, t, tol, out); pthread_mutex_unlock(&c->mu); return ok; }
/* the TV row: the picture made nearest t within reach (reach < 0: anywhere), each in a texture of its own (eight kept,
   the least used one taken), so a row of them slides without one picture's upload replacing another's */
int sp_get_cell(double t, double reach, int focus, SpPic *out) {
  Ctx *c = cur; if (!c) return 0; pthread_mutex_lock(&c->mu); int kb = key_at_or_before(c, t), a = -1, b = -1;
  for (int j = kb; j >= 0 && a < 0; j--) if (c->e[j].st == 2) a = j; for (int j = kb + 1; j < c->nk && b < 0; j++) if (c->e[j].st == 2) b = j;
  int k = a < 0 ? b : b < 0 ? a : (t - c->kt[a] <= c->kt[b] - t ? a : b);
  if (k < 0 || (reach >= 0 && fabs(c->kt[k] - t) > reach)) { pthread_mutex_unlock(&c->mu); return 0; }
  int slot = -1; for (int i = 3; i < NTEX; i++) if (texKA[i] == k && texA[i]) slot = i;
  if (slot < 0) { slot = 3; for (int i = 4; i < NTEX; i++) if (texUse[i] < texUse[slot]) slot = i; }
  int ok = tex_out(c, slot, k, kb, k == kb, t, -1, out); if (ok && focus) shownK = k; pthread_mutex_unlock(&c->mu); return ok; }
int sp_get(double t, SpPic *out) { return sp_get_at(t, 1, -1, out); }
double sp_shown_t(void) { Ctx *c = cur; if (!c || shownK < 0 || shownK >= c->nk) return -1; return c->kt[shownK]; }
void sp_dev_log(void) { Ctx *c = cur ? cur : srcC; static double t0, at; if (!c) { t0 = 0; return; } double now = mono(); if (!t0) t0 = now; if (now - at < 2) return; at = now; /* (development: SB_PREV_LOG) */
  double pf = sp_progress_f(); pthread_mutex_lock(&c->mu); int inq = c->nq, rd = 0; for (int i = 0; i < c->nk; i++) if (c->e[i].st == 1) rd++;
  fprintf(stderr, "[prevlog] %5.1f s  %5.1f %%  %4d made  %3d none  %6ld KB  queue %2d  reading %2d  stage %d%s  buffered %.0f%s\n", now - t0, pf, c->got, c->fails, c->bytes / 1024, inq, rd, c->ph, c->exhausted ? " (all asked)" : "", c->ahead, c->paused ? " paused" : "");
  pthread_mutex_unlock(&c->mu); }
int sp_made(void) { Ctx *c = cur; return c ? c->got : 0; } /* (pictures made for this film so far) */
double sp_slot(void) { Ctx *c = cur; return c ? c->slot : 15; }

double sp_snap(double t) {
  Ctx *c = cur; if (!c || !prev_enabled()) return t; pthread_mutex_lock(&c->mu); double r = t;
#ifdef SB_PHONE
  double reach = c->slot * 1.5;
#else
  double reach = 2.0; /* (a TV: where the remote aimed; a picture shown further off stands in, it never moves the seek) */
#endif
  if (shownK >= 0 && shownK < c->nk && c->e[shownK].st == 2 && fabs(c->kt[shownK] - t) <= reach) r = c->kt[shownK]; /* (lands on the picture shown only when it is close: a far one shown for speed is not where the finger is) */
  else { int k = key_at_or_before(c, t); if (t - c->kt[k] <= 1.5 && t >= c->kt[k]) r = c->kt[k]; }
  pthread_mutex_unlock(&c->mu); return r; }

/* ---- another copy of the film making the pictures (core/prevsrc chooses it) ----
   A lighter copy of the same title (a 1080p or 720p SDR file beside a 4K remux) makes the pictures at a fraction of
   the reads and the decoding. It starts as soon as its index is in (the title page, before Play), on its own
   context; the film playing hands it the playhead's state so it never takes the film's bandwidth; once the copy is
   proven the same cut (sp_verify), the player passes it and its pictures become the film's, its times moved by the
   offset found. Its pictures are kept on this device like any film's (its own keyframe count names them). */
void sp_source_start(MkvSession *m, const char *key) { if (!m || srcM == m || !prev_enabled() || !lib_ready() || mkv_key_count(m) < 4) return;
  sp_source_stop(); Ctx *c = ctx_make(m, key, 0, 3, 0); if (!c) return; pthread_mutex_lock(&c->mu); c->dur = c->kt[c->nk - 1] + 5; c->ahead = -1; pthread_cond_broadcast(&c->cv); pthread_mutex_unlock(&c->mu);
  srcC = c; srcM = m; srcOff = 0; fprintf(stderr, "[seekprev] a lighter copy makes the pictures ahead: %s, %d keyframes, %d already kept\n", c->codec, c->nk, c->got); }
void sp_source_stop(void) { Ctx *c = srcC; srcC = NULL; srcM = NULL; if (!c) return; pthread_mutex_lock(&c->mu); cache_save(c); c->stop = 1; pthread_cond_broadcast(&c->cv);
  fprintf(stderr, "[seekprev] the lighter copy stopped: %d pictures, %ld KB read in %.0f s\n", c->got, c->bytes / 1024, mono() - c->t0); pthread_mutex_unlock(&c->mu); ctx_drop(c); }
int sp_source_on(MkvSession *m) { return srcC && (!m || srcM == m); }
int sp_source_made(void) { Ctx *c = srcC; if (!c) return 0; pthread_mutex_lock(&c->mu); int g = c->got; pthread_mutex_unlock(&c->mu); return g; }
void sp_source_offset(double off) { srcOff = off; }
void sp_source_idle(void) { Ctx *c = srcC; if (!c) return; pthread_mutex_lock(&c->mu); c->ahead = -1; c->buffering = 0; c->paused = 0; c->backUntil = 0; pthread_cond_broadcast(&c->cv); pthread_mutex_unlock(&c->mu); } /* (nothing plays: it reads freely) */

/* ---- is the copy the same cut as the film ----
   1. their keyframes line up: encoders put a keyframe on most scene cuts, so the right offset makes hundreds of
   keyframe times meet within a few milliseconds while a wrong one meets only by chance (a histogram of the time
   differences, 5 ms bins over +-10 s, room for a longer logo or intro: the best 15 ms must hold 12 meetings or more
   and 5x what chance gives); 2. their lengths within 4 s once lined up (a faster European release is refused);
   3. the meetings all through the film, not in one part of it: at least 3 in each quarter of its length, each
   quarter at a rate of at least a third of the best quarter's, and from 3 % to 90 % of the film (its start and its
   credits left out) no stretch longer than 8 % of it (3 minutes at least) without one. A cut with a scene taken out
   or added lines up on one side of the change only, so its other side has none; 4. the pictures agree in every
   quarter: keyframes that meet, read from both and decoded small, each pair compared by the brightness of a 24 x 12
   grid of the picture (its black bars left out, so a cropped copy compares with a letterboxed one), normalised
   correlation: in each quarter a pair at 0.8 or more, none anywhere under 0.6, flat or dark pictures skipped.
   Anything short of that: the film's own keyframes make its pictures. (Not told apart: a change in the last tenth
   of the film that keeps its length within 4 s.) */
typedef struct { double off; int best, meet[4], keys[4]; double chance, gap; const char *why; } KeyFit;
#define FIT_WIN 10.0
static int quarter_of(double t, double len) { int q = (int)(t / len * 4); return q < 0 ? 0 : q > 3 ? 3 : q; }
static int meet_at(const double *ta, int na, double s, double tol) { int lo = 0, hi = na - 1; if (na <= 0) return -1; while (lo < hi) { int m = (lo + hi) / 2; if (ta[m] < s - tol) lo = m + 1; else hi = m; } return fabs(ta[lo] - s) <= tol ? lo : -1; }
static int keys_fit(const double *ta, int na, const double *tb, int nb, double win, KeyFit *r) {
  memset(r, 0, sizeof *r); r->why = "";
  if (na < 20 || nb < 20) { r->why = "too few keyframes"; return 0; }
  double la = ta[na - 1], lb = tb[nb - 1]; if (fabs(la - lb) > win + 4) { r->why = "their lengths differ"; return 0; }
  int NB = (int)lround(win / 0.005) * 2 + 1, mid = NB / 2; int *hist = calloc((size_t)NB, sizeof *hist); if (!hist) { r->why = "no memory"; return 0; }
  long pairs = 0; int i0 = 0;
  for (int j = 0; j < nb; j++) { double s = tb[j]; while (i0 < na && ta[i0] < s - win) i0++; for (int i = i0; i < na && ta[i] <= s + win; i++) { int bi = (int)lround((ta[i] - s) / 0.005) + mid; if (bi >= 0 && bi < NB) { hist[bi]++; pairs++; } } }
  int best = 0, at = mid; for (int bi = 1; bi < NB - 1; bi++) { int w = hist[bi - 1] + hist[bi] + hist[bi + 1]; if (w > best) { best = w; at = bi; } } free(hist);
  r->best = best; r->chance = pairs * 3.0 / NB; double c0 = (at - mid) * 0.005; r->off = c0;
  if (best < 12 || best < r->chance * 5) { r->why = "their keyframes don't line up"; return 0; }
  double so = 0; int sn = 0; for (int j = 0; j < nb; j++) { int i = meet_at(ta, na, tb[j] + c0, 0.008); if (i >= 0) { so += ta[i] - tb[j]; sn++; } }
  if (sn) r->off = so / sn;
  if (fabs(lb + r->off - la) > 4) { r->why = "their lengths differ"; return 0; }
  double from = lb * 0.03, to = lb * 0.90, last = from, gap = 0;
  for (int j = 0; j < nb; j++) { int q = quarter_of(tb[j], lb); r->keys[q]++; if (meet_at(ta, na, tb[j] + r->off, 0.008) < 0) continue; r->meet[q]++;
    if (tb[j] >= from && tb[j] <= to) { if (tb[j] - last > gap) gap = tb[j] - last; last = tb[j]; } }
  if (to - last > gap) gap = to - last; r->gap = gap;
  double rmax = 0; for (int q = 0; q < 4; q++) { double rt = r->keys[q] ? (double)r->meet[q] / r->keys[q] : 0; if (rt > rmax) rmax = rt; }
  for (int q = 0; q < 4; q++) { double rt = r->keys[q] ? (double)r->meet[q] / r->keys[q] : 0; if (r->meet[q] < 3 || rt < rmax / 3) { r->why = "their keyframes meet in only part of the film"; return 0; } }
  if (gap > fmax(lb * 0.08, 180)) { r->why = "a long stretch where their keyframes don't meet"; return 0; }
  return 1; }
static void keys_log(const char *who, const KeyFit *r) {
  fprintf(stderr, "[seekprev] %s: %d keyframes meet at %+.3f s (chance %.1f); by quarter %d/%d %d/%d %d/%d %d/%d, longest stretch without %.0f s\n", who, r->best, r->off, r->chance,
          r->meet[0], r->keys[0], r->meet[1], r->keys[1], r->meet[2], r->keys[2], r->meet[3], r->keys[3], r->gap); }
/* the pictures, quarter by quarter: pair(u, i, j) compares film keyframe i with copy keyframe j (the correlation; -1
   unreadable, -2 too flat to tell); has(u, j): the copy (and the film where it meets) can give that pair (NULL: any) */
static int pics_fit(const double *ta, int na, const double *tb, int nb, double off, double (*pair)(void *, int, int), int (*has)(void *, int), void *u, volatile int *gone, const char **why) {
  static const double at[5] = { 0.2, 0.7, 0.45, 0.9, 0.05 }; /* (in each quarter: two places, then three more if those can't tell) */
  double lb = tb[nb - 1]; int good = 0, bad = 0, tried = 0, cover = 0; unsigned char *used = calloc((size_t)nb, 1); if (!used) { *why = "no memory"; return 0; }
  for (int q = 0; q < 4 && !bad && !(gone && *gone); q++) { int ok = 0, att = 0;
    for (int p = 0; p < 5 && !ok && !bad && att < 3 && !(gone && *gone); p++) { double want = lb * (q + at[p]) / 4; int bj = -1, bi = -1; double bd = 1e9;
      for (int j = 0; j < nb; j++) { if (used[j] || fabs(tb[j] - want) > lb * 0.05 || quarter_of(tb[j], lb) != q || fabs(tb[j] - want) >= bd || (has && !has(u, j))) continue;
        int i = meet_at(ta, na, tb[j] + off, 0.012); if (i >= 0) { bd = fabs(tb[j] - want); bj = j; bi = i; } }
      if (bj < 0) continue; used[bj] = 1; double r = pair(u, bi, bj); if (r == -1) continue; att++; tried++;
      if (r == -2) { fprintf(stderr, "[seekprev] copy check at %.0f s: too flat to tell\n", tb[bj]); continue; }
      fprintf(stderr, "[seekprev] copy check at %.0f s: the pictures agree %.2f\n", tb[bj], r); if (r >= 0.8) { good++; ok = 1; } else if (r < 0.6) bad++; }
    cover += ok; }
  free(used); fprintf(stderr, "[seekprev] copy check: %d of %d compared agree (%d of 4 quarters), %d differ\n", good, tried, cover, bad);
  if (cover == 4 && !bad) return 1; *why = bad ? "a picture differs" : "not enough pictures to compare in every quarter"; return 0; }
typedef struct { MkvSession *a, *b; volatile int state, gone; double off; void *da, *db; NetRange *ra, *rb; unsigned char *rgb; } Vfy;
static Vfy *vf; static pthread_mutex_t vfMu = PTHREAD_MUTEX_INITIALIZER;
static int grid_of(const unsigned char *rgb, int W, int H, double *g, double *sd) { int t, b; bars_of(rgb, W, H, &t, &b); int h = H - t - b; if (h < H / 4) return 0;
  double sum = 0, sq = 0; for (int gy = 0; gy < 12; gy++) for (int gx = 0; gx < 24; gx++) { int y0 = t + gy * h / 12, y1 = t + (gy + 1) * h / 12, x0 = gx * W / 24, x1 = (gx + 1) * W / 24; double v = 0; int n = 0;
      for (int y = y0; y < y1; y++) for (int x = x0; x < x1; x++) { const unsigned char *p = rgb + ((size_t)y * W + x) * 3; v += (p[0] * 77 + p[1] * 150 + p[2] * 29) >> 8; n++; }
      v = n ? v / n : 0; g[gy * 24 + gx] = v; sum += v; sq += v * v; }
  double m = sum / 288; *sd = sqrt(fmax(0, sq / 288 - m * m)); for (int i = 0; i < 288; i++) g[i] -= m; return 1; }
static double ncc(const double *a, const double *b) { double ab = 0, aa = 0, bb = 0; for (int i = 0; i < 288; i++) { ab += a[i] * b[i]; aa += a[i] * a[i]; bb += b[i] * b[i]; } return aa > 0 && bb > 0 ? ab / sqrt(aa * bb) : 0; }
static int jpg_grid(const unsigned char *j, int len, double *g, double *sd) { int x = 0, y = 0, n = 0; unsigned char *px = j && len > 0 ? stbi_load_from_memory(j, len, &x, &y, &n, 3) : NULL; if (!px) return -1; int ok = grid_of(px, x, y, g, sd); stbi_image_free(px); return ok ? 0 : -1; }
#define VW 192
#define VH 108
static int key_grid(MkvSession *m, NetRange *r, void *dec, int k, long guess, long cap, unsigned char *rgb, double *g, double *sd) { unsigned char *p = NULL; long l = 0; double kt; long by; int rq;
  if (mkv_key_read(m, r, k, guess, cap, &p, &l, &kt, &by, &rq)) { free(p); return -1; }
  int sw, sh, dk; float dar; int e = api->frame(dec, p, (int)l, VW, VH, rgb, &sw, &sh, &dar, &dk); free(p); return e || !grid_of(rgb, VW, VH, g, sd) ? -1 : 0; }
static double vfy_pair(void *x, int i, int j) { Vfy *v = x; double ga[288], gb[288], sa, sb;
  if (key_grid(v->a, v->ra, v->da, i, 1 << 20, 8 << 20, v->rgb, ga, &sa) || key_grid(v->b, v->rb, v->db, j, 192 << 10, 4 << 20, v->rgb, gb, &sb)) return -1;
  return sa < 6 || sb < 6 ? -2 : ncc(ga, gb); }
static void *vfy_run(void *x) { Vfy *v = x; nice_to(10); double t0 = mono(); int res = -1; const char *why = ""; double *ta = NULL, *tb = NULL;
  for (int i = 0; i < 100 && !apiKnown; i++) SDL_Delay(100); if (!api) { why = "no decoder"; goto out; }
  int na = mkv_key_count(v->a), nb = mkv_key_count(v->b); if (na < 20 || nb < 20) { why = "too few keyframes"; goto out; }
  ta = malloc(na * sizeof *ta); tb = malloc(nb * sizeof *tb); if (!ta || !tb) goto out;
  for (int i = 0; i < na; i++) mkv_key_time(v->a, i, &ta[i]); for (int j = 0; j < nb; j++) mkv_key_time(v->b, j, &tb[j]);
  { KeyFit kf; int ok = keys_fit(ta, na, tb, nb, FIT_WIN, &kf); if (kf.best) keys_log("copy check", &kf); v->off = kf.off; if (!ok) { why = kf.why; goto out; } }
  { char ca[32], cb[32]; unsigned char *xa = NULL, *xb = NULL; long xla = 0, xlb = 0;
    if (mkv_video_track(v->a, ca, sizeof ca, &xa, &xla) != 1 || mkv_video_track(v->b, cb, sizeof cb, &xb, &xlb) != 1) { free(xa); free(xb); why = "a video track that can't be read"; goto out; }
    v->da = api->open(ca, xa, (int)xla); v->db = api->open(cb, xb, (int)xlb); free(xa); free(xb); if (!v->da || !v->db) { why = "no decoder for one of them"; goto out; } }
  v->ra = net_range_new(); v->rb = net_range_new(); v->rgb = malloc(VW * VH * 3); if (!v->ra || !v->rb || !v->rgb) goto out;
  if (pics_fit(ta, na, tb, nb, v->off, vfy_pair, NULL, v, &v->gone, &why)) res = 1;
out:
  fprintf(stderr, "[seekprev] copy check: %s in %.1f s%s%s\n", res > 0 ? "the same cut" : "not used", mono() - t0, res > 0 ? "" : ": ", res > 0 ? "" : why);
  if (v->da) api->close(v->da); if (v->db) api->close(v->db); net_range_free(v->ra); net_range_free(v->rb); free(v->rgb); free(ta); free(tb);
  mkv_release(v->a); mkv_release(v->b); pthread_mutex_lock(&vfMu); int gone = v->gone; v->state = res; pthread_mutex_unlock(&vfMu); if (gone) free(v); return NULL; }
/* ---- another release of the same title and episode: its kept pictures, once proven the same cut ----
   A film that opens with no pictures kept for it looks at the sets kept for its title and episode from other
   releases (another encode: another keyframe count, so another file), each kept with its keyframe times beside it
   (.kt). The keyframe rules above run against the film's own index (the most meetings wins), then the pictures in
   every quarter: the film's own, as its readers make them (asked first for the 8 keyframes where the kept ones meet,
   two per quarter: nothing else read or decoded for this), against the kept ones, at most 2 minutes of waiting. A pass: every kept picture whose keyframe meets one of the film's
   (within 12 ms at the offset found) becomes that keyframe's picture at once; the film's own readers make the rest.
   Anything short of that: nothing changes. */
static void kt_name(const char *sp, char *out, size_t cap) { snprintf(out, cap, "%s", sp); size_t n = strlen(out); if (n > 3 && !strcmp(out + n - 3, ".sp")) memcpy(out + n - 3, ".kt", 4); }
static double *kt_load(const char *sp, int nk) { char fn[1200]; kt_name(sp, fn, sizeof fn); FILE *f = fopen(fn, "rb"); if (!f) return NULL; char mg[6] = ""; int n = 0; double *t = NULL;
  if (fread(mg, 1, 5, f) == 5 && !memcmp(mg, "SBKT1", 5) && fread(&n, 4, 1, f) == 1 && n == nk && n >= 4 && n <= 200000 && (t = malloc(sizeof *t * n)))
    for (int i = 0; i < n; i++) { int ms; if (fread(&ms, 4, 1, f) != 1 || (i && ms < t[i - 1] * 1000 - 0.5)) { free(t); t = NULL; break; } t[i] = ms / 1000.0; } /* (in order, or not used) */
  fclose(f); return t; }
static int kt_write(const char *sp, const int *ms, int nk) { char fn[1200], tmp[1300]; kt_name(sp, fn, sizeof fn); snprintf(tmp, sizeof tmp, "%s.tmp", fn); FILE *f = fopen(tmp, "wb"); if (!f) return 0;
  int ok = fwrite("SBKT1", 1, 5, f) == 5 && fwrite(&nk, 4, 1, f) == 1 && fwrite(ms, 4, (size_t)nk, f) == (size_t)nk; if (fclose(f)) ok = 0; if (!ok || rename(tmp, fn)) { unlink(tmp); return 0; } return 1; }
/* a kept set's pictures: where each one sits in its file (len 0: none) */
static int set_index(FILE *f, int nk, int *W, int *H, long *at, int *len) { char mg[6] = ""; int fnk = 0, n = 0, got = 0; rewind(f);
  if (fread(mg, 1, 5, f) != 5 || memcmp(mg, "SBPV1", 5) || fread(&fnk, 4, 1, f) != 1 || fread(W, 4, 1, f) != 1 || fread(H, 4, 1, f) != 1 || fread(&n, 4, 1, f) != 1 || fnk != nk || n < 0 || n > nk) return 0;
  for (int i = 0; i < n; i++) { int k = -1, l = 0; if (fread(&k, 4, 1, f) != 1 || fread(&l, 4, 1, f) != 1 || k < 0 || k >= nk || l <= 0 || l > (1 << 20)) break; at[k] = ftell(f); len[k] = l; got++; if (fseek(f, l, SEEK_CUR)) break; }
  return got; }
typedef struct { Ctx *c; const double *ta, *tb; int na, nb; double off; FILE *f; long *at; int *len; } Reu;
static void (*stAsk)(Ctx *c); /* (the self-test: its made-up readers answer what was asked) */
static int reu_has(void *x, int j) { Reu *u = x; if (u->len[j] <= 0) return 0; int i = meet_at(u->ta, u->na, u->tb[j] + u->off, 0.012); if (i < 0) return 0;
  pthread_mutex_lock(&u->c->mu); int ok = u->c->e[i].st == 2 && u->c->e[i].jpg; pthread_mutex_unlock(&u->c->mu); return ok; }
static double reu_pair(void *x, int i, int j) { Reu *u = x; double ga[288], gb[288], sa = 0, sb = 0; unsigned char *a = NULL; int al = 0;
  pthread_mutex_lock(&u->c->mu); if (u->c->e[i].st == 2 && u->c->e[i].jpg && (a = malloc(u->c->e[i].len))) { al = u->c->e[i].len; memcpy(a, u->c->e[i].jpg, al); } pthread_mutex_unlock(&u->c->mu);
  unsigned char *b = malloc(u->len[j]); int ok = a && b && !fseek(u->f, u->at[j], SEEK_SET) && fread(b, 1, u->len[j], u->f) == (size_t)u->len[j] && !jpg_grid(a, al, ga, &sa) && !jpg_grid(b, u->len[j], gb, &sb);
  free(a); free(b); return !ok ? -1 : sa < 6 || sb < 6 ? -2 : ncc(ga, gb); }
/* the check and, on a pass, the pictures placed: how many (0 none; why and the offset for the log and the self-test) */
static int reuse_check(Ctx *c, double wait, const char **whyOut, double *offOut) {
  const char *why = "no other release kept"; int placed = 0, seen = 0; char d[1100]; double *ta = NULL, *tb = NULL; long *at = NULL; int *len = NULL; FILE *f = NULL; char pick[1200] = ""; int pnk = 0; KeyFit best; memset(&best, 0, sizeof best);
  if (!cache_dir(d, sizeof d)) goto out; unsigned kh = key_hash(c->key);
  pthread_mutex_lock(&c->mu); int na = c->nk; ta = malloc(sizeof *ta * na); if (ta) memcpy(ta, c->kt, sizeof *ta * na); pthread_mutex_unlock(&c->mu); if (!ta) goto out;
  { DIR *dd = opendir(d); if (!dd) goto out; struct dirent *e;
    while ((e = readdir(dd)) && seen < 8 && !c->stop) { unsigned h = 0; int nk = 0; if (sscanf(e->d_name, "%8x-%d.sp", &h, &nk) != 2 || nk < 20 || nk == na) continue; char fn[1200]; name_for(d, kh, nk, fn, sizeof fn); const char *b = strrchr(fn, '/'); if (!b || strcmp(b + 1, e->d_name)) continue;
      double *t = kt_load(fn, nk); if (!t) continue; seen++; KeyFit kf; int ok = keys_fit(ta, na, t, nk, FIT_WIN, &kf); if (kf.best) keys_log("another release", &kf);
      if (ok && (!pick[0] || kf.best > best.best)) { free(tb); tb = t; best = kf; pnk = nk; snprintf(pick, sizeof pick, "%s", fn); } else { if (!pick[0]) why = kf.why; free(t); } }
    closedir(dd); }
  if (!pick[0] || c->stop) goto out;
  int nb = pnk, W = 0, H = 0; f = fopen(pick, "rb"); at = calloc((size_t)nb, sizeof *at); len = calloc((size_t)nb, sizeof *len); if (!f || !at || !len) { why = "its file can't be read"; goto out; }
  if (set_index(f, nb, &W, &H, at, len) < 4) { why = "its file can't be read"; goto out; }
  pthread_mutex_lock(&c->mu); int same = W == c->W && H == c->H; pthread_mutex_unlock(&c->mu); if (!same) { why = "its pictures are another size"; goto out; }
  Reu u = { c, ta, tb, na, nb, best.off, f, at, len }; double lb = tb[nb - 1], t0 = mono();
  { static const double at2[2] = { 0.2, 0.7 }; int ask[8], n = 0; /* (the film's pictures asked for where the kept ones meet: two per quarter, where the comparison looks first) */
    for (int q = 0; q < 4; q++) for (int p = 0; p < 2; p++) { double want = lb * (q + at2[p]) / 4, bd = lb * 0.05; int bi = -1;
        for (int j = 0; j < nb; j++) { if (len[j] <= 0 || quarter_of(tb[j], lb) != q || fabs(tb[j] - want) >= bd) continue; int i = meet_at(ta, na, tb[j] + best.off, 0.012); if (i >= 0) { bd = fabs(tb[j] - want); bi = i; } }
        if (bi >= 0) ask[n++] = bi; }
    pthread_mutex_lock(&c->mu); memcpy(c->ask, ask, sizeof(int) * n); c->nAsk = n; pthread_cond_broadcast(&c->cv); pthread_mutex_unlock(&c->mu); if (stAsk) stAsk(c); }
  for (;;) { int per[4] = { 0 }; for (int j = 0; j < nb; j++) if (reu_has(&u, j)) per[quarter_of(tb[j], lb)]++; /* (the film's own pictures where they meet, in every quarter) */
    int mn = per[0]; for (int q = 1; q < 4; q++) if (per[q] < mn) mn = per[q]; double w = mono() - t0;
    if (mn >= 2 || (mn >= 1 && w >= wait / 2) || w >= wait || c->stop) break; SDL_Delay(1000); }
  pthread_mutex_lock(&c->mu); c->nAsk = 0; pthread_mutex_unlock(&c->mu);
  if (c->stop || !pics_fit(ta, na, tb, nb, best.off, reu_pair, reu_has, &u, (volatile int *)&c->stop, &why)) goto out;
  { int n = 0; for (int j = 0; j < nb; j++) if (len[j] > 0) n++; int *ki = malloc(sizeof *ki * (n + 1)), *kl = malloc(sizeof *kl * (n + 1)); unsigned char **kj = calloc((size_t)n + 1, sizeof *kj); int m = 0;
    if (ki && kl && kj) for (int j = 0; j < nb; j++) { if (len[j] <= 0) continue; int i = meet_at(ta, na, tb[j] + best.off, 0.012); if (i < 0) continue; unsigned char *p = malloc(len[j]);
      if (!p || fseek(f, at[j], SEEK_SET) || fread(p, 1, len[j], f) != (size_t)len[j]) { free(p); continue; } ki[m] = i; kl[m] = len[j]; kj[m] = p; m++; }
    pthread_mutex_lock(&c->mu); if (!c->stop) for (int x = 0; x < m; x++) { Ent *en = &c->e[ki[x]]; if ((en->st != 0 && en->st != 3) || c->jpgBytes + kl[x] > c->jpgMax) continue; en->jpg = kj[x]; kj[x] = NULL; en->len = kl[x]; en->st = 2; c->jpgBytes += kl[x]; c->got++; placed++; }
    if (placed) { c->hSet = 1; pthread_cond_broadcast(&c->cv); } pthread_mutex_unlock(&c->mu);
    for (int x = 0; x < m; x++) free(kj[x]); free(ki); free(kl); free(kj); }
  if (!placed) why = "nothing left to take";
out:
  if (placed) fprintf(stderr, "[seekprev] %d pictures from another release of this title (%d keyframes, %+.3f s): the bar at once\n", placed, pnk, best.off);
  else if (seen) fprintf(stderr, "[seekprev] another release's pictures: not used: %s\n", why);
  if (whyOut) *whyOut = placed ? "" : why; if (offOut) *offOut = best.off;
  if (f) fclose(f); free(at); free(len); free(ta); free(tb); return placed; }
static void *reuse_run(void *x) { Ctx *c = x; nice_to(10); reuse_check(c, 120, NULL, NULL); ctx_drop(c); return NULL; }
static void reuse_start(Ctx *c) { pthread_mutex_lock(&c->mu); c->refs++; pthread_mutex_unlock(&c->mu); pthread_t t; if (pthread_create(&t, NULL, reuse_run, c)) ctx_drop(c); else pthread_detach(t); }
int sp_verify_start(MkvSession *film, MkvSession *copy) { sp_verify_reset(); Vfy *v = calloc(1, sizeof *v); if (!v) return 0; v->a = film; v->b = copy; mkv_retain(film); mkv_retain(copy);
  pthread_t t; if (pthread_create(&t, NULL, vfy_run, v)) { mkv_release(film); mkv_release(copy); free(v); return 0; } pthread_detach(t); vf = v; return 1; }
int sp_verify_state(double *off) { Vfy *v = vf; if (!v) return -2; pthread_mutex_lock(&vfMu); int s = v->state; pthread_mutex_unlock(&vfMu); if (s > 0 && off) *off = v->off; return s; } /* 0 running, 1 the same, -1 not, -2 none */
void sp_verify_reset(void) { Vfy *v = vf; vf = NULL; if (!v) return; pthread_mutex_lock(&vfMu); int done = v->state != 0; v->gone = 1; pthread_mutex_unlock(&vfMu); if (done) free(v); }

/* development: SB_SP_SELFTEST=1 checks the previews' file rules on this device's data folder (a test film's key), then
   the app ends (0 passed, 3 not). Each case is a film open (a context of its own, nothing decoded) */
static int stFails, stChecks;
#define ST(c, what) do { stChecks++; if (!(c)) { stFails++; fprintf(stderr, "[sp-selftest] FAIL %s\n", what); } } while (0)
static Ctx *st_ctx(const char *key, int nk, int W, int made) { Ctx *c = calloc(1, sizeof *c); pthread_mutex_init(&c->mu, NULL); pthread_cond_init(&c->cv, NULL); snprintf(c->key, sizeof c->key, "%s", key);
  c->nk = nk; c->W = W; c->H = W * 9 / 16; c->e = calloc((size_t)nk, sizeof *c->e);
  for (int i = 0; i < made && i < nk; i++) { c->e[i].jpg = malloc(4); memcpy(c->e[i].jpg, "TVJP", 4); c->e[i].len = 4; c->e[i].st = 2; c->jpgBytes += 4; c->got++; } return c; }
static void st_free(Ctx *c) { for (int i = 0; i < c->nk; i++) free(c->e[i].jpg); free(c->e); pthread_mutex_destroy(&c->mu); pthread_cond_destroy(&c->cv); free(c); }
static unsigned char *st_file(int nk, int W, int n, size_t *len) { size_t L = 21 + (size_t)n * (8 + 5); unsigned char *b = malloc(L), *p = b; memcpy(p, "SBPV1", 5); p += 5; memcpy(p, &nk, 4); p += 4; memcpy(p, &W, 4); p += 4; int H = W * 9 / 16; memcpy(p, &H, 4); p += 4; memcpy(p, &n, 4); p += 4;
  for (int i = 0; i < n; i++) { int k = i, l = 5; memcpy(p, &k, 4); p += 4; memcpy(p, &l, 4); p += 4; memcpy(p, "PHONE", 5); p += 5; } *len = L; return b; }
static int st_phone_pics(Ctx *c) { int n = 0; for (int i = 0; i < c->nk; i++) if (c->e[i].st == 2 && c->e[i].len == 5 && !memcmp(c->e[i].jpg, "PHONE", 5)) n++; return n; }
static void st_clear(const char *key) { char d[1100]; if (!cache_dir(d, sizeof d)) return; unsigned kh = key_hash(key); char rf[1200]; snprintf(rf, sizeof rf, "%s/k%08x.ref", d, kh); unlink(rf);
  for (int nk = 4; nk <= 400; nk++) { char fn[1200]; name_for(d, kh, nk, fn, sizeof fn); unlink(fn); } }
/* the same-cut rules and the reuse across releases, on made-up releases of a 40-minute episode: its scene cuts
   (one every 4 s on average), each release a keyframe on most cuts (its own choice of them) and every few seconds
   between, on a 23.976 fps grid; a picture shows its scene (a pattern of blocks of its own, with the release's grain) */
static unsigned stR;
static double st_rnd(void) { stR = stR * 1103515245u + 12345u; return ((stR >> 8) & 0xFFFFFF) / 16777216.0; }
typedef struct { double at, from, len; } StSeg; /* a release: its stretch at `at` is the content's from .. from+len */
static double *stCut; static int stNc;
static void st_cuts(unsigned seed, double upto) { free(stCut); stR = seed; int cap = (int)(upto / 2) + 64; stCut = malloc(sizeof *stCut * cap); stNc = 0; double t = 0;
  while (t < upto && stNc < cap) { stCut[stNc++] = t; t += 0.6 - 3.4 * log(1 - st_rnd() * 0.999); } }
static double st_content(const StSeg *sg, int ns, double t) { for (int s = ns - 1; s >= 0; s--) if (t >= sg[s].at - 1e-6) return sg[s].from + (t - sg[s].at); return t; }
static int st_scene(double ct) { int lo = 0, hi = stNc - 1; while (lo < hi) { int m = (lo + hi + 1) / 2; if (stCut[m] <= ct + 0.03) lo = m; else hi = m - 1; } return lo; } /* (a keyframe on a cut, rounded to its frame, shows the new scene) */
static int dcmp(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }
static double *st_release(const StSeg *sg, int ns, unsigned seed, double gop, int *nk) { stR = seed; int cap = stNc * 2 + 4096, n = 0; double *k = malloc(sizeof *k * cap), end = 0;
  for (int s = 0; s < ns; s++) { if (n < cap) k[n++] = sg[s].at; for (int c = 0; c < stNc; c++) if (stCut[c] > sg[s].from && stCut[c] < sg[s].from + sg[s].len && st_rnd() < 0.85 && n < cap) k[n++] = sg[s].at + stCut[c] - sg[s].from; if (sg[s].at + sg[s].len > end) end = sg[s].at + sg[s].len; }
  if (n < cap) k[n++] = end - 0.5; qsort(k, n, sizeof *k, dcmp);
  double *o = malloc(sizeof *o * cap * 4); int m = 0; const double fps = 24000.0 / 1001;
  for (int i = 0; i < n; i++) { double t = round(k[i] * fps) / fps; if (m && t - o[m - 1] < 0.04) continue; while (m && t - o[m - 1] > gop) { o[m] = o[m - 1] + gop; o[m] = round(o[m] * fps) / fps; m++; } o[m++] = t; }
  for (int i = 0; i < m; i++) o[i] = round(o[i] * 1000) / 1000; *nk = m; free(k); return o; }
static unsigned char *st_pic(int scene, unsigned look, unsigned grain, int W, int H, int *len) { unsigned char *rgb = malloc((size_t)W * H * 3); unsigned r0 = (unsigned)scene * 2654435761u ^ look;
  for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) { unsigned b = r0 ^ ((unsigned)(y * 12 / H) * 977u + (unsigned)(x * 24 / W) * 131u); b = b * 1103515245u + 12345u; b ^= b >> 13; b *= 2246822519u; b ^= b >> 16;
      grain = grain * 1103515245u + 12345u; int nz = (int)((grain >> 16) % 13) - 6; for (int ch = 0; ch < 3; ch++) { int v = 30 + (int)((b >> (ch * 8)) % 200) + nz; rgb[((size_t)y * W + x) * 3 + ch] = (unsigned char)(v < 0 ? 0 : v > 255 ? 255 : v); } }
  struct { unsigned char *p; int len, cap; } bf = { NULL, 0, 0 }; stbi_write_jpg_to_func(jw, &bf, W, H, 3, rgb, 80); free(rgb); *len = bf.len; return bf.p; }
#define STW 160
#define STH 90
/* a kept set for a release: a picture every 10 s (its keyframe nearest), with its keyframe times */
static void st_keep(const char *key, const double *t, int nk, const StSeg *sg, int ns, unsigned look, unsigned grain) { char d[1100], fn[1200]; if (!cache_dir(d, sizeof d)) return; name_for(d, key_hash(key), nk, fn, sizeof fn);
  int *ks = malloc(sizeof *ks * nk), n = 0; for (double s = 5; s < t[nk - 1]; s += 10) { int b = 0; for (int i = 1; i < nk; i++) if (fabs(t[i] - s) < fabs(t[b] - s)) b = i; if (!n || ks[n - 1] != b) ks[n++] = b; }
  FILE *f = fopen(fn, "wb"); int W = STW, H = STH; fwrite("SBPV1", 1, 5, f); fwrite(&nk, 4, 1, f); fwrite(&W, 4, 1, f); fwrite(&H, 4, 1, f); fwrite(&n, 4, 1, f);
  for (int i = 0; i < n; i++) { int l = 0; unsigned char *p = st_pic(st_scene(st_content(sg, ns, t[ks[i]])), look, grain + (unsigned)ks[i], W, H, &l); fwrite(&ks[i], 4, 1, f); fwrite(&l, 4, 1, f); fwrite(p, 1, l, f); free(p); }
  fclose(f); int *ms = malloc(sizeof *ms * nk); for (int i = 0; i < nk; i++) ms[i] = (int)lround(t[i] * 1000); kt_write(fn, ms, nk); free(ms); free(ks); }
/* the film open now: its keyframes, and its own first pictures, one a minute, within the quarters asked (a bit per quarter) */
static Ctx *st_film(const char *key, const double *t, int nk, int quarters) { Ctx *c = st_ctx(key, nk, STW, 0); c->H = STH; c->kt = malloc(sizeof *c->kt * nk); memcpy(c->kt, t, sizeof *c->kt * nk); c->jpgMax = 64 << 20;
  StSeg one = { 0, 0, 1e9 }; for (double s = 25; s < t[nk - 1]; s += 60) { if (!(quarters >> quarter_of(s, t[nk - 1]) & 1)) continue; int b = 0; for (int i = 1; i < nk; i++) if (fabs(t[i] - s) < fabs(t[b] - s)) b = i; if (c->e[b].st == 2) continue;
    int l = 0; c->e[b].jpg = st_pic(st_scene(st_content(&one, 1, t[b])), 0, 777u + (unsigned)b, STW, STH, &l); c->e[b].len = l; c->e[b].st = 2; c->jpgBytes += l; c->got++; } return c; }
static int stQuarters;
static void st_answer(Ctx *c) { StSeg one = { 0, 0, 1e9 }; for (int a = 0; a < c->nAsk; a++) { int b = c->ask[a]; if (c->e[b].st == 2 || !(stQuarters >> quarter_of(c->kt[b], c->kt[c->nk - 1]) & 1)) continue;
    int l = 0; c->e[b].jpg = st_pic(st_scene(st_content(&one, 1, c->kt[b])), 0, 555u + (unsigned)b, STW, STH, &l); c->e[b].len = l; c->e[b].st = 2; c->jpgBytes += l; c->got++; } }
/* placed right: each picture taken shows the scene at its own keyframe */
static int st_right(Ctx *c, int was[]) { int bad = 0, n = 0; StSeg one = { 0, 0, 1e9 }; for (int i = 0; i < c->nk; i++) { if (c->e[i].st != 2 || was[i]) continue; n++; int l = 0; unsigned char *p = st_pic(st_scene(st_content(&one, 1, c->kt[i])), 0, 1, STW, STH, &l);
    double ga[288], gb[288], sa, sb; if (jpg_grid(p, l, ga, &sa) || jpg_grid(c->e[i].jpg, c->e[i].len, gb, &sb) || ncc(ga, gb) < 0.9) bad++; free(p); } return n && !bad; }
static void st_clear_title(const char *key) { char d[1100]; if (!cache_dir(d, sizeof d)) return; unsigned kh = key_hash(key); DIR *dd = opendir(d); if (!dd) return; struct dirent *e;
  while ((e = readdir(dd))) { unsigned h = 0; int nk = 0; if (sscanf(e->d_name, "%8x-%d.", &h, &nk) != 2) continue; char fn[1200]; name_for(d, kh, nk, fn, sizeof fn); const char *b = strrchr(fn, '/'); if (!b || strncmp(b + 1, e->d_name, strlen(b + 1) - 3)) continue;
    char p[1300]; snprintf(p, sizeof p, "%s/%s", d, e->d_name); unlink(p); } closedir(dd); }
/* one case: the film (release A) open, release B kept; returns the pictures taken */
static int st_case(const char *what, const StSeg *fa, int nfa, unsigned sa, double ga, const StSeg *fb, int nfb, unsigned sb, double gb, unsigned lookB, int quarters, int wantKeys, int wantPics, double wantOff, const char *wantWhy) {
  const char *K = "ttSELFTEST2|ttSELFTEST2:1:1|x"; int na, nb; double *ta = st_release(fa, nfa, sa, ga, &na), *tb = st_release(fb, nfb, sb, gb, &nb); KeyFit kf; int kok = keys_fit(ta, na, tb, nb, FIT_WIN, &kf);
  fprintf(stderr, "[sp-selftest] %s: %d and %d keyframes; ", what, na, nb); keys_log("keys", &kf);
  char m1[200]; snprintf(m1, sizeof m1, "%s: the keyframe rules %s (%s)", what, wantKeys ? "pass" : "refuse", kf.why); ST(kok == wantKeys, m1);
  if (wantWhy && !kok) { snprintf(m1, sizeof m1, "%s: refused for the right reason (%s, not %s)", what, wantWhy, kf.why); ST(!strcmp(kf.why, wantWhy), m1); }
  st_clear_title(K); st_keep(K, tb, nb, fb, nfb, lookB, 99); Ctx *c = st_film(K, ta, na, quarters); int *was = calloc(na, sizeof *was); for (int i = 0; i < na; i++) was[i] = c->e[i].st == 2; int own = c->got;
  const char *why = ""; double off = 0; stQuarters = quarters; stAsk = st_answer; int got = reuse_check(c, 0, &why, &off); stAsk = NULL;
  snprintf(m1, sizeof m1, "%s: %s (%d taken, %s)", what, wantPics ? "its pictures taken, a quarter of its 240 or more" : "nothing taken", got, why); ST(wantPics ? got >= 60 : got == 0, m1); (void)own;
  if (wantPics) { snprintf(m1, sizeof m1, "%s: at the right offset (%+.3f, want %+.3f) and each picture its own keyframe's scene", what, off, wantOff); ST(fabs(off - wantOff) < 0.01 && st_right(c, was), m1); }
  if (wantWhy && wantKeys && !wantPics && got == 0) { snprintf(m1, sizeof m1, "%s: refused for the right reason (%s, not %s)", what, wantWhy, why); ST(!strcmp(why, wantWhy), m1); }
  free(was); free(c->kt); st_free(c); st_clear_title(K); free(ta); free(tb); return got; }
static void st_cut_cases(void) {
  st_cuts(4242, 4000); const double L = 2400;
  StSeg film[1] = { { 0, 0, L } };
  /* same encode through another link: the same keyframes (another file only if the count differs: here the reuse path still proves it) */
  { const char *K = "ttSELFTEST2|ttSELFTEST2:1:1|x"; int na; double *ta = st_release(film, 1, 11, 10, &na); st_clear_title(K); st_keep(K, ta, na, film, 1, 0, 99); /* the same encode through another link: its own file, as today */
    Ctx *c = st_film(K, ta, na, 0); cache_load(c); ST(c->got > 200, "the same encode through another link: its kept pictures at once, as today"); free(c->kt); st_free(c); st_clear_title(K); free(ta); }
  st_case("another encode of the same cut", film, 1, 11, 10, film, 1, 22, 4.2, 0, 15, 1, 1, 0, NULL);
  { StSeg b[2] = { { 0, 3500, 5 }, { 5, 0, L } }; st_case("a 5 s longer intro", film, 1, 11, 10, b, 2, 22, 4.2, 0, 15, 1, 1, -5, NULL); }
  { StSeg b[2] = { { 0, 0, 1900 }, { 1900, 2020, L - 2020 } }; st_case("2 minutes taken out in the last quarter", film, 1, 11, 10, b, 2, 22, 4.2, 0, 15, 0, 0, 0, "their lengths differ"); }
  { StSeg b[3] = { { 0, 0, 1900 }, { 1900, 2020, L - 2020 }, { L - 120, 3600, 120 } }; /* (the same length: 2 minutes more credits after) */
    st_case("2 minutes taken out in the last quarter, the same length", film, 1, 11, 10, b, 3, 22, 4.2, 0, 15, 0, 0, 0, "their keyframes meet in only part of the film"); }
  { StSeg b[3] = { { 0, 0, 700 }, { 700, 820, 1580 }, { 2280, 3600, 120 } }; st_case("2 minutes taken out in the first third, the same length", film, 1, 11, 10, b, 3, 22, 4.2, 0, 15, 0, 0, 0, NULL); }
  { double *keep = stCut; int kn = stNc; stCut = NULL; st_cuts(9191, 4000); double *other = stCut; int on = stNc; /* another film: its own cuts */
    int na, nb; stCut = keep; stNc = kn; double *ta = st_release(film, 1, 11, 10, &na); stCut = other; stNc = on; double *tb = st_release(film, 1, 22, 4.2, &nb); KeyFit kf; int ok = keys_fit(ta, na, tb, nb, FIT_WIN, &kf);
    fprintf(stderr, "[sp-selftest] another film of the same length: "); keys_log("keys", &kf); { char m1[200]; snprintf(m1, sizeof m1, "another film of the same length: refused (%s)", kf.why); ST(!ok, m1); } free(ta); free(tb); free(other); stCut = keep; stNc = kn; }
  st_case("another encode with other pictures", film, 1, 11, 10, film, 1, 22, 4.2, 0x5eed, 15, 1, 0, 0, "a picture differs");
  st_case("the film's own pictures in three quarters only", film, 1, 11, 10, film, 1, 22, 4.2, 0, 7, 1, 0, 0, "not enough pictures to compare in every quarter");
  free(stCut); stCut = NULL; }
int sp_selftest(void) {
  const char *K = "ttSELFTEST|ttSELFTEST:1:1|x"; size_t L; unsigned char *b;
  /* 1. a stream with nothing from a phone: its own pictures stay, a reload with no file changes nothing */
  st_clear(K); { Ctx *c = st_ctx(K, 200, 480, 10); pthread_mutex_lock(&gmu); cur = c; pthread_mutex_unlock(&gmu); sp_reload(K);
    ST(c->got == 10 && c->W == 480 && c->e[0].st == 2 && !memcmp(c->e[0].jpg, "TVJP", 4), "no file from a phone: the pictures made here stay"); pthread_mutex_lock(&gmu); cur = NULL; pthread_mutex_unlock(&gmu); st_free(c); }
  /* 2. a cast download with its previews: the few made early let go, the phone's whole set taken, at its size */
  st_clear(K); b = st_file(200, 320, 150, &L); ST(sp_import(K, b, L) == 1, "the phone's file kept"); free(b);
  { char f[1200]; ST(sp_cache_find(K, f, sizeof f) == 1, "found by the film alone"); }
  { Ctx *c = st_ctx(K, 200, 480, 10); pthread_mutex_lock(&gmu); cur = c; pthread_mutex_unlock(&gmu); sp_reload(K);
    ST(c->got == 150 && st_phone_pics(c) == 150 && c->W == 320, "a few made early: the phone's 150 taken instead, at its size"); pthread_mutex_lock(&gmu); cur = NULL; pthread_mutex_unlock(&gmu); st_free(c); }
  /* 3. 64 or more made here: kept as they are (another size: the phone's not mixed in) */
  { Ctx *c = st_ctx(K, 200, 480, 70); pthread_mutex_lock(&gmu); cur = c; pthread_mutex_unlock(&gmu); sp_reload(K);
    ST(c->got == 70 && st_phone_pics(c) == 0 && c->W == 480, "64 or more made here: nothing changes"); pthread_mutex_lock(&gmu); cur = NULL; pthread_mutex_unlock(&gmu); st_free(c); }
  /* 4. the phone's file for another keyframe count (not this file): the pictures made here are never dropped */
  st_clear(K); b = st_file(199, 320, 150, &L); sp_import(K, b, L); free(b);
  { Ctx *c = st_ctx(K, 200, 480, 10); pthread_mutex_lock(&gmu); cur = c; pthread_mutex_unlock(&gmu); sp_reload(K);
    ST(c->got == 10 && st_phone_pics(c) == 0 && c->W == 480, "a file that is not this one: the pictures made here stay"); pthread_mutex_lock(&gmu); cur = NULL; pthread_mutex_unlock(&gmu); st_free(c); }
  /* 5. a phone's file with fewer pictures than made here: kept as they are */
  st_clear(K); b = st_file(200, 320, 5, &L); sp_import(K, b, L); free(b);
  { Ctx *c = st_ctx(K, 200, 480, 10); pthread_mutex_lock(&gmu); cur = c; pthread_mutex_unlock(&gmu); sp_reload(K);
    ST(c->got == 10 && st_phone_pics(c) == 0, "fewer from the phone than made here: nothing dropped"); pthread_mutex_lock(&gmu); cur = NULL; pthread_mutex_unlock(&gmu); st_free(c); }
  /* 6. nothing made yet when it comes: the phone's set, at its size (the cast's usual case) */
  st_clear(K); b = st_file(200, 256, 120, &L); sp_import(K, b, L); free(b);
  { Ctx *c = st_ctx(K, 200, 480, 0); pthread_mutex_lock(&gmu); cur = c; pthread_mutex_unlock(&gmu); sp_reload(K);
    ST(c->got == 120 && c->W == 256, "nothing made yet: the phone's whole set at its size"); pthread_mutex_lock(&gmu); cur = NULL; pthread_mutex_unlock(&gmu); st_free(c); }
  /* 7. a bad file from a phone: refused, nothing kept */
  st_clear(K); { unsigned char bad[30] = "SBPVX"; ST(sp_import(K, bad, sizeof bad) == 0, "a bad file refused"); char f[1200]; ST(sp_cache_find(K, f, sizeof f) == 0, "and nothing kept for the film"); }
  /* 8. an older download's file (kept before the .ref notes): found by its name */
  st_clear(K); b = st_file(200, 320, 30, &L); sp_import(K, b, L); free(b); { char d[1100], rf[1200]; cache_dir(d, sizeof d); snprintf(rf, sizeof rf, "%s/k%08x.ref", d, key_hash(K)); unlink(rf); char f[1200]; ST(sp_cache_find(K, f, sizeof f) == 1, "an older file without a note: found by its name"); }
  st_clear(K);
  /* 9. the same-cut check (every quarter) and another release's pictures */
  st_cut_cases();
  fprintf(stderr, stFails ? "[sp-selftest] %d of %d checks FAILED\n" : "[sp-selftest] all ok (%d checks)\n", stFails ? stFails : stChecks, stChecks); return stFails == 0; }

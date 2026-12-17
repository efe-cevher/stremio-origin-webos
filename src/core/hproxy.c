#include "core/hproxy.h"
#include "core/net.h"
#include "core/sbdts.h"
#include "platform/plat.h"
#include "platform/mem.h"
#include <SDL2/SDL.h>
#include <dlfcn.h>
#include <time.h>
#include <sys/resource.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <pthread.h>
#include <unistd.h>
#include <math.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <netinet/tcp.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

/* the streams behind local addresses: a few at a time is plenty (the one playing, the next episode's) */
#define NENT 8
typedef struct { unsigned id; char url[4096], req[512], resp[256]; const HpTapOps *tap; void *tapUd; char fin[4096]; int own; } Ent; /* tap: the TV's own bytes looked at as they pass (hproxy_tap_url); fin: where its address led last (redirects), asked straight next time */
static Ent ents[NENT]; static int entAt; static unsigned nextId = 1;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static int paceN; static double paceLen, paceWall, paceRead; /* (under mu) */
void hls_conv_pace(int *made, double *len, double *wall, double *reading) { pthread_mutex_lock(&mu); *made = paceN; *len = paceLen; *wall = paceWall; *reading = paceRead; pthread_mutex_unlock(&mu); }
static int lsock = -1, port;

static int send_all(int fd, const void *p, size_t n) { const char *c = p; while (n) { ssize_t k = send(fd, c, n, MSG_NOSIGNAL); if (k <= 0) return 0; c += k; n -= (size_t)k; } return 1; }
/* one answer's head, kept until its end so it is sent once, for the last hop (redirects are followed here) */
typedef struct { int fd, head, sent, status, failed; char hdr[2048]; size_t hl; const Ent *e;
  int pl, sniff; char base[4096]; unsigned char *buf; size_t bl, bc; char pend[3072]; int pendN;
  int viaFin, retry; long long at; void *tapSt; unsigned tapId; } Conn; /* at: the file offset of the next byte to the TV; tapSt: its tap's state (NULL none) */
/* pl: an HLS playlist, kept whole to be rewritten; base: its address after redirects; sniff: its first bytes awaited
   (a playlist by its content though not by its address or type), its head (pend) held until they tell */
/* an address another one points to (a playlist's line, a redirect): absolute, from the root, or beside it */
static void url_resolve(const char *base, const char *ref, char *out, size_t cap) {
  if (strstr(ref, "://")) { snprintf(out, cap, "%s", ref); return; }
  const char *sch = strstr(base, "://"); if (!sch) { snprintf(out, cap, "%s", ref); return; }
  if (ref[0] == '/' && ref[1] == '/') { snprintf(out, cap, "%.*s%s", (int)(sch - base + 1), base, ref); return; }
  const char *host = sch + 3, *path = strchr(host, '/'); if (!path) path = host + strlen(host);
  if (ref[0] == '/') { snprintf(out, cap, "%.*s%s", (int)(path - base), base, ref); return; }
  const char *q = strpbrk(path, "?#"), *end = q ? q : path + strlen(path), *sl = end; while (sl > path && sl[-1] != '/') sl--;
  snprintf(out, cap, "%.*s%s", (int)(sl - base), base, ref);
}
static void pct_enc(const char *s, char *out, size_t cap) { size_t o = 0; static const char *H = "0123456789ABCDEF";
  for (; *s && o + 4 < cap; s++) { unsigned char c = (unsigned char)*s; if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || strchr("-_.~", c)) out[o++] = (char)c; else { out[o++] = '%'; out[o++] = H[c >> 4]; out[o++] = H[c & 15]; } } out[o] = 0; }
static void pct_dec(const char *s, char *out, size_t cap) { size_t o = 0; for (; *s && o + 1 < cap; s++) { if (*s == '%' && s[1] && s[2]) { char h[3] = { s[1], s[2], 0 }; out[o++] = (char)strtol(h, NULL, 16); s += 2; } else out[o++] = *s; } out[o] = 0; }
static int looks_playlist(const char *url) { const char *q = strpbrk(url, "?#"); size_t n = q ? (size_t)(q - url) : strlen(url); return (n > 5 && !strncasecmp(url + n - 5, ".m3u8", 5)) || (n > 4 && !strncasecmp(url + n - 4, ".m3u", 4)); }
/* the start of a playlist (after a byte order mark): 1 yes, 0 no, -1 too few bytes yet */
static int m3u_start(const unsigned char *b, size_t n) { size_t o = n >= 3 && b[0] == 0xEF && b[1] == 0xBB && b[2] == 0xBF ? 3 : 0;
  if (n - o < 7) return n && memcmp(b + o, "#EXTM3U", n - o) ? 0 : -1; return !memcmp(b + o, "#EXTM3U", 7); }
static int buf_add(Conn *c, const unsigned char *p, size_t n) {
  if (c->bl + n + 1 > c->bc) { size_t nc = (c->bl + n + 1) * 2; unsigned char *nb = realloc(c->buf, nc); if (!nb) return 0; c->buf = nb; c->bc = nc; }
  memcpy(c->buf + c->bl, p, n); c->bl += n; c->buf[c->bl] = 0; return 1; }
static void tap_feed(Conn *c, const unsigned char *p, size_t n) { if (!n) return;
  if (c->tapId) { pthread_mutex_lock(&mu); for (int i = 0; i < NENT; i++) if (ents[i].id == c->tapId && ents[i].tap) c->tapSt = ents[i].tap->open(ents[i].tapUd, c->at); pthread_mutex_unlock(&mu); c->tapId = 0; } /* (at its first byte, where the answer says it starts; a tap let go meanwhile is not opened) */
  if (c->tapSt) c->e->tap->feed(c->tapSt, p, (long)n); }
/* the held head and what came so far, sent as they are: not a playlist after all */
static int sniff_pass(Conn *c) { c->sniff = 0; int ok = send_all(c->fd, c->pend, (size_t)c->pendN) && (!c->bl || send_all(c->fd, c->buf, c->bl)); if (ok) tap_feed(c, c->buf, c->bl); c->bl = 0; if (!ok) c->failed = 1; return ok; }
static const char *const PASS[] = { "content-type:", "content-length:", "content-range:", "accept-ranges:", "last-modified:", "etag:", NULL };
static int overridden(const Ent *e, const char *line) { /* the addon's response headers win over the server's */
  const char *c = strchr(line, ':'); if (!c) return 0; size_t n = (size_t)(c - line);
  for (const char *p = e->resp; *p; ) { const char *nl = strchr(p, '\n'); const char *pc = strchr(p, ':'); if (pc && (!nl || pc < nl) && (size_t)(pc - p) == n && !strncasecmp(p, line, n)) return 1; if (!nl) break; p = nl + 1; }
  return 0;
}
static void on_hdr(const char *line, void *ud) {
  Conn *c = ud; if (c->sent) return;
  int code; if (sscanf(line, "HTTP/%*s %d", &code) == 1) { c->status = code; c->hl = 0; return; } /* a new hop */
  if (!strncasecmp(line, "location:", 9)) { char loc[4096], nb[4096]; const char *v = line + 9; while (*v == ' ') v++; snprintf(loc, sizeof loc, "%.*s", (int)strcspn(v, "\r\n"), v); url_resolve(c->base, loc, nb, sizeof nb); snprintf(c->base, sizeof c->base, "%s", nb); } /* where the playlist really is: its own lines are beside it */
  if (!strncasecmp(line, "content-range:", 14)) { long long a; if (sscanf(line + 14, " bytes %lld-", &a) == 1 && a >= 0) c->at = a; } /* (the TV's tap: where these bytes sit in the file) */
  if (line[0] == '\r' || line[0] == '\n') { if (c->status < 200 || (c->status >= 300 && c->status < 400)) return; /* the end of a redirect's head */
    if (c->viaFin && c->status >= 400) { c->retry = 1; c->sent = 1; c->failed = 1; return; } /* (the address it led to last no longer answers: asked again from the start, nothing sent yet) */
    if (c->status == 200) c->at = 0; /* (the whole file, whatever was asked) */
    if (c->status < 300 && !c->head && (c->pl || strcasestr(c->hdr, "mpegurl") || strcasestr(c->e->resp, "mpegurl"))) { c->pl = 1; c->sent = 1; return; } /* a playlist (by its address or its type): kept whole, rewritten, sent after */
    char head[3072]; int k = snprintf(head, sizeof head, "HTTP/1.1 %d %s\r\n%.*s", c->status, c->status < 300 ? "OK" : "Error", (int)c->hl, c->hdr);
    for (const char *p = c->e->resp; *p && k < (int)sizeof head - 4; ) { const char *nl = strchr(p, '\n'); size_t l = nl ? (size_t)(nl - p) : strlen(p); k += snprintf(head + k, sizeof head - k, "%.*s\r\n", (int)l, p); if (!nl) break; p = nl + 1; }
    k += snprintf(head + k, sizeof head - k, "Connection: close\r\n\r\n");
    k = k < (int)sizeof head ? k : (int)sizeof head - 1;
    if (c->status < 300 && !c->head) { memcpy(c->pend, head, (size_t)k); c->pendN = k; c->sniff = 1; c->sent = 1; return; } /* its first bytes decide */
    c->sent = 1; if (!send_all(c->fd, head, (size_t)k)) c->failed = 1; return; }
  for (int i = 0; PASS[i]; i++) if (!strncasecmp(line, PASS[i], strlen(PASS[i])) && !overridden(c->e, line)) { size_t l = strlen(line); if (c->hl + l < sizeof c->hdr) { memcpy(c->hdr + c->hl, line, l); c->hl += l; } }
}
static int on_body(const unsigned char *p, size_t n, void *ud) { Conn *c = ud; if (c->failed) return 0; if (!p) return 1; if (!c->sent) return 1;
  if (c->sniff) { if (!buf_add(c, p, n)) { c->failed = 1; return 0; } int m = m3u_start(c->buf, c->bl); if (m < 0) return 1;
    if (m) { c->sniff = 0; c->pl = 1; return 1; } return sniff_pass(c); } /* a playlist by its first line: kept whole as one */
  if (c->pl) { if (c->bl + n > 8u << 20) { c->failed = 1; return 0; } /* (a playlist is a few KB; 8 MB is not one) */
    if (!buf_add(c, p, n)) { c->failed = 1; return 0; } return 1; }
  if (!send_all(c->fd, p, n)) { c->failed = 1; return 0; } tap_feed(c, p, n); return 1; }
/* an HLS playlist through here: every address in it (variants, segments, keys, init sections, audio and subtitle
   renditions) made one of ours, so each is fetched with the stream's headers too. Before, the playlist came through
   with them and everything it named went straight to its server without: a stream whose server checks them played
   for some channels and not others */
static void send_playlist(Conn *c, unsigned id) {
  size_t cap = c->bl * 3 + 65536, o = 0; char *out = malloc(cap); if (!out) return;
  char abs[4096], enc[12300];
  #define PUT(s, n) do { size_t _n = (n); if (o + _n < cap) { memcpy(out + o, (s), _n); o += _n; } } while (0)
  #define OURS(u) do { url_resolve(c->base, (u), abs, sizeof abs); pct_enc(abs, enc, sizeof enc); char _p[64]; int _k = snprintf(_p, sizeof _p, "http://127.0.0.1:%d/s/%u/u/", port, id); PUT(_p, (size_t)_k); PUT(enc, strlen(enc)); } while (0)
  for (char *ln = (char *)c->buf; ln && *ln; ) {
    char *nl = strchr(ln, '\n'); size_t L = nl ? (size_t)(nl - ln) : strlen(ln); size_t T = L; if (T && ln[T - 1] == '\r') T--;
    char save = ln[T]; ln[T] = 0;
    if (T && ln[0] != '#') OURS(ln); /* a variant or a segment */
    else { char *u = strstr(ln, "URI=\""); /* a key, an init section, a rendition */
      if (u) { u += 5; char *q = strchr(u, '"'); if (q) { *q = 0; PUT(ln, (size_t)(u - ln)); OURS(u); *q = '"'; PUT(q, strlen(q)); } else PUT(ln, T); }
      else PUT(ln, T); }
    ln[T] = save; PUT("\n", 1); ln = nl ? nl + 1 : NULL; }
  #undef OURS
  #undef PUT
  char head[256]; int k = snprintf(head, sizeof head, "HTTP/1.1 200 OK\r\nContent-Type: application/vnd.apple.mpegurl\r\nContent-Length: %zu\r\nCache-Control: no-cache\r\nConnection: close\r\n\r\n", o);
  if (send_all(c->fd, head, (size_t)k)) send_all(c->fd, out, o); free(out);
}
/* ---- a file's sound converted for the TV: a local HLS stream ----
   One conversion at a time (the film playing). Its reading goes through one kept-alive range connection with a ring of
   the last 4 to 16 MiB read (the demuxer steps back a little now and then; 16 where the TV has memory to spare); the library itself is loaded on the first
   conversion only. The playlist is the file's keyframes grouped into segments; each segment is made when the TV asks
   for it, on that request's own thread, and written through as it is made. A request arriving while another runs
   stops it (the TV moved on), then takes its place. */
/* ---- a file's sound converted for the TV: a local HLS stream ----
   One conversion at a time (the film playing). Its reading runs asynchronously in a continuous stream (falling back
   to pipelined parallel range lanes when a single connection is slower than the film), feeding a 4 to 48 MiB ring; the
   library itself is loaded on the first conversion only. Segments target 2 s and the next segment (N+1) is pre-muxed
   in the background while the TV plays N. */
#define RING (4 << 20)   /* the ring with little memory free (as before) */
#define RING_BIG (48 << 20)
#define WANT_MIN (2 << 20)
#define WANT_MAX (8 << 20)
static int start(void);
static double mono_s(void);
#define LANES 3
#define LANE_BELOW (2 << 20) /* floor below which multi-lane engages; also triggers below 1.5x film bitrate */
typedef struct {
  char url[4096]; NetRange *net; long long size; unsigned char *ring; long long start; int len;
  volatile int *stop; volatile int *dead; int contig, cap; double rate, filmBps;
  NetRange *lane[LANES]; int lanesSaid;
  pthread_mutex_t rmu; pthread_cond_t rdata, rspace;
  long long readPos, stPos, stGot; double stT0, stLastT, stRate;
  int streamReady, stOn, stStop, stEof, stErr, stNoRange, stHdrOk, stStatus, useMulti;
  long long stCrStart, stTotal; pthread_t stThr;
} Reader;
static int ring_put(Reader *r, long long at, const unsigned char *b, int n) { /* appends at = start + len */
  for (int i = 0; i < n; ) { int o = (int)((at + i) % r->cap), k = n - i < r->cap - o ? n - i : r->cap - o; memcpy(r->ring + o, b + i, k); i += k; }
  r->len += n; if (r->len > r->cap) { r->start += r->len - r->cap; r->len = r->cap; } return n;
}
typedef struct { NetRange *net; const char *url; long long at; int want; unsigned char *b; long g; long long total; int e, st; } LaneJob;
static void *lane_run(void *x) { LaneJob *j = x; j->e = net_range_get(j->net, j->url, j->at, j->want, &j->b, &j->g, &j->total, &j->st, 15000); return NULL; }
static int rd_is_dead(Reader *r) { return r->stStop || (r->dead && *r->dead); }
static void rd_wake_time(struct timespec *ts, int ms) {
  clock_gettime(CLOCK_REALTIME, ts); ts->tv_nsec += (long)ms * 1000000L;
  while (ts->tv_nsec >= 1000000000L) { ts->tv_sec++; ts->tv_nsec -= 1000000000L; }
}
static void rd_trim_behind(Reader *r) { /* under rmu: free space behind readPos beyond keepBehind */
  long long keep = r->cap / 8; if (keep > (2 << 20)) keep = 2 << 20;
  long long floorPos = r->readPos - keep;
  if (r->start < floorPos) {
    long long drop = floorPos - r->start; if (drop > r->len) drop = r->len;
    r->start += drop; r->len -= (int)drop;
  }
}
static void rd_on_hdr(const char *line, void *ud) {
  Reader *r = ud; int code;
  if (sscanf(line, "HTTP/%*s %d", &code) == 1) { r->stStatus = code; r->stCrStart = -1; r->stHdrOk = 0; return; }
  if (r->stStatus >= 300 && r->stStatus < 400) return;
  if (!strncasecmp(line, "content-range:", 14)) {
    long long a = -1, b = -1, t = -1; char star[4];
    if (sscanf(line + 14, " bytes %lld-%lld/%lld", &a, &b, &t) == 3) { r->stCrStart = a; if (t > 0) r->stTotal = t; }
    else if (sscanf(line + 14, " bytes %lld-%lld/%1s", &a, &b, star) == 3) r->stCrStart = a;
  } else if (!strncasecmp(line, "content-length:", 15) && r->stStatus == 200) {
    long long cl = atoll(line + 15); if (cl > 0) r->stTotal = cl;
  } else if (line[0] == '\r' || line[0] == '\n') {
    if (r->stStatus == 200 && r->stPos > 0) { r->stNoRange = 1; return; }
    if (r->stStatus == 206 && r->stCrStart >= 0 && r->stCrStart != r->stPos) { r->stNoRange = 1; return; }
    if (r->stStatus == 200 || r->stStatus == 206) {
      r->stHdrOk = 1;
      if (r->stTotal > 0) { pthread_mutex_lock(&r->rmu); r->size = r->stTotal; pthread_mutex_unlock(&r->rmu); }
    }
  }
}
static int rd_on_body(const unsigned char *p, size_t n, void *ud) {
  Reader *r = ud;
  pthread_mutex_lock(&r->rmu);
  if (rd_is_dead(r) || r->stNoRange) { pthread_mutex_unlock(&r->rmu); return 0; }
  if (!p || !n) { pthread_mutex_unlock(&r->rmu); return 1; }
  if (r->stStatus >= 300 && r->stStatus < 400) { pthread_mutex_unlock(&r->rmu); return 1; }
  if (!r->stHdrOk) { pthread_mutex_unlock(&r->rmu); return 0; }
  int blocked = 0;
  while (n > 0) {
    if (rd_is_dead(r)) { pthread_mutex_unlock(&r->rmu); return 0; }
    rd_trim_behind(r);
    int avail = r->cap - r->len;
    if (avail <= 0) {
      blocked = 1;
      struct timespec ts; rd_wake_time(&ts, 100);
      pthread_cond_timedwait(&r->rspace, &r->rmu, &ts);
      continue;
    }
    int take = (int)(n < (size_t)avail ? n : (size_t)avail);
    ring_put(r, r->start + r->len, p, take);
    r->stPos += take; r->stGot += take; p += take; n -= (size_t)take;
    pthread_cond_broadcast(&r->rdata);
  }
  double now = mono_s();
  if (blocked || r->stT0 == 0) { r->stT0 = now; r->stLastT = now; r->stGot = 0; }
  else if (now - r->stT0 >= 1.0 && now - r->stLastT >= 0.5) {
    double dt = now - r->stT0;
    double inst = (double)r->stGot / dt;
    r->stRate = r->stRate > 0 ? (r->stRate * 0.6 + inst * 0.4) : inst;
    r->rate = r->stRate;
    r->stLastT = now;
    static int oneLane = -1; if (oneLane < 0) oneLane = getenv("SB_DTS_ONE_LANE") != NULL;
    double wantBps = fmax((double)LANE_BELOW, r->filmBps * 1.15);
    if (!oneLane && strncmp(r->url, "http://127.0.0.1", 16) != 0 && dt >= 4.0 && r->stRate > 0 && r->stRate < wantBps) {
      fprintf(stderr, "[dts] steady stream %.1f Mbit/s < %.1f Mbit/s over %.1fs: switching to %d lanes\n",
              r->stRate * 8.0 / 1e6, wantBps * 8.0 / 1e6, dt, LANES);
      r->useMulti = 1;
      pthread_mutex_unlock(&r->rmu);
      return 0;
    }
  }
  pthread_mutex_unlock(&r->rmu);
  return 1;
}
static void *rd_stream_thr(void *x) {
  Reader *r = x;
  char eff[4096]; int useEff = net_led_copy(r->url, eff, sizeof eff);
  int tries = 0;
  for (;;) {
    pthread_mutex_lock(&r->rmu);
    if (rd_is_dead(r) || (r->size > 0 && r->stPos >= r->size)) {
      if (r->size > 0 && r->stPos >= r->size) r->stEof = 1;
      pthread_cond_broadcast(&r->rdata); pthread_mutex_unlock(&r->rmu); break;
    }
    int multi = r->useMulti; long long at = r->stPos; double rateHint = r->stRate > 0 ? r->stRate : r->rate;
    pthread_mutex_unlock(&r->rmu);
    if (!multi) {
      char hdr[96]; snprintf(hdr, sizeof hdr, "Range: bytes=%lld-\n", at);
      r->stStatus = 0; r->stCrStart = -1; r->stTotal = -1; r->stHdrOk = 0; r->stNoRange = 0;
      r->stT0 = 0; r->stLastT = 0; r->stGot = 0;
      long long before = at;
      int st = net_pipe_sync(useEff ? eff : r->url, hdr, 0, rd_on_hdr, rd_on_body, r, 30);
      pthread_mutex_lock(&r->rmu);
      if (rd_is_dead(r)) { pthread_cond_broadcast(&r->rdata); pthread_mutex_unlock(&r->rmu); break; }
      if (r->useMulti) { pthread_mutex_unlock(&r->rmu); continue; }
      if (r->stNoRange) { r->useMulti = 1; pthread_mutex_unlock(&r->rmu); continue; }
      if (useEff && (st >= 400 || st == 0)) { useEff = 0; pthread_mutex_unlock(&r->rmu); continue; }
      if (r->size > 0 && r->stPos >= r->size) { r->stEof = 1; pthread_cond_broadcast(&r->rdata); pthread_mutex_unlock(&r->rmu); break; }
      if (r->stPos == before && st >= 200 && st < 300 && r->size <= 0) { r->stEof = 1; pthread_cond_broadcast(&r->rdata); pthread_mutex_unlock(&r->rmu); break; }
      if (r->stPos > before) tries = 0; else tries++;
      if (tries >= 4) { r->stErr = 1; pthread_cond_broadcast(&r->rdata); pthread_mutex_unlock(&r->rmu); break; }
      pthread_mutex_unlock(&r->rmu);
      SDL_Delay(250u << (tries > 0 ? tries - 1 : 0));
      continue;
    }
    /* Pipelined multi-lane range mode */
    int per = (int)fmin(fmax((double)(2 << 20), rateHint * 3.0), (double)(8 << 20));
    if (per > r->cap / 4) per = r->cap / 4;
    if (per < (512 << 10)) per = 512 << 10;
    pthread_mutex_lock(&r->rmu);
    while (!rd_is_dead(r)) {
      rd_trim_behind(r);
      if (r->cap - r->len >= per) break;
      struct timespec ts; rd_wake_time(&ts, 100);
      pthread_cond_timedwait(&r->rspace, &r->rmu, &ts);
    }
    if (rd_is_dead(r)) { pthread_cond_broadcast(&r->rdata); pthread_mutex_unlock(&r->rmu); break; }
    int freeBytes = r->cap - r->len;
    at = r->stPos;
    long long fsz = r->size;
    pthread_mutex_unlock(&r->rmu);
    int nlanes = freeBytes / per; if (nlanes > LANES) nlanes = LANES; if (nlanes < 1) nlanes = 1;
    LaneJob J[LANES]; pthread_t th[LANES]; int up[LANES] = { 0 }; memset(J, 0, sizeof J);
    for (int k = 0; k < nlanes; k++) {
      if (!r->lane[k]) r->lane[k] = net_range_new();
      J[k].net = r->lane[k]; J[k].url = r->url; J[k].at = at + (long long)k * per; J[k].want = per;
      if (fsz > 0 && J[k].at >= fsz) { J[k].net = NULL; continue; }
      if (k && J[k].net) up[k] = !pthread_create(&th[k], NULL, lane_run, &J[k]);
    }
    double t0 = mono_s();
    int any = 0, stopped = 0; long long want = at;
    for (int k = 0; k < nlanes; k++) {
      if (k == 0) {
        if (J[0].net) lane_run(&J[0]);
        double dt = mono_s() - t0;
        pthread_mutex_lock(&r->rmu);
        if (J[0].g > 0 && dt > 0.05) { r->stRate = (double)J[0].g / dt; r->rate = r->stRate; }
      } else {
        if (up[k]) pthread_join(th[k], NULL); else if (J[k].net && !stopped) lane_run(&J[k]);
        pthread_mutex_lock(&r->rmu);
      }
      if (J[k].total > 0) r->size = J[k].total;
      if (!stopped && J[k].g > 0 && J[k].at == want && !rd_is_dead(r)) {
        rd_trim_behind(r);
        int avail = r->cap - r->len;
        int put = (int)(J[k].g < avail ? J[k].g : avail);
        if (put > 0) { ring_put(r, want, J[k].b, put); want += put; r->stPos = want; any = 1; }
        if (put < J[k].g) stopped = 1;
        if (r->size > 0 && r->stPos >= r->size) r->stEof = 1;
        pthread_cond_broadcast(&r->rdata);
      } else stopped = 1;
      pthread_mutex_unlock(&r->rmu);
      free(J[k].b); J[k].b = NULL;
    }
    pthread_mutex_lock(&r->rmu);
    if (any) {
      tries = 0;
      if (!r->lanesSaid) { r->lanesSaid = 1; fprintf(stderr, "[dts] one connection brings %.1f Mbit/s: reading on %d at once\n", r->rate * 8 / 1e6, LANES); }
      if (r->size > 0 && r->stPos >= r->size) r->stEof = 1;
      pthread_cond_broadcast(&r->rdata);
    } else if (r->size > 0 && at >= r->size) {
      r->stEof = 1; pthread_cond_broadcast(&r->rdata);
    } else if (!rd_is_dead(r)) {
      tries++;
      if (tries >= 4) { r->stErr = 1; pthread_cond_broadcast(&r->rdata); pthread_mutex_unlock(&r->rmu); break; }
      pthread_mutex_unlock(&r->rmu);
      SDL_Delay(250u << (tries - 1));
      continue;
    }
    pthread_mutex_unlock(&r->rmu);
  }
  return NULL;
}
static void rd_stream_stop(Reader *r) {
  pthread_mutex_lock(&r->rmu);
  int on = r->stOn;
  if (on) { r->stStop = 1; pthread_cond_broadcast(&r->rspace); pthread_cond_broadcast(&r->rdata); }
  pthread_mutex_unlock(&r->rmu);
  if (on) { pthread_join(r->stThr, NULL); pthread_mutex_lock(&r->rmu); r->stOn = 0; r->stStop = 0; pthread_mutex_unlock(&r->rmu); }
}
static void rd_stream_start(Reader *r, long long at) {
  pthread_mutex_lock(&r->rmu);
  r->stPos = at; r->stStop = 0; r->stEof = 0; r->stErr = 0; r->stNoRange = 0;
  r->stOn = !pthread_create(&r->stThr, NULL, rd_stream_thr, r);
  pthread_mutex_unlock(&r->rmu);
}
static int rd_read(void *ud, long long pos, unsigned char *buf, int n) {
  Reader *r = ud;
  pthread_mutex_lock(&r->rmu);
  if (r->size > 0 && pos >= r->size) { pthread_mutex_unlock(&r->rmu); return 0; }
  r->readPos = pos;
  if (pos >= r->start && pos < r->start + r->len) {
    int k = (int)(r->start + r->len - pos); if (k > n) k = n;
    for (int i = 0; i < k; ) { int o = (int)((pos + i) % r->cap), m = k - i < r->cap - o ? k - i : r->cap - o; memcpy(buf + i, r->ring + o, m); i += m; }
    pthread_cond_signal(&r->rspace);
    pthread_mutex_unlock(&r->rmu);
    return k;
  }
  if (r->streamReady) {
    long long end = r->start + r->len;
    int nearAhead = r->stOn && pos >= end && pos - end < (2 << 20);
    if (!nearAhead) {
      pthread_mutex_unlock(&r->rmu);
      rd_stream_stop(r);
      pthread_mutex_lock(&r->rmu);
      r->start = pos; r->len = 0;
      pthread_mutex_unlock(&r->rmu);
      rd_stream_start(r, pos);
      pthread_mutex_lock(&r->rmu);
    }
    while (!(pos >= r->start && pos < r->start + r->len)) {
      if ((r->stop && *r->stop) || (r->dead && *r->dead)) { pthread_mutex_unlock(&r->rmu); return -1; }
      if (r->size > 0 && pos >= r->size) { pthread_mutex_unlock(&r->rmu); return 0; }
      if (r->stErr) { pthread_mutex_unlock(&r->rmu); return -1; }
      if (r->stEof && pos >= r->start + r->len) { pthread_mutex_unlock(&r->rmu); return 0; }
      if (!r->stOn) { pthread_mutex_unlock(&r->rmu); return -1; }
      struct timespec ts; rd_wake_time(&ts, 100);
      pthread_cond_timedwait(&r->rdata, &r->rmu, &ts);
    }
    int k = (int)(r->start + r->len - pos); if (k > n) k = n;
    for (int i = 0; i < k; ) { int o = (int)((pos + i) % r->cap), m = k - i < r->cap - o ? k - i : r->cap - o; memcpy(buf + i, r->ring + o, m); i += m; }
    pthread_cond_signal(&r->rspace);
    pthread_mutex_unlock(&r->rmu);
    return k;
  }
  /* Open/probe phase before streamReady: direct small Range reads */
  long long end = r->start + r->len, at = pos;
  if (r->len && pos >= end && pos - end < (1 << 20)) at = end; else { r->start = pos; r->len = 0; }
  int want = 512 << 10;
  pthread_mutex_unlock(&r->rmu);
  for (int tries = 0;; tries++) {
    if ((r->stop && *r->stop) || (r->dead && *r->dead)) return -1;
    unsigned char *b = NULL; long g = 0; long long total = -1; int st = 0;
    int e = net_range_get(r->net, r->url, at, want, &b, &g, &total, &st, 15000);
    if (total > 0) { pthread_mutex_lock(&r->rmu); r->size = total; pthread_mutex_unlock(&r->rmu); }
    if (g > 0) {
      pthread_mutex_lock(&r->rmu); ring_put(r, at, b, (int)g); pthread_mutex_unlock(&r->rmu);
      free(b); break;
    }
    free(b);
    if (e == NR_OK || (r->size > 0 && at >= r->size)) return 0;
    if ((e != NR_NET && e != NR_TIMEOUT && e != NR_BUSY) || tries >= 3) { fprintf(stderr, "[dts] read at %lld failed (%d, HTTP %d)\n", at, e, st); return -1; }
    SDL_Delay(500u << tries);
  }
  pthread_mutex_lock(&r->rmu);
  if (!(pos >= r->start && pos < r->start + r->len)) { pthread_mutex_unlock(&r->rmu); return -1; }
  int k = (int)(r->start + r->len - pos); if (k > n) k = n;
  for (int i = 0; i < k; ) { int o = (int)((pos + i) % r->cap), m = k - i < r->cap - o ? k - i : r->cap - o; memcpy(buf + i, r->ring + o, m); i += m; }
  pthread_mutex_unlock(&r->rmu);
  return k;
}
static const sbd_api *D; static int dTried;
static int dts_load(void) { /* the converter library, beside the app */
  if (D) return 1; if (dTried) return 0; dTried = 1;
  char *base = SDL_GetBasePath(), p[1200];
#ifdef __APPLE__
  snprintf(p, sizeof p, "%slibsbdts.dylib", base ? base : "");
#else
  snprintf(p, sizeof p, "%slibsbdts.so", base ? base : "");
#endif
  SDL_free(base);
  void *h = dlopen(p, RTLD_NOW | RTLD_LOCAL); if (!h) { fprintf(stderr, "[dts] no converter library: %s\n", dlerror()); return 0; }
  const sbd_api *(*get)(void) = (const sbd_api *(*)(void))dlsym(h, "sbd_get");
  if (!get || !get() || get()->api() != SBD_API_VERSION) { fprintf(stderr, "[dts] the converter library does not match\n"); return 0; }
  D = get(); fprintf(stderr, "[dts] converter %s\n", D->version()); return 1;
}
int hls_conv_available(void) {
  if (D) return 1; char *base = SDL_GetBasePath(), p[1200];
#ifdef __APPLE__
  snprintf(p, sizeof p, "%slibsbdts.dylib", base ? base : "");
#else
  snprintf(p, sizeof p, "%slibsbdts.so", base ? base : "");
#endif
  SDL_free(base); return access(p, R_OK) == 0;
}
static double mono_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static int rss_mb(void) {
#ifdef __APPLE__
  struct rusage u; getrusage(RUSAGE_SELF, &u); return (int)(u.ru_maxrss >> 20); /* (the peak, on the Mac) */
#else
  FILE *f = fopen("/proc/self/statm", "r"); long a = 0, b = 0; if (f) { if (fscanf(f, "%ld %ld", &a, &b) != 2) b = 0; fclose(f); } return (int)(b * (sysconf(_SC_PAGESIZE) / 1024) / 1024);
#endif
}
typedef struct Conv {
  unsigned id; int ord, flags, state, refs, running; volatile int stop, dead; char err[160];
  Reader rd; SbdSrc *src; sbd_info info; pthread_mutex_t runMu; double t0;
  size_t cacheCap; pthread_mutex_t segMu; pthread_cond_t segCv;
  int preWant, preSeg, preDone, preThreadOn; volatile int preStop;
  unsigned char *preBuf; size_t preLen, preAlloc; pthread_t preThr;
} Conv;
static Conv *conv; static unsigned convN; /* the current one, under mu */
static void conv_unref(Conv *c) { /* the last holder frees it (the run in progress, the opening thread, the current slot) */
  pthread_mutex_lock(&mu); int last = --c->refs == 0; pthread_mutex_unlock(&mu); if (!last) return;
  pthread_mutex_lock(&c->segMu); c->preStop = 1; c->preWant = -1; pthread_cond_broadcast(&c->segCv); pthread_mutex_unlock(&c->segMu);
  if (c->preThreadOn) { pthread_join(c->preThr, NULL); c->preThreadOn = 0; }
  rd_stream_stop(&c->rd);
  if (c->src) D->close(c->src);
  for (int k = 0; k < LANES; k++) net_range_free(c->rd.lane[k]);
  net_range_free(c->rd.net);
  free(c->rd.ring); free(c->preBuf);
  pthread_cond_destroy(&c->rd.rdata); pthread_cond_destroy(&c->rd.rspace); pthread_mutex_destroy(&c->rd.rmu);
  pthread_cond_destroy(&c->segCv); pthread_mutex_destroy(&c->segMu);
  pthread_mutex_destroy(&c->runMu); free(c);
}
static Conv *conv_get(unsigned id) { pthread_mutex_lock(&mu); Conv *c = conv && conv->id == id ? conv : NULL; if (c) c->refs++; pthread_mutex_unlock(&mu); return c; }
static int pre_write(void *ud, const unsigned char *p, int n) {
  Conv *c = ud; if (n <= 0) return 0;
  pthread_mutex_lock(&c->segMu);
  if (c->dead || c->preStop || c->preLen + (size_t)n > c->cacheCap) { pthread_mutex_unlock(&c->segMu); return -1; }
  if (c->preLen + (size_t)n > c->preAlloc) {
    size_t nc = c->preAlloc ? c->preAlloc * 2 : (512u << 10);
    while (nc < c->preLen + (size_t)n) nc *= 2;
    if (nc > c->cacheCap) nc = c->cacheCap;
    unsigned char *nb = realloc(c->preBuf, nc);
    if (!nb) { pthread_mutex_unlock(&c->segMu); return -1; }
    c->preBuf = nb; c->preAlloc = nc;
  }
  memcpy(c->preBuf + c->preLen, p, (size_t)n); c->preLen += (size_t)n;
  pthread_cond_broadcast(&c->segCv);
  pthread_mutex_unlock(&c->segMu);
  return n;
}
static void *conv_pregen(void *a) {
  Conv *c = a;
  for (;;) {
    pthread_mutex_lock(&c->segMu);
    while (!c->dead && c->preWant < 0) pthread_cond_wait(&c->segCv, &c->segMu);
    if (c->dead) { pthread_mutex_unlock(&c->segMu); break; }
    int seg = c->preWant;
    pthread_mutex_unlock(&c->segMu);
    pthread_mutex_lock(&c->runMu);
    pthread_mutex_lock(&c->segMu);
    if (c->dead || c->preWant != seg) { pthread_mutex_unlock(&c->segMu); pthread_mutex_unlock(&c->runMu); continue; }
    c->preSeg = seg; c->preLen = 0; c->preDone = 0; c->preStop = 0;
    pthread_mutex_unlock(&c->segMu);
    sbd_stats st; char err[160] = ""; c->rd.stop = &c->preStop;
    int r = D->run(c->src, seg, 0, pre_write, c, &c->preStop, &st, err, sizeof err);
    c->rd.stop = &c->dead;
    if (r == 0) { pthread_mutex_lock(&mu); paceN++; paceLen += D->seg_dur(c->src, seg); paceWall += st.wall; paceRead += st.readWait; pthread_mutex_unlock(&mu); }
    fprintf(stderr, "[dts] pregen segment %d: %.1f-%.1f s, %s, %.0f KB, cpu %.0f ms, wall %.0f ms (reading %.0f), %d MB\n",
            seg, D->seg_start(c->src, seg), D->seg_start(c->src, seg) + D->seg_dur(c->src, seg),
            r == 0 ? "done" : r == -2 ? "stopped" : err, st.bytes / 1024.0, st.cpu * 1000, st.wall * 1000, st.readWait * 1000, rss_mb());
    pthread_mutex_lock(&c->segMu);
    if (r == 0) { c->preDone = 1; }
    else { c->preDone = -1; free(c->preBuf); c->preBuf = NULL; c->preLen = c->preAlloc = 0; c->preSeg = -1; }
    if (c->preWant == seg) c->preWant = -1;
    pthread_cond_broadcast(&c->segCv);
    pthread_mutex_unlock(&c->segMu);
    pthread_mutex_unlock(&c->runMu);
  }
  return NULL;
}
static void *conv_open(void *a) {
  Conv *c = a; char err[160] = ""; SbdSrc *s = NULL;
  c->rd.net = net_range_new(); c->rd.stop = &c->dead; c->rd.dead = &c->dead;
  int fr = plat_mem_free_mb();
  { const char *rmb = getenv("SB_DTS_RING_MB"); int m = rmb ? atoi(rmb) : 0;
    if (m >= 1 && m <= 128) c->rd.cap = m << 20;
    else c->rd.cap = fr >= 450 ? RING_BIG : fr >= 280 ? (32 << 20) : fr >= 160 ? (16 << 20) : RING;
    c->rd.ring = malloc((size_t)c->rd.cap); if (!c->rd.ring && c->rd.cap > RING) { c->rd.cap = RING; c->rd.ring = malloc(RING); }
    fprintf(stderr, "[dts] reading through a ring of %d MiB (TV free %d MB)\n", c->rd.cap >> 20, fr); }
  double segS = 2.0; { const char *se = getenv("SB_DTS_SEG_S"); if (se && *se) { double v = atof(se); if (v >= 1.0 && v <= 10.0) segS = v; } }
  if (!c->rd.net || !c->rd.ring) snprintf(err, sizeof err, "out of memory");
  else if (!dts_load()) snprintf(err, sizeof err, "no converter library");
  else { unsigned char b1; if (rd_read(&c->rd, 0, &b1, 1) < 1) snprintf(err, sizeof err, "the file can't be read");
    else s = D->open(rd_read, &c->rd, c->rd.size, c->ord, c->flags, segS, &c->dead, err, sizeof err); }
  if (s) {
    c->info = *D->info(s);
    pthread_mutex_lock(&c->rd.rmu);
    c->rd.streamReady = 1;
    c->rd.filmBps = (c->info.dur > 0 && c->rd.size > 0) ? (double)c->rd.size / c->info.dur : 0;
    pthread_mutex_unlock(&c->rd.rmu);
    const char *ce = getenv("SB_DTS_CACHE");
    if (!ce || strcmp(ce, "0")) c->cacheCap = fr >= 450 ? (96u << 20) : fr >= 280 ? (64u << 20) : fr >= 160 ? (32u << 20) : 0;
    if (c->info.indexed && c->cacheCap > 0) c->preThreadOn = !pthread_create(&c->preThr, NULL, conv_pregen, c);
  }
  pthread_mutex_lock(&mu);
  if (s) { c->src = s; c->state = 1; } else { c->state = -1; snprintf(c->err, sizeof c->err, "%s", err[0] ? err : "failed"); }
  pthread_mutex_unlock(&mu);
  if (s) fprintf(stderr, "[dts] path: converted, %s (%s %dx%d, %d %s), %d segments of %.0f s, opened in %.1f s, %d MB\n", c->info.path, c->info.vcodec, c->info.width, c->info.height,
                 c->info.inCh, c->info.acodec, c->info.nseg, c->info.dur, mono_s() - c->t0, rss_mb());
  else fprintf(stderr, "[dts] the converter can't take this file: %s\n", c->err);
  conv_unref(c); return NULL;
}
void hls_conv_start(const char *url, int audioOrd, int flags) {
  hls_conv_stop();
  pthread_mutex_lock(&mu); paceN = 0; paceLen = paceWall = paceRead = 0; pthread_mutex_unlock(&mu);
  Conv *c = calloc(1, sizeof *c); if (!c) return;
  snprintf(c->rd.url, sizeof c->rd.url, "%s", url); c->rd.size = -1; c->running = -100; c->ord = audioOrd; c->flags = (flags & HC_NOINDEX ? SBD_NOINDEX : 0) | (flags & HC_DV81 ? SBD_DV81 : 0) | (flags & HC_COPYAUDIO ? SBD_COPYAUDIO : 0); c->refs = 2; c->t0 = mono_s();
  c->preWant = -1; c->preSeg = -1;
  pthread_mutex_init(&c->runMu, NULL);
  pthread_mutex_init(&c->segMu, NULL); pthread_cond_init(&c->segCv, NULL);
  pthread_mutex_init(&c->rd.rmu, NULL); pthread_cond_init(&c->rd.rdata, NULL); pthread_cond_init(&c->rd.rspace, NULL);
  if (!start()) { c->state = -1; snprintf(c->err, sizeof c->err, "no local server"); }
  pthread_mutex_lock(&mu); c->id = ++convN; conv = c; pthread_mutex_unlock(&mu);
  if (c->state < 0) { conv_unref(c); return; }
  pthread_t t; if (pthread_create(&t, NULL, conv_open, c)) { c->state = -1; snprintf(c->err, sizeof c->err, "thread"); conv_unref(c); return; } pthread_detach(t);
}
int hls_conv_poll(char *url, size_t cap, char *why, size_t whyCap, HlsConvInfo *info) {
  pthread_mutex_lock(&mu); Conv *c = conv; int st = c ? c->state : -1;
  if (c && st > 0) { if (c->info.indexed) snprintf(url, cap, "http://127.0.0.1:%d/h/%u/index.m3u8", port, c->id); else snprintf(url, cap, "http://127.0.0.1:%d/h/%u/all.ts", port, c->id);
    if (info) { memset(info, 0, sizeof *info); info->indexed = c->info.indexed; info->dur = c->info.dur; info->outCh = c->info.outCh; info->dvIn = c->info.dvIn; info->dvOut = c->info.dvOut;
      snprintf(info->vcodec, sizeof info->vcodec, "%s", c->info.vcodec); snprintf(info->path, sizeof info->path, "%s", c->info.path); } }
  if (st < 0 && why) snprintf(why, whyCap, "%s", c ? c->err : "none");
  pthread_mutex_unlock(&mu); return st;
}
void hls_conv_stop(void) {
  pthread_mutex_lock(&mu); Conv *c = conv; conv = NULL;
  if (c) { c->dead = 1; c->stop = 1; }
  pthread_mutex_unlock(&mu);
  if (c) {
    pthread_mutex_lock(&c->segMu); c->preStop = 1; c->preWant = -1; pthread_cond_broadcast(&c->segCv); pthread_mutex_unlock(&c->segMu);
    pthread_mutex_lock(&c->rd.rmu); c->rd.stStop = 1; pthread_cond_broadcast(&c->rd.rspace); pthread_cond_broadcast(&c->rd.rdata); pthread_mutex_unlock(&c->rd.rmu);
    fprintf(stderr, "[dts] conversion ended (%d MB)\n", rss_mb()); conv_unref(c);
  }
}
static int fd_write(void *ud, const unsigned char *p, int n) {
  int fd = *(int *)ud; if (n <= 0) return 0;
  char h[16]; int hl = snprintf(h, sizeof h, "%x\r\n", n);
  struct iovec iov[3] = { { h, (size_t)hl }, { (void *)p, (size_t)n }, { (void *)"\r\n", 2 } };
  int idx = 0;
  while (idx < 3) {
    struct msghdr msg; memset(&msg, 0, sizeof msg);
    msg.msg_iov = iov + idx; msg.msg_iovlen = (size_t)(3 - idx);
    ssize_t k = sendmsg(fd, &msg, MSG_NOSIGNAL);
    if (k <= 0) return -1;
    size_t rem = (size_t)k;
    while (idx < 3 && rem >= iov[idx].iov_len) { rem -= iov[idx].iov_len; idx++; }
    if (idx < 3 && rem > 0) { iov[idx].iov_base = (char *)iov[idx].iov_base + rem; iov[idx].iov_len -= rem; }
  }
  return n;
}
static void conv_serve(int fd, unsigned id, const char *path, int head) {
  Conv *c = conv_get(id); int seg = -1; double from = 0; const char *nm = strchr(path + 3, '/');
  if (!c || c->state <= 0 || !nm) { const char *b = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"; send_all(fd, b, strlen(b)); if (c) conv_unref(c); return; }
  nm++;
  if (!strncmp(nm, "index.m3u8", 10)) { /* the keyframe index as a VOD playlist */
    int n = c->info.nseg; size_t cap = 256 + (size_t)n * 40; char *pl = malloc(cap); size_t k = 0; double mx = 1;
    for (int i = 0; i < n; i++) { double d = D->seg_dur(c->src, i); if (d > mx) mx = d; }
    k += snprintf(pl + k, cap - k, "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:%d\n#EXT-X-MEDIA-SEQUENCE:0\n#EXT-X-PLAYLIST-TYPE:VOD\n", (int)ceil(mx));
    for (int i = 0; i < n && k < cap; i++) k += snprintf(pl + k, cap - k, "#EXTINF:%.3f,\n%d.ts\n", D->seg_dur(c->src, i), i);
    if (k < cap) k += snprintf(pl + k, cap - k, "#EXT-X-ENDLIST\n");
    char h[200]; int hl = snprintf(h, sizeof h, "HTTP/1.1 200 OK\r\nContent-Type: application/vnd.apple.mpegurl\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n", k);
    send_all(fd, h, (size_t)hl); if (!head) send_all(fd, pl, k); free(pl); conv_unref(c); return;
  }
  if (sscanf(nm, "%d.ts", &seg) != 1) { seg = -1; const char *t = strstr(nm, "t="); from = t ? atof(t + 2) : 0; if (strncmp(nm, "all.ts", 6)) { conv_unref(c); return; } }
  if (seg >= c->info.nseg || (seg >= 0 && !c->info.indexed)) { const char *b = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"; send_all(fd, b, strlen(b)); conv_unref(c); return; }
  const char *h = "HTTP/1.1 200 OK\r\nContent-Type: video/mp2t\r\nCache-Control: no-cache\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n";
  if (head) { send_all(fd, h, strlen(h)); conv_unref(c); return; }

  if (seg >= 0) {
    pthread_mutex_lock(&c->segMu);
    if (c->preSeg == seg && c->preDone == 1 && c->preBuf) {
      unsigned char *buf = c->preBuf; size_t len = c->preLen;
      c->preBuf = NULL; c->preLen = c->preAlloc = 0; c->preSeg = -1; c->preDone = 0;
      if (seg + 1 < c->info.nseg && c->cacheCap > 0 && !c->dead) { c->preStop = 0; c->preWant = seg + 1; pthread_cond_broadcast(&c->segCv); }
      pthread_mutex_unlock(&c->segMu);
      char ch[200]; int chl = snprintf(ch, sizeof ch, "HTTP/1.1 200 OK\r\nContent-Type: video/mp2t\r\nContent-Length: %zu\r\nCache-Control: no-cache\r\nConnection: close\r\n\r\n", len);
      if (send_all(fd, ch, (size_t)chl)) send_all(fd, buf, len);
      free(buf); conv_unref(c); return;
    }
    if (c->preSeg == seg && c->preDone == 0) {
      pthread_mutex_unlock(&c->segMu);
      if (!send_all(fd, h, strlen(h))) {
        pthread_mutex_lock(&c->segMu); if (c->preSeg == seg) c->preStop = 1; pthread_cond_broadcast(&c->segCv); pthread_mutex_unlock(&c->segMu);
        conv_unref(c); return;
      }
      size_t sent = 0; int ok = 1; unsigned char *tmp = malloc(65536);
      pthread_mutex_lock(&c->segMu);
      while (!c->dead) {
        if (c->preSeg != seg) { ok = 0; break; }
        if (c->preLen > sent) {
          size_t n = c->preLen - sent; if (n > 65536) n = 65536;
          if (tmp) memcpy(tmp, c->preBuf + sent, n);
          const unsigned char *src = tmp ? tmp : (c->preBuf + sent);
          pthread_mutex_unlock(&c->segMu);
          if (fd_write(&fd, src, (int)n) < 0) { ok = 0; pthread_mutex_lock(&c->segMu); if (c->preSeg == seg) c->preStop = 1; pthread_cond_broadcast(&c->segCv); break; }
          sent += n; pthread_mutex_lock(&c->segMu); continue;
        }
        if (c->preDone != 0) { if (c->preDone < 0) ok = 0; break; }
        pthread_cond_wait(&c->segCv, &c->segMu);
      }
      if (ok && c->preSeg == seg && c->preDone == 1) {
        free(c->preBuf); c->preBuf = NULL; c->preLen = c->preAlloc = 0; c->preSeg = -1; c->preDone = 0;
        if (seg + 1 < c->info.nseg && c->cacheCap > 0 && !c->dead) { c->preStop = 0; c->preWant = seg + 1; pthread_cond_broadcast(&c->segCv); }
        pthread_mutex_unlock(&c->segMu);
        send_all(fd, "0\r\n\r\n", 5);
      } else {
        pthread_mutex_unlock(&c->segMu);
      }
      free(tmp); conv_unref(c); return;
    }
    /* Cache miss: cancel any mismatched pre-generation before acquiring runMu */
    c->preWant = -1;
    if (c->preSeg >= 0 && c->preDone == 0) c->preStop = 1;
    if (c->preDone != 0) { free(c->preBuf); c->preBuf = NULL; c->preLen = c->preAlloc = 0; c->preSeg = -1; c->preDone = 0; }
    pthread_cond_broadcast(&c->segCv);
    pthread_mutex_unlock(&c->segMu);
  } else {
    pthread_mutex_lock(&c->segMu); c->preWant = -1; if (c->preSeg >= 0 && c->preDone == 0) c->preStop = 1; pthread_cond_broadcast(&c->segCv); pthread_mutex_unlock(&c->segMu);
  }

  if (!send_all(fd, h, strlen(h))) { conv_unref(c); return; }
  pthread_mutex_lock(&mu); int follows = seg >= 0 && c->running >= 0 && seg == c->running + 1; if (!follows) c->stop = 1; pthread_mutex_unlock(&mu);
  pthread_mutex_lock(&c->runMu); c->stop = c->dead;
  pthread_mutex_lock(&mu); c->running = seg; pthread_mutex_unlock(&mu);
  {
    sbd_stats st; char err[160] = ""; c->rd.stop = &c->stop;
    int r = D->run(c->src, seg, from, fd_write, &fd, &c->stop, &st, err, sizeof err);
    if (r == 0) send_all(fd, "0\r\n\r\n", 5); /* (a run cut short ends without it: the player sees it incomplete) */
    c->rd.stop = &c->dead;
    if (seg >= 0 && r == 0) {
      pthread_mutex_lock(&mu); paceN++; paceLen += D->seg_dur(c->src, seg); paceWall += st.wall; paceRead += st.readWait; pthread_mutex_unlock(&mu);
      if (seg + 1 < c->info.nseg && c->cacheCap > 0 && !c->dead) {
        pthread_mutex_lock(&c->segMu);
        if (c->preDone != 0) { free(c->preBuf); c->preBuf = NULL; c->preLen = c->preAlloc = 0; c->preSeg = -1; c->preDone = 0; }
        c->preStop = 0; c->preWant = seg + 1; pthread_cond_broadcast(&c->segCv);
        pthread_mutex_unlock(&c->segMu);
      }
    }
    if (seg < 0) fprintf(stderr, "[dts] stream from %.0f s: %s, %.1f MB, cpu %.1f s over %.0f s\n", from, r == 0 ? "to the end" : r == -2 ? "stopped" : err, st.bytes / 1048576.0, st.cpu, st.wall);
    else fprintf(stderr, "[dts] segment %d%s: %.1f-%.1f s, %s, %.0f KB, cpu %.0f ms, wall %.0f ms (reading %.0f), queue %.1f MB, %d MB\n", seg, st.fresh ? " (seek)" : "", D->seg_start(c->src, seg), D->seg_start(c->src, seg) + D->seg_dur(c->src, seg),
                 r == 0 ? "done" : r == -2 ? "stopped" : err, st.bytes / 1024.0, st.cpu * 1000, st.wall * 1000, st.readWait * 1000, st.peakQueue / 1048576.0, rss_mb());
    if (st.rpuBad || (seg <= 0 && st.rpuOk)) fprintf(stderr, "[dv] segment %d: %ld RPUs converted, %ld left out, %ld enhancement-layer units dropped\n", seg, st.rpuOk, st.rpuBad, st.elDropped);
  }
  pthread_mutex_lock(&mu); c->running = -100; pthread_mutex_unlock(&mu);
  pthread_mutex_unlock(&c->runMu); conv_unref(c);
}

static void *serve(void *a) {
  int fd = (int)(intptr_t)a; char req[8192]; size_t got = 0;
  while (got < sizeof req - 1) { ssize_t k = recv(fd, req + got, sizeof req - 1 - got, 0); if (k <= 0) break; got += (size_t)k; req[got] = 0; if (strstr(req, "\r\n\r\n")) break; }
  req[got] = 0; char method[8] = "", path[8192] = ""; unsigned id = 0; /* (a playlist's address of ours carries a whole address) */
  if (sscanf(req, "%7s %8191s", method, path) == 2 && sscanf(path, "/h/%u/", &id) == 1) { conv_serve(fd, id, path, !strcmp(method, "HEAD")); close(fd); return NULL; }
  if (sscanf(path, "/s/%u", &id) == 1) {
    Ent e; int found = 0; pthread_mutex_lock(&mu); for (int i = 0; i < NENT; i++) if (ents[i].id == id) { e = ents[i]; found = 1; } pthread_mutex_unlock(&mu);
    if (found) {
      char hdrs[1024]; snprintf(hdrs, sizeof hdrs, "%s", e.req);
      const char *rg = strcasestr(req, "\r\nrange:"); if (rg) { rg += 8; while (*rg == ' ') rg++; size_t l = strcspn(rg, "\r\n"); size_t hl = strlen(hdrs); snprintf(hdrs + hl, sizeof hdrs - hl, "Range: %.*s\n", (int)(l < 200 ? l : 200), rg); }
      /* /s/<id>/u/<address>: one an HLS playlist of this stream names (see send_playlist), else the stream itself */
      char target[4096]; const char *us = strchr(path + 3, '/'); if (us && !strncmp(us, "/u/", 3)) pct_dec(us + 3, target, sizeof target); else snprintf(target, sizeof target, "%s", e.url);
      long long rgAt = 0; if (rg) sscanf(rg, "bytes=%lld", &rgAt);
      int useFin = e.tap && e.fin[0] && !(us && !strncmp(us, "/u/", 3)); Conn c; int st = 0; Uint32 tq = SDL_GetTicks();
      for (int pass = 0; pass < 2; pass++) { /* (a tapped stream: where its address led last, then the address itself if that fails) */
        memset(&c, 0, sizeof c); c.fd = fd; c.e = &e; c.head = !strcmp(method, "HEAD"); c.viaFin = useFin && !pass; c.at = rgAt;
        const char *go = c.viaFin ? e.fin : target; snprintf(c.base, sizeof c.base, "%s", go); c.pl = looks_playlist(target);
        if (e.tap && !c.head && !c.pl) c.tapId = id;
        st = net_pipe_sync(go, hdrs, c.head, on_hdr, on_body, &c, 60);
        if (c.tapSt) { e.tap->close(c.tapSt); c.tapSt = NULL; }
        if (!c.retry) break;
        free(c.buf); fprintf(stderr, "[hproxy] the address it led to answered %d: from the start again\n", c.status); pthread_mutex_lock(&mu); for (int i = 0; i < NENT; i++) if (ents[i].id == id) ents[i].fin[0] = 0; pthread_mutex_unlock(&mu); }
      if (e.tap && !c.failed && c.sent && c.status >= 200 && c.status < 300 && strcmp(c.base, target) && strncmp(c.base, "http://127.0.0.1", 16)) { pthread_mutex_lock(&mu); for (int i = 0; i < NENT; i++) if (ents[i].id == id) snprintf(ents[i].fin, sizeof ents[i].fin, "%s", c.base); pthread_mutex_unlock(&mu); } /* (a debrid link's redirect: each seek asked it again, a second or two each) */
      if (getenv("SB_HPROXY_LOG")) { const char *q = strpbrk(target, "?"); const char *b2 = target; for (const char *p2 = target; *p2 && (!q || p2 < q); p2++) if (*p2 == '/') b2 = p2 + 1; int bl = (int)(q ? q - b2 : (long)strlen(b2)); fprintf(stderr, "[hproxy] %s %.*s -> %d (%s, %u ms)\n", c.head ? "HEAD" : "GET", bl > 60 ? 60 : bl, b2, c.status, c.pl ? "playlist" : "data", SDL_GetTicks() - tq); } /* (development: what the TV fetched through here) */
      if (c.sniff) { if (!c.failed) sniff_pass(&c); else { const char *b = "HTTP/1.1 502 Bad Gateway\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"; send_all(fd, b, strlen(b)); } } /* (it ended before its first line said anything) */
      if (c.pl && c.sent && !c.failed && c.bl > 3 && c.buf[0] == 0xEF && c.buf[1] == 0xBB && c.buf[2] == 0xBF) { memmove(c.buf, c.buf + 3, c.bl - 2); c.bl -= 3; } /* (its byte order mark: off) */
      if (c.pl && c.sent && !c.failed && c.bl && !strncmp((const char *)c.buf, "#EXTM3U", 7)) send_playlist(&c, id);
      else if (c.pl && c.sent && c.bl && !c.failed) { char b[160]; int k = snprintf(b, sizeof b, "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n", c.bl); if (send_all(fd, b, (size_t)k)) send_all(fd, c.buf, c.bl); } /* named like one, but not: as it came */
      else if (c.pl && c.sent) { const char *b = "HTTP/1.1 502 Bad Gateway\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"; send_all(fd, b, strlen(b)); fprintf(stderr, "[hproxy] a playlist failed (HTTP %d)\n", st); } /* (nothing went out yet for it) */
      free(c.buf);
      if (!c.sent) { char b[128]; int k = snprintf(b, sizeof b, "HTTP/1.1 502 Bad Gateway\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"); send_all(fd, b, (size_t)k); fprintf(stderr, "[hproxy] the source failed (HTTP %d)\n", st); }
    } else { const char *b = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"; send_all(fd, b, strlen(b)); } }
  close(fd); return NULL;
}
static void *accept_loop(void *a) {
  (void)a;
  for (;;) { int fd = accept(lsock, NULL, NULL); if (fd < 0) continue;
    { int one = 1, sb = 1 << 20; setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one); setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sb, sizeof sb); }
#ifdef SO_NOSIGPIPE
    int one = 1; setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    pthread_t t; if (pthread_create(&t, NULL, serve, (void *)(intptr_t)fd)) close(fd); else pthread_detach(t); }
  return NULL;
}
static int start(void) {
  if (lsock >= 0) return 1;
  int s = socket(AF_INET, SOCK_STREAM, 0); if (s < 0) return 0;
  struct sockaddr_in a; memset(&a, 0, sizeof a); a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); a.sin_port = 0; /* this device only, any free port */
  socklen_t al = sizeof a;
  if (bind(s, (struct sockaddr *)&a, sizeof a) || listen(s, 16) || getsockname(s, (struct sockaddr *)&a, &al)) { close(s); return 0; }
  port = ntohs(a.sin_port); lsock = s;
  pthread_t t; if (pthread_create(&t, NULL, accept_loop, NULL)) { close(s); lsock = -1; return 0; } pthread_detach(t);
  fprintf(stderr, "[hproxy] on 127.0.0.1:%d\n", port); return 1;
}
static void ent_untap(Ent *e) { if (e->tap) { e->tap->ref(e->tapUd, -1); e->tap = NULL; e->tapUd = NULL; } } /* (under mu) */
int hproxy_tap_url(const char *url, const HpTapOps *ops, void *ud, char *out, size_t cap) {
  if (!start()) { snprintf(out, cap, "%s", url); return 0; }
  pthread_mutex_lock(&mu);
  Ent *e = &ents[entAt]; entAt = (entAt + 1) % NENT; ent_untap(e); memset(e, 0, sizeof *e); e->id = nextId++; e->own = 1; snprintf(e->url, sizeof e->url, "%s", url); /* (always its own: the reader's own reads never pass the TV's tap) */
  if (ops && ud) { e->tap = ops; e->tapUd = ud; ops->ref(ud, 1); }
  const char *q = strchr(url, '?'), *sl = url; for (const char *p = url; *p && (!q || p < q); p++) if (*p == '/') sl = p + 1;
  size_t nl = q ? (size_t)(q - sl) : strlen(sl); if (nl > 120) nl = 0;
  snprintf(out, cap, "http://127.0.0.1:%d/s/%u/%.*s", port, e->id, (int)nl, sl);
  pthread_mutex_unlock(&mu); return 1;
}
void hproxy_tap_set(const char *localUrl, const HpTapOps *ops, void *ud) { unsigned id; const char *p = localUrl ? strstr(localUrl, "/s/") : NULL; if (!p || sscanf(p, "/s/%u", &id) != 1) return;
  pthread_mutex_lock(&mu); for (int i = 0; i < NENT; i++) if (ents[i].id == id && ents[i].own) { ent_untap(&ents[i]); if (ops && ud) { ents[i].tap = ops; ents[i].tapUd = ud; ops->ref(ud, 1); } } pthread_mutex_unlock(&mu); }
void hproxy_tap_off(const char *localUrl) { unsigned id; const char *p = localUrl ? strstr(localUrl, "/s/") : NULL; if (!p || sscanf(p, "/s/%u", &id) != 1) return;
  pthread_mutex_lock(&mu); for (int i = 0; i < NENT; i++) if (ents[i].id == id) ent_untap(&ents[i]); pthread_mutex_unlock(&mu); }
int hproxy_url(const char *url, const char *req, const char *resp, char *out, size_t cap) {
  if (!start()) { snprintf(out, cap, "%s", url); return 0; }
  pthread_mutex_lock(&mu);
  Ent *e = NULL; for (int i = 0; i < NENT; i++) if (ents[i].id && !ents[i].own && !strcmp(ents[i].url, url) && !strcmp(ents[i].req, req ? req : "") && !strcmp(ents[i].resp, resp ? resp : "")) e = &ents[i];
  if (!e) { e = &ents[entAt]; entAt = (entAt + 1) % NENT; ent_untap(e); e->fin[0] = 0; e->own = 0; e->id = nextId++; snprintf(e->url, sizeof e->url, "%s", url); snprintf(e->req, sizeof e->req, "%s", req ? req : ""); snprintf(e->resp, sizeof e->resp, "%s", resp ? resp : ""); }
  /* the file's name stays at the end: players and the subtitle reader guess the container from it */
  const char *q = strchr(url, '?'), *sl = url; for (const char *p = url; *p && (!q || p < q); p++) if (*p == '/') sl = p + 1;
  size_t nl = q ? (size_t)(q - sl) : strlen(sl); if (nl > 120) nl = 0;
  snprintf(out, cap, "http://127.0.0.1:%d/s/%u/%.*s", port, e->id, (int)nl, sl);
  pthread_mutex_unlock(&mu); return 1;
}

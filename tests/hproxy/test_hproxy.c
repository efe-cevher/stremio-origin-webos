#include "core/hproxy.h"
#include "core/net.h"
#include "core/update.h"
#include "platform/mem.h"
#include "platform/plat.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

/* ---- Platform / App stubs ------------------------------------------------------------------ */
static volatile int g_free_mb = 600;
const char *plat_device_name(void) { return "TestHost"; }
void plat_thread_background(int nice) { (void)nice; }
int plat_mem_free_mb(void) { return g_free_mb; }
const char *update_current(void) { return "1.0.0-test"; }

/* ---- Test assertion helpers ---------------------------------------------------------------- */
static int g_fails = 0;
#define CHECK(cond, fmt, ...) do { \
  if (!(cond)) { \
    fprintf(stderr, "FAIL [%s:%d]: " fmt "\n", __FILE__, __LINE__, ##__VA_ARGS__); \
    g_fails++; \
  } \
} while (0)

static void msleep(int ms) {
  struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
  nanosleep(&ts, NULL);
}

static uint8_t pat_byte(size_t pos) {
  return (uint8_t)((pos * 131u + (pos >> 8) * 17u + (pos >> 16) * 3u) & 0xFFu);
}

/* ---- Minimal MKV generator for tap subtitle verification ------------------------------------ */
typedef struct {
  uint8_t *d;
  size_t n, cap;
} Buf;

static void b_push(Buf *b, const void *p, size_t n) {
  if (b->n + n > b->cap) {
    size_t nc = b->cap ? b->cap * 2 : 4096;
    while (nc < b->n + n) nc *= 2;
    b->d = realloc(b->d, nc);
    b->cap = nc;
  }
  memcpy(b->d + b->n, p, n);
  b->n += n;
}

static void b_u8(Buf *b, uint8_t v) { b_push(b, &v, 1); }

/* ---- Loopback Origin HTTP/1.1 Server ------------------------------------------------------- */
static const size_t BIG_SIZE = 6u * 1024u * 1024u;

typedef struct {
  int lsock, port;
  volatile int stop;
  pthread_t thr;
  pthread_mutex_t mu;
  int big_reqs;
  int drop_armed;
  size_t drop_after;
  size_t big_sent_bytes;
} OriginSrv;

static OriginSrv g_srv;

static int origin_send_all(int fd, const void *buf, size_t n) {
  const uint8_t *p = buf;
  size_t off = 0;
  while (off < n) {
    ssize_t k = send(fd, p + off, n - off, 0);
    if (k <= 0) return 0;
    off += (size_t)k;
  }
  return 1;
}

static void *origin_conn(void *arg) {
  int fd = (int)(intptr_t)arg;
#ifdef SO_NOSIGPIPE
  int yes = 1;
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof yes);
#endif
  char req[4096];
  size_t rn = 0;
  while (rn + 1 < sizeof req) {
    ssize_t k = recv(fd, req + rn, sizeof req - 1 - rn, 0);
    if (k <= 0) break;
    rn += (size_t)k;
    req[rn] = '\0';
    if (strstr(req, "\r\n\r\n")) break;
  }
  if (!rn) { close(fd); return NULL; }

  char meth[16] = "", path[512] = "";
  sscanf(req, "%15s %511s", meth, path);
  int is_head = !strcasecmp(meth, "HEAD");

  long long rstart = -1, rend = -1;
  char *rh = strcasestr(req, "\r\nRange:");
  if (rh) {
    const char *bs = strstr(rh, "bytes=");
    if (bs) {
      bs += 6;
      rstart = strtoll(bs, NULL, 10);
      const char *dash = strchr(bs, '-');
      if (dash && dash[1] >= '0' && dash[1] <= '9') rend = strtoll(dash + 1, NULL, 10);
    }
  }

  if (!strcmp(path, "/hls/master.m3u8")) {
    const char *pl =
      "#EXTM3U\n"
      "#EXT-X-VERSION:3\n"
      "#EXT-X-TARGETDURATION:4\n"
      "#EXTINF:4.0,\n"
      "seg0.ts\n"
      "#EXTINF:4.0,\n"
      "/hls/seg1.ts\n"
      "#EXT-X-ENDLIST\n";
    char hdr[256];
    int hl = snprintf(hdr, sizeof hdr,
      "HTTP/1.1 200 OK\r\nContent-Type: application/vnd.apple.mpegurl\r\n"
      "Content-Length: %zu\r\nConnection: close\r\n\r\n", strlen(pl));
    origin_send_all(fd, hdr, (size_t)hl);
    if (!is_head) origin_send_all(fd, pl, strlen(pl));
    close(fd);
    return NULL;
  }

  if (!strcmp(path, "/big.mkv") || !strcmp(path, "/big_multi.mkv")) {
    int is_multi = !strcmp(path, "/big_multi.mkv");
    size_t tot = BIG_SIZE;
    size_t s = 0, e = tot - 1;
    int partial = 0;
    if (rstart >= 0 && !(is_multi && rstart > 0 && rend < 0)) {
      if ((size_t)rstart >= tot) {
        const char *r416 = "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        origin_send_all(fd, r416, strlen(r416));
        close(fd); return NULL;
      }
      s = (size_t)rstart;
      if (rend >= 0 && (size_t)rend < tot) e = (size_t)rend;
      partial = 1;
    }
    size_t len = e - s + 1;
    int do_drop = 0;
    size_t drop_at = 0;
    pthread_mutex_lock(&g_srv.mu);
    g_srv.big_reqs++;
    if (!is_head && g_srv.drop_armed && len > g_srv.drop_after) {
      do_drop = 1;
      drop_at = g_srv.drop_after;
      g_srv.drop_armed = 0;
    }
    pthread_mutex_unlock(&g_srv.mu);

    char hdr[256];
    int hl;
    if (partial) {
      hl = snprintf(hdr, sizeof hdr,
        "HTTP/1.1 206 Partial Content\r\nContent-Type: video/x-matroska\r\n"
        "Accept-Ranges: bytes\r\nContent-Range: bytes %zu-%zu/%zu\r\n"
        "Content-Length: %zu\r\nConnection: close\r\n\r\n", s, e, tot, len);
    } else {
      hl = snprintf(hdr, sizeof hdr,
        "HTTP/1.1 200 OK\r\nContent-Type: video/x-matroska\r\n"
        "Accept-Ranges: bytes\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n", len);
    }
    origin_send_all(fd, hdr, (size_t)hl);

    if (!is_head) {
      uint8_t chunk[32768];
      size_t off = 0;
      while (off < len && !g_srv.stop) {
        size_t n = len - off;
        if (n > sizeof chunk) n = sizeof chunk;
        if (do_drop && off + n >= drop_at) {
          size_t pre = drop_at > off ? drop_at - off : 0;
          if (pre > 0) {
            for (size_t i = 0; i < pre; i++) chunk[i] = pat_byte(s + off + i);
            origin_send_all(fd, chunk, pre);
            pthread_mutex_lock(&g_srv.mu); g_srv.big_sent_bytes += pre; pthread_mutex_unlock(&g_srv.mu);
          }
          close(fd); /* aborts connection abruptly before Content-Length finishes */
          return NULL;
        }
        for (size_t i = 0; i < n; i++) chunk[i] = pat_byte(s + off + i);
        if (!origin_send_all(fd, chunk, n)) break;
        off += n;
        pthread_mutex_lock(&g_srv.mu); g_srv.big_sent_bytes += n; pthread_mutex_unlock(&g_srv.mu);
      }
    }
    close(fd);
    return NULL;
  }

  const char *r404 = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
  origin_send_all(fd, r404, strlen(r404));
  close(fd);
  return NULL;
}

static void *origin_loop(void *arg) {
  (void)arg;
  while (!g_srv.stop) {
    struct sockaddr_in ca; socklen_t al = sizeof ca;
    int c = accept(g_srv.lsock, (struct sockaddr *)&ca, &al);
    if (c < 0) {
      if (errno == EINTR) continue;
      break;
    }
    pthread_t t;
    if (pthread_create(&t, NULL, origin_conn, (void *)(intptr_t)c) == 0) pthread_detach(t);
    else close(c);
  }
  return NULL;
}

static int origin_start(void) {
  memset(&g_srv, 0, sizeof g_srv);
  pthread_mutex_init(&g_srv.mu, NULL);
  g_srv.lsock = socket(AF_INET, SOCK_STREAM, 0);
  if (g_srv.lsock < 0) return 0;
  int yes = 1;
  setsockopt(g_srv.lsock, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
  struct sockaddr_in a; memset(&a, 0, sizeof a);
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (bind(g_srv.lsock, (struct sockaddr *)&a, sizeof a) < 0 || listen(g_srv.lsock, 32) < 0) return 0;
  socklen_t al = sizeof a;
  getsockname(g_srv.lsock, (struct sockaddr *)&a, &al);
  g_srv.port = ntohs(a.sin_port);
  return pthread_create(&g_srv.thr, NULL, origin_loop, NULL) == 0;
}

static void origin_stop(void) {
  g_srv.stop = 1;
  shutdown(g_srv.lsock, SHUT_RDWR);
  close(g_srv.lsock);
  pthread_join(g_srv.thr, NULL);
  pthread_mutex_destroy(&g_srv.mu);
}

/* ---- Local HTTP client helper for talking to 127.0.0.1 hproxy port ------------------------- */
typedef struct {
  int status;
  long long content_len;
  int chunked;
  char *hdrs;
  uint8_t *body;
  size_t len;
} HttpResp;

static void http_resp_free(HttpResp *r) { free(r->hdrs); free(r->body); memset(r, 0, sizeof *r); }

static int parse_url_host_port(const char *url, int *port_out, char *path_out, size_t path_cap) {
  const char *p = strstr(url, "://");
  if (!p) return 0;
  p += 3;
  const char *col = strchr(p, ':');
  const char *sl = strchr(p, '/');
  if (!col || !sl || col > sl) return 0;
  *port_out = atoi(col + 1);
  snprintf(path_out, path_cap, "%s", sl);
  return *port_out > 0;
}

static int http_get_local(const char *url, const char *extra_hdr, int pause_after_bytes, int pause_ms, HttpResp *out) {
  memset(out, 0, sizeof *out);
  out->content_len = -1;
  int port = 0; char path[1024];
  if (!parse_url_host_port(url, &port, path, sizeof path)) return 0;

  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return 0;
  struct sockaddr_in a; memset(&a, 0, sizeof a);
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  a.sin_port = htons((uint16_t)port);
  if (connect(fd, (struct sockaddr *)&a, sizeof a) < 0) { close(fd); return 0; }

  char req[2048];
  int rl = snprintf(req, sizeof req, "GET %s HTTP/1.1\r\nHost: 127.0.0.1:%d\r\n%sConnection: close\r\n\r\n",
                    path, port, extra_hdr ? extra_hdr : "");
  if (!origin_send_all(fd, req, (size_t)rl)) { close(fd); return 0; }

  size_t cap = 65536, n = 0;
  uint8_t *raw = malloc(cap);
  int paused = 0;
  for (;;) {
    if (pause_after_bytes > 0 && !paused && n >= (size_t)pause_after_bytes) {
      paused = 1;
      msleep(pause_ms);
    }
    if (n + 32768 > cap) {
      cap *= 2;
      raw = realloc(raw, cap);
    }
    ssize_t k = recv(fd, raw + n, 32768, 0);
    if (k <= 0) break;
    n += (size_t)k;
  }
  close(fd);

  char *sep = NULL;
  for (size_t i = 0; i + 3 < n; i++) {
    if (raw[i] == '\r' && raw[i + 1] == '\n' && raw[i + 2] == '\r' && raw[i + 3] == '\n') {
      sep = (char *)raw + i;
      break;
    }
  }
  if (!sep) { free(raw); return 0; }
  size_t hlen = (size_t)(sep - (char *)raw);
  out->hdrs = malloc(hlen + 1);
  memcpy(out->hdrs, raw, hlen);
  out->hdrs[hlen] = '\0';
  sscanf(out->hdrs, "HTTP/%*d.%*d %d", &out->status);

  const char *cl = strcasestr(out->hdrs, "\nContent-Length:");
  if (cl) out->content_len = strtoll(cl + 16, NULL, 10);
  if (strcasestr(out->hdrs, "Transfer-Encoding: chunked")) out->chunked = 1;

  const uint8_t *b = raw + hlen + 4;
  size_t blen = n - (hlen + 4);
  if (!out->chunked) {
    out->body = malloc(blen + 1);
    memcpy(out->body, b, blen);
    out->body[blen] = '\0';
    out->len = blen;
  } else {
    Buf dec = {0};
    size_t pos = 0;
    while (pos < blen) {
      const uint8_t *nl = memchr(b + pos, '\n', blen - pos);
      if (!nl) break;
      size_t line_len = (size_t)(nl - (b + pos));
      char szbuf[32];
      size_t cp = line_len < sizeof szbuf - 1 ? line_len : sizeof szbuf - 1;
      memcpy(szbuf, b + pos, cp);
      szbuf[cp] = '\0';
      unsigned long csz = strtoul(szbuf, NULL, 16);
      pos += line_len + 1;
      if (csz == 0) break;
      if (pos + csz > blen) break;
      b_push(&dec, b + pos, csz);
      pos += csz;
      if (pos + 2 <= blen && b[pos] == '\r' && b[pos + 1] == '\n') pos += 2;
    }
    b_u8(&dec, 0);
    out->body = dec.d;
    out->len = dec.n - 1;
  }
  free(raw);
  return 1;
}

/* ---- Individual Tests ---------------------------------------------------------------------- */
static void test_net_pool_and_range(void) {
  char url[256];
  snprintf(url, sizeof url, "http://127.0.0.1:%d/big.mkv", g_srv.port);

  /* Sequential net_pipe_sync calls exercise pipePool reuse + libcurl share */
  for (int i = 0; i < 4; i++) {
    NetRange *nr = net_range_new();
    unsigned char *out = NULL; long got = 0; long long tot = 0; int st = 0;
    int e = net_range_get(nr, url, (long long)i * 65536LL, 4096, &out, &got, &tot, &st, 5000);
    CHECK(e == NR_OK && got == 4096 && tot == (long long)BIG_SIZE && st == 206,
          "net_range_get iter %d failed (e=%d got=%ld tot=%lld st=%d)", i, e, got, tot, st);
    if (out && got == 4096) {
      int bad = 0;
      for (long j = 0; j < got; j++) {
        if (out[j] != pat_byte((size_t)i * 65536u + (size_t)j)) { bad = 1; break; }
      }
      CHECK(!bad, "net_range_get byte mismatch at iter %d", i);
    }
    free(out);
    net_range_free(nr);
  }
  fprintf(stderr, "[test] net_range_get & share/reuse OK\n");
}

static void test_s_relay_ring_and_heal(void) {
  char raw[256], proxied[512];
  snprintf(raw, sizeof raw, "http://127.0.0.1:%d/big.mkv", g_srv.port);
  CHECK(hproxy_url(raw, "X-Test-Hdr: 42\n", NULL, proxied, sizeof proxied), "hproxy_url failed");

  /* 1. Bounded range <= 2 MiB bypasses async RelayRing cleanly */
  HttpResp r1;
  CHECK(http_get_local(proxied, "Range: bytes=0-65535\r\n", 0, 0, &r1), "small range fetch failed");
  CHECK(r1.status == 206 && r1.len == 65536, "small range status=%d len=%zu", r1.status, r1.len);
  for (size_t i = 0; i < r1.len; i++) {
    if (r1.body[i] != pat_byte(i)) { CHECK(0, "small range byte mismatch at %zu", i); break; }
  }
  http_resp_free(&r1);

  /* 2. Full 6 MiB transfer via /s/ passthrough */
  HttpResp r2;
  CHECK(http_get_local(proxied, NULL, 0, 0, &r2), "full 6 MiB relay fetch failed");
  CHECK(r2.status == 200 && r2.len == BIG_SIZE, "full relay status=%d len=%zu (expected %zu)", r2.status, r2.len, BIG_SIZE);
  int bad = 0;
  for (size_t i = 0; i < r2.len; i++) {
    if (r2.body[i] != pat_byte(i)) { CHECK(0, "6 MiB mismatch at byte %zu", i); bad = 1; break; }
  }
  CHECK(!bad, "6 MiB byte integrity failed");
  http_resp_free(&r2);

  /* 3. Playlist sniffing & URL rewriting */
  snprintf(raw, sizeof raw, "http://127.0.0.1:%d/hls/master.m3u8", g_srv.port);
  CHECK(hproxy_url(raw, NULL, NULL, proxied, sizeof proxied), "hproxy_url m3u8 failed");
  HttpResp r3;
  CHECK(http_get_local(proxied, NULL, 0, 0, &r3), "playlist fetch failed");
  CHECK(r3.status == 200 && strstr((const char *)r3.body, "/s/") && strstr((const char *)r3.body, "seg0.ts")
        && strstr((const char *)r3.body, "seg1.ts"),
        "playlist rewrite unexpected body:\n%s", r3.body ? (const char *)r3.body : "(null)");
  http_resp_free(&r3);
  fprintf(stderr, "[test] /s/ passthrough & m3u8 rewrite OK\n");
}

static void check_seg_payload(const HttpResp *r, int seg) {
  CHECK(r->len == (size_t)(10u * 188u * 8u), "seg %d len=%zu expected=%zu", seg, r->len, (size_t)(10u * 188u * 8u));
  if (r->len != 10u * 188u * 8u) return;
  size_t base_pos = (size_t)seg * 65536u;
  for (int ch = 0; ch < 10; ch++) {
    for (int p = 0; p < 8; p++) {
      const uint8_t *ts = r->body + ((size_t)ch * 8u + (size_t)p) * 188u;
      CHECK(ts[0] == 0x47 && ts[4] == (uint8_t)seg && ts[5] == (uint8_t)ch,
            "seg %d ch %d p %d bad header (%02x %d %d)", seg, ch, p, ts[0], ts[4], ts[5]);
      size_t idx = ((size_t)(ch * 8 + p) * 16u) % 4096u;
      CHECK(ts[6] == pat_byte(base_pos + idx) && ts[7] == pat_byte(base_pos + idx + 1u),
            "seg %d ch %d p %d origin byte mismatch", seg, ch, p);
    }
  }
}

static void test_hls_conv_and_pregen(void) {
  char raw[256];
  snprintf(raw, sizeof raw, "http://127.0.0.1:%d/big.mkv", g_srv.port);
  CHECK(hls_conv_available() == 1, "hls_conv_available returned 0 (HPROXY_LIB_DIR=%s)",
        getenv("HPROXY_LIB_DIR") ? getenv("HPROXY_LIB_DIR") : "(null)");

  unsetenv("MOCK_SEG_DELAY_MS");
  hls_conv_start(raw, -1, 0);

  char m3u_url[512] = "", why[128] = "";
  HlsConvInfo info;
  int st = 0;
  for (int i = 0; i < 200; i++) {
    st = hls_conv_poll(m3u_url, sizeof m3u_url, why, sizeof why, &info);
    if (st != 0) break;
    msleep(20);
  }
  CHECK(st == 1 && info.indexed == 1 && info.dur > 31.0, "hls_conv_poll failed st=%d why=%s", st, why);
  if (st != 1) { hls_conv_stop(); return; }

  /* Base URL up to /index.m3u8 */
  char base[512];
  snprintf(base, sizeof base, "%s", m3u_url);
  char *slash = strrchr(base, '/');
  if (slash) slash[1] = '\0';

  HttpResp rp;
  CHECK(http_get_local(m3u_url, NULL, 0, 0, &rp), "GET index.m3u8 failed");
  CHECK(rp.status == 200 && strstr((const char *)rp.body, "7.ts") != NULL, "index.m3u8 malformed");
  http_resp_free(&rp);

  /* Sequential and seek fetches: all served chunked from the async ring */
  char u[600];
  HttpResp rs;
  int seq[] = { 0, 1, 2, 5, 6, 3, 7 };
  for (int i = 0; i < (int)(sizeof seq / sizeof seq[0]); i++) {
    int seg = seq[i];
    snprintf(u, sizeof u, "%s%d.ts", base, seg);
    CHECK(http_get_local(u, NULL, 0, 0, &rs), "GET %d.ts failed", seg);
    CHECK(rs.status == 200 && rs.chunked == 1, "%d.ts expected chunked 200 (status=%d chunked=%d)", seg, rs.status, rs.chunked);
    check_seg_payload(&rs, seg);
    http_resp_free(&rs);
  }

  int made = 0; double len = 0, wall = 0, readw = 0;
  hls_conv_pace(&made, &len, &wall, &readw);
  CHECK(made == 7, "hls_conv_pace expected made==7, got %d", made);

  /* Second fetch of 0.ts should hit the in-memory seg0 cache (byte-exact, without re-running converter) */
  snprintf(u, sizeof u, "%s0.ts", base);
  CHECK(http_get_local(u, NULL, 0, 0, &rs), "GET cached 0.ts failed");
  CHECK(rs.status == 200 && rs.chunked == 1, "cached 0.ts expected chunked 200 (status=%d chunked=%d)", rs.status, rs.chunked);
  check_seg_payload(&rs, 0);
  http_resp_free(&rs);
  hls_conv_pace(&made, &len, &wall, &readw);
  CHECK(made == 7, "cached 0.ts should not re-run converter (made=%d)", made);

  hls_conv_stop();
  fprintf(stderr, "[test] /h/ async Reader + chunked streaming OK (pace made=%d)\n", made);
}

static void test_hls_seeks_and_multilane_ring(void) {
  char raw[256];
  snprintf(raw, sizeof raw, "http://127.0.0.1:%d/big_multi.mkv", g_srv.port);
  setenv("SB_DTS_RING_MB", "2", 1);
  setenv("MOCK_VERIFY_SPAN", "1", 1);
  setenv("MOCK_SEG_DELAY_MS", "5", 1);
  hls_conv_start(raw, -1, 0);

  char m3u_url[512] = "", why[128] = "";
  HlsConvInfo info;
  int st = 0;
  for (int i = 0; i < 200; i++) {
    st = hls_conv_poll(m3u_url, sizeof m3u_url, why, sizeof why, &info);
    if (st != 0) break;
    msleep(20);
  }
  CHECK(st == 1 && info.indexed == 1, "multilane poll failed st=%d why=%s", st, why);
  if (st != 1) {
    unsetenv("MOCK_SEG_DELAY_MS"); unsetenv("MOCK_VERIFY_SPAN"); unsetenv("SB_DTS_RING_MB");
    hls_conv_stop(); return;
  }

  char base[512], u[600];
  snprintf(base, sizeof base, "%s", m3u_url);
  char *slash = strrchr(base, '/');
  if (slash) slash[1] = '\0';

  int order[] = { 0, 4, 2, 1, 2, 3, 4, 5, 6, 7, 2, 6, 7 };
  for (int i = 0; i < (int)(sizeof order / sizeof order[0]); i++) {
    int seg = order[i];
    HttpResp rs;
    snprintf(u, sizeof u, "%s%d.ts", base, seg);
    CHECK(http_get_local(u, NULL, 0, 0, &rs), "GET %d.ts failed at step %d", seg, i);
    CHECK(rs.status == 200 && rs.chunked == 1, "%d.ts step %d status=%d chunked=%d", seg, i, rs.status, rs.chunked);
    check_seg_payload(&rs, seg);
    http_resp_free(&rs);
  }

  unsetenv("MOCK_SEG_DELAY_MS");
  unsetenv("MOCK_VERIFY_SPAN");
  unsetenv("SB_DTS_RING_MB");
  hls_conv_stop();
  fprintf(stderr, "[test] /h/ rapid seeks + multi-lane 2 MiB ring wrap OK\n");
}

int main(void) {
  signal(SIGPIPE, SIG_IGN);
  net_init(NULL);
  CHECK(origin_start(), "origin_start failed");
  if (g_srv.port > 0) {
    test_net_pool_and_range();
    test_s_relay_ring_and_heal();
    test_hls_conv_and_pregen();
    test_hls_seeks_and_multilane_ring();
  }
  origin_stop();
  if (g_fails == 0) {
    printf("hproxy tests: ALL PASSED\n");
    return 0;
  }
  printf("hproxy tests: %d FAILED\n", g_fails);
  return 1;
}

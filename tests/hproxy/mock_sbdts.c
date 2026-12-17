#include "core/sbdts.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

struct SbdSrc {
  sbd_read rd;
  void *ud;
  long long size;
  sbd_info info;
  volatile int *stop;
};

static void mock_sleep_ms(int ms) {
  struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
  nanosleep(&ts, NULL);
}

static int mock_api(void) { return SBD_API_VERSION; }
static const char *mock_version(void) { return "mock-sbdts-1.0"; }

static SbdSrc *mock_open(sbd_read rd, void *ud, long long size, int audioOrd, int flags,
                       double segTarget, volatile int *stop, char *err, int errn) {
  (void)audioOrd; (void)flags; (void)segTarget;
  unsigned char hdr[64];
  int g = rd(ud, 0, hdr, (int)sizeof hdr);
  if (g < 16) {
    snprintf(err, (size_t)errn, "mock_open: initial read failed (%d)", g);
    return NULL;
  }
  if (size > 8192) {
    unsigned char tail[64];
    int tg = rd(ud, size - 4096, tail, (int)sizeof tail);
    if (tg < 16) {
      snprintf(err, (size_t)errn, "mock_open: tail read failed (%d)", tg);
      return NULL;
    }
  }
  SbdSrc *s = calloc(1, sizeof *s);
  if (!s) {
    snprintf(err, (size_t)errn, "oom");
    return NULL;
  }
  s->rd = rd;
  s->ud = ud;
  s->size = size;
  s->stop = stop;
  s->info.indexed = 1;
  s->info.nseg = 8;
  s->info.dur = 32.0;
  s->info.width = 3840;
  s->info.height = 2160;
  s->info.inCh = 6;
  s->info.outCh = 2;
  snprintf(s->info.vcodec, sizeof s->info.vcodec, "hevc");
  snprintf(s->info.acodec, sizeof s->info.acodec, "dts");
  snprintf(s->info.path, sizeof s->info.path, "hevc+aac");
  return s;
}

static const sbd_info *mock_info(SbdSrc *h) { return &h->info; }
static double mock_seg_start(SbdSrc *h, int seg) { (void)h; return seg * 4.0; }
static double mock_seg_dur(SbdSrc *h, int seg) { (void)h; (void)seg; return 4.0; }

static int mock_run(SbdSrc *h, int seg, double from, sbd_write w, void *ud,
                    volatile int *stop, sbd_stats *st, char *err, int errn) {
  (void)from;
  SbdSrc *s = h;
  memset(st, 0, sizeof *st);
  if (seg < 0 || seg >= s->info.nseg) {
    snprintf(err, (size_t)errn, "bad seg %d", seg);
    return -1;
  }
  long long pos = (long long)seg * 65536LL;
  if (pos + 4096 > s->size) pos = s->size > 4096 ? s->size - 4096 : 0;
  unsigned char buf[4096];
  int g = s->rd(s->ud, pos, buf, (int)sizeof buf);
  if (g <= 0) {
    snprintf(err, (size_t)errn, "read failed at %lld", pos);
    return -1;
  }

  if (getenv("MOCK_VERIFY_SPAN")) {
    long long spanPos = (long long)seg * 786432LL;
    long long spanEnd = spanPos + 786432LL;
    if (spanEnd > s->size) spanEnd = s->size;
    unsigned char vbuf[32768];
    while (spanPos < spanEnd) {
      if ((stop && *stop) || (s->stop && *s->stop)) { snprintf(err, (size_t)errn, "stopped"); return -1; }
      int want = (int)(spanEnd - spanPos < (long long)sizeof vbuf ? spanEnd - spanPos : (long long)sizeof vbuf);
      int vg = s->rd(s->ud, spanPos, vbuf, want);
      if (vg <= 0) { snprintf(err, (size_t)errn, "span read failed at %lld (%d)", spanPos, vg); return -1; }
      for (int i = 0; i < vg; i++) {
        size_t o = (size_t)(spanPos + i);
        unsigned char exp = (unsigned char)((o * 131u + (o >> 8) * 17u + (o >> 16) * 3u) & 0xFFu);
        if (vbuf[i] != exp) {
          snprintf(err, (size_t)errn, "span byte mismatch at %zu: got %u exp %u", o, vbuf[i], exp);
          return -1;
        }
      }
      spanPos += vg;
    }
  }

  /* Emit 10 chunks of 188*8 bytes = 15,040 bytes per segment, encoding seg index and sample checksum. */
  const char *slowEnv = getenv("MOCK_SEG_DELAY_MS");
  int delayMs = slowEnv ? atoi(slowEnv) : 0;
  unsigned char pkt[188 * 8];
  for (int ch = 0; ch < 10; ch++) {
    if ((stop && *stop) || (s->stop && *s->stop)) {
      snprintf(err, (size_t)errn, "stopped");
      return -1;
    }
    if (delayMs > 0) mock_sleep_ms(delayMs);
    if ((stop && *stop) || (s->stop && *s->stop)) {
      snprintf(err, (size_t)errn, "stopped");
      return -1;
    }
    for (int p = 0; p < 8; p++) {
      unsigned char *ts = pkt + p * 188;
      memset(ts, 0xFF, 188);
      ts[0] = 0x47;
      ts[1] = 0x01;
      ts[2] = 0x00;
      ts[3] = (unsigned char)(0x10 | ((ch * 8 + p) & 0x0F));
      ts[4] = (unsigned char)seg;
      ts[5] = (unsigned char)ch;
      ts[6] = buf[(size_t)((ch * 8 + p) * 16) % (size_t)g];
      ts[7] = buf[(size_t)((ch * 8 + p) * 16 + 1) % (size_t)g];
    }
    if (w(ud, pkt, (int)sizeof pkt) < 0) {
      snprintf(err, (size_t)errn, "write failed");
      return -1;
    }
    st->vpkts += 8;
    st->bytes += (long long)sizeof pkt;
  }
  st->wall = 0.01 * (double)(delayMs > 0 ? delayMs : 1);
  return 0;
}

static void mock_close(SbdSrc *h) { free(h); }

static const sbd_api MOCK_API = {
  mock_api, mock_version, mock_open, mock_info,
  mock_seg_start, mock_seg_dur, mock_run, mock_close
};

const sbd_api *sbd_get(void) { return &MOCK_API; }

/* Bounded read-ahead for high-rate remuxing. One demuxer consumes blocks
   in order. Each worker owns its connection and data until joined. */
#ifndef REMUX_PREFETCH_H
#define REMUX_PREFETCH_H
#include "core/net.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
enum { PF_COUNT = 3, PF_BYTES = 6 << 20 };
typedef struct {
  NetRange *net;
  const char *url;
  long long at, size;
  long len;
  pthread_t thread;
  int running;
  unsigned char *data;
} PfBlock;
typedef struct {
  PfBlock blocks[PF_COUNT];
  long long size;
  int head, count;
} Prefetch;

static void *pf_fetch(void *arg) {
  PfBlock *b = arg;
  long got = 0;
  long long total = -1;
  int status = 0;
  int rc = net_range_get(b->net, b->url, b->at, b->len, &b->data, &got, &total, &status, 8000);
  if (rc != NR_OK || got != b->len || status != 206 || (total > 0 && total != b->size)) {
    free(b->data);
    b->data = NULL;
  }
  return NULL;
}

static void pf_join(PfBlock *b) {
  if (b->running) pthread_join(b->thread, NULL);
  b->running = 0;
}

static void pf_pop(Prefetch *p) {
  PfBlock *b = &p->blocks[p->head];
  pf_join(b);
  free(b->data);
  b->data = NULL;
  p->head = (p->head + 1) % PF_COUNT;
  p->count--;
}

static void pf_close(Prefetch *p) {
  while (p->count) pf_pop(p);
  for (int i = 0; i < PF_COUNT; i++) net_range_free(p->blocks[i].net);
  memset(p, 0, sizeof *p);
}

static void pf_open(Prefetch *p, const char *url, long long size, double duration) {
  if (!url || duration <= 0 || size / duration < 5000000 || getenv("SB_DTS_ONE_LANE")) return;
  if ((strncmp(url, "https://", 8) && strncmp(url, "http://", 7)) ||
      !strncmp(url, "http://127.", 11) || !strncmp(url, "http://localhost", 16)) return;
  for (int i = 0; i < PF_COUNT; i++) {
    p->blocks[i].url = url;
    p->blocks[i].size = size;
    p->blocks[i].net = net_range_new();
    if (!p->blocks[i].net) { pf_close(p); return; }
  }
  p->size = size;
  fprintf(stderr, "[dts] prefetch: %.1f Mbit/s, %d concurrent ranges of %d MiB\n",
          size * 8.0 / duration / 1e6, PF_COUNT, PF_BYTES >> 20);
}

/* Zero asks the caller to use the regular reader at exactly pos. */
static int pf_read(Prefetch *p, long long pos, unsigned char *dst, int n) {
  if (pos < 0 || pos >= p->size || n <= 0) return 0;
  while (p->count) {
    PfBlock *b = &p->blocks[p->head];
    if (pos >= b->at && pos < b->at + b->len) break;
    pf_pop(p);
  }
  while (p->count < PF_COUNT) {
    long long at = p->count ? p->blocks[p->head].at + (long long)p->count * PF_BYTES : pos;
    if (at >= p->size) break;
    PfBlock *b = &p->blocks[(p->head + p->count) % PF_COUNT];
    b->at = at;
    b->len = p->size - at < PF_BYTES ? (long)(p->size - at) : PF_BYTES;
    if (pthread_create(&b->thread, NULL, pf_fetch, b)) goto fallback;
    b->running = 1;
    p->count++;
  }
  PfBlock *b = &p->blocks[p->head];
  pf_join(b);
  if (!b->data) goto fallback;
  long offset = (long)(pos - b->at);
  if (n > b->len - offset) n = (int)(b->len - offset);
  memcpy(dst, b->data + offset, n);
  return n;
fallback:
  fprintf(stderr, "[dts] prefetch unavailable, resuming regular reads\n");
  pf_close(p);
  return 0;
}
#endif

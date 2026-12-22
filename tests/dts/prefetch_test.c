#include "core/remux_prefetch.h"
#include <assert.h>
#include <unistd.h>
#include <stdatomic.h>

static long long size = (1LL << 33) + 123;
static atomic_int active, parallel;
static int fail;
NetRange *net_range_new(void) { return (NetRange *)malloc(1); }
void net_range_free(NetRange *r) { free(r); }
int net_range_get(NetRange *r, const char *url, long long start, long len,
                  unsigned char **out, long *got, long long *total, int *status, int timeout) {
  assert(url && timeout > 0);
  assert(r && start >= 0 && start + len <= size);
  if (atomic_fetch_add(&active, 1)) parallel = 1;
  usleep(10000);
  *got = len - fail;
  *total = size;
  *status = 206;
  *out = malloc(len);
  memset(*out, (int)((start / PF_BYTES) % 251), len);
  active--;
  return NR_OK;
}

int main(void) {
  Prefetch p = {0};
  const char *url = "https://example.test/movie";
  pf_open(&p, "http://127.0.0.1/movie", size, 650);
  assert(!p.size);
  pf_open(&p, url, size, 5000);
  assert(!p.size);
  pf_open(&p, url, size, 650);
  unsigned char buf[7777];
  for (long long pos = 0; pos < PF_BYTES * 6;) {
    int n = pf_read(&p, pos, buf, sizeof buf);
    assert(n > 0 && n <= (int)sizeof buf && pos % PF_BYTES + n <= PF_BYTES);
    for (int j = 0; j < n; j++) assert(buf[j] == pos / PF_BYTES);
    pos += n;
  }
  assert(parallel);
  assert(pf_read(&p, size - 12, buf, sizeof buf) == 12);
  assert(buf[0] == ((size - 12) / PF_BYTES) % 251);
  assert(!pf_read(&p, size, buf, 1));
  assert(pf_read(&p, 0, buf, 1) == 1 && !buf[0]);
  pf_close(&p);
  assert(!active);
  fail = 1;
  pf_open(&p, url, size, 650);
  assert(!pf_read(&p, 0, buf, 1) && !p.size && !active);
  pf_close(&p);
  puts("prefetch tests passed");
}

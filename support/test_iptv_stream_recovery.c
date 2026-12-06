/* End-to-end native TS recovery coordinator regression. GPL-3.0-or-later. */
#include <assert.h>
#include <stdio.h>
#include "../src/input/mpegts/iptv/iptv_stream_recovery.h"

typedef struct {
  uint8_t packets[128][IPTV_TS_SIZE];
  size_t used;
  int fail;
} output_t;

static int output(void *opaque, const uint8_t *p)
{
  output_t *o = opaque;
  if (o->fail || o->used == 128)
    return -1;
  memcpy(o->packets[o->used++], p, IPTV_TS_SIZE);
  return 0;
}

static void packet(uint8_t *p, unsigned pid, unsigned cc, int start,
                   const uint8_t *data, size_t n, int64_t pcr)
{
  assert(n && n <= 184);
  memset(p, 0xff, IPTV_TS_SIZE);
  p[0] = 0x47;
  p[1] = ((pid >> 8) & 31) | (start ? 0x40 : 0);
  p[2] = pid;
  p[3] = (n == 184 ? 0x10 : 0x30) | cc;
  if (n < 184) {
    p[4] = 183 - n;
    if (p[4]) p[5] = 0;
  }
  if (pcr >= 0) {
    assert(n <= 176);
    p[5] = 0x10;
    memset(p + 6, 0, 6);
    p[10] = 0x7e;
    iptv_ts_pcr_write(p + 6, (uint64_t)pcr);
  }
  memcpy(p + IPTV_TS_SIZE - n, data, n);
}

static void crc(uint8_t *p, size_t n)
{
  uint32_t v = iptv_psi_crc(p, n - 4);
  p[n-4] = v >> 24; p[n-3] = v >> 16;
  p[n-2] = v >> 8; p[n-1] = v;
}

static void tables(iptv_stream_recovery_t *r, unsigned cc)
{
  uint8_t p[188];
  uint8_t pat[] = {
    0,0,0xb0,13,0,1,0xc1,0,0,0,1,0xf0,0,0,0,0,0
  };
  uint8_t pmt[] = {
    0,2,0xb0,23,0,1,0xc1,0,0,
    0xe1,0,0xf0,0,0x1b,0xe1,0,0xf0,0,
    0x0f,0xe1,1,0xf0,0,0,0,0,0
  };
  crc(pat + 1, sizeof pat - 1);
  crc(pmt + 1, sizeof pmt - 1);
  packet(p, 0, cc, 1, pat, sizeof pat, -1);
  assert(!iptv_recovery_feed(r, p));
  packet(p, 4096, cc, 1, pmt, sizeof pmt, -1);
  assert(!iptv_recovery_feed(r, p));
}

static void pes(uint8_t *p, int audio, uint64_t stamp)
{
  const uint8_t header[] = {
    0,0,1,0xe0,0,0,0x80,0xc0,10,
    0x31,0,1,0,1,0x11,0,1,0,1,
    0xaa,0xbb,0xcc,0xdd
  };
  memcpy(p, header, sizeof header);
  if (audio) {
    p[3] = 0xc0;
    p[5] = sizeof header - 6;
  }
  iptv_ts_stamp_write(p + 9, stamp + 100);
  iptv_ts_stamp_write(p + 14, stamp);
}

static void media(iptv_stream_recovery_t *r, unsigned pid, unsigned cc,
                  uint64_t stamp)
{
  uint8_t p[188], h[23];
  pes(h, pid == 257, stamp);
  packet(p, pid, cc, 1, h, sizeof h, pid == 256 ? (int64_t)stamp : -1);
  assert(!iptv_recovery_feed(r, p));
}

static void test_reconnect(iptv_stream_recovery_t *r)
{
  output_t o = {0};
  uint8_t p[188], h[23], joined[23];
  uint64_t pts, dts;
  assert(!iptv_recovery_init(r, 64, 16, output, &o));
  tables(r, 0);
  assert(r->mode == IPTV_RECOVERY_ACTIVE && o.used == 2);
  media(r, 256, 3, 100000);
  media(r, 257, 4, 100500);
  assert(o.used == 2);
  media(r, 256, 4, 103600);
  assert(o.used == 4 && r->last_pcr == 100000);
  assert(!iptv_recovery_boundary(r));
  assert(r->pending && r->queue.dropped == 1 && o.used == 4);

  tables(r, 0);
  assert(r->map_confirmed && r->pending && o.used == 4);
  pes(h, 0, 90000);
  packet(p, 256, 0, 1, h, 12, 90000);
  assert(!iptv_recovery_feed(r, p));
  assert(!r->pending && r->clock_offset == 19000 && o.used == 6);
  media(r, 257, 0, 90500);
  packet(p, 256, 1, 0, h + 12, 11, -1);
  assert(!iptv_recovery_feed(r, p));
  media(r, 256, 2, 93600);
  assert(o.used == 9);
  assert((o.packets[6][3] & 15) == 4);
  assert((o.packets[7][3] & 15) == 5);
  assert((o.packets[8][3] & 15) == 5);
  assert(iptv_ts_pcr_read(o.packets[6] + 6) == 109000);
  memcpy(joined, o.packets[6] + 176, 12);
  memcpy(joined + 12, o.packets[8] + 177, 11);
  assert(!iptv_ts_stamp_read(joined + 9, 3, &pts));
  assert(!iptv_ts_stamp_read(joined + 14, 1, &dts));
  assert(pts == 109100 && dts == 109000);
  assert(!memcmp(joined + 19, h + 19, 4));
  assert(!iptv_ts_stamp_read(o.packets[7] + 179, 1, &dts));
  assert(dts == 109500);

  /* Interrupted recovery without fresh PAT/PMT or PCR is discarded. */
  assert(!iptv_recovery_boundary(r));
  media(r, 257, 0, 200000);
  assert(r->pending && o.used == 9);
  assert(!iptv_recovery_boundary(r));
  assert(r->pending && o.used == 9 && r->last_pcr == 109000);
  tables(r, 0);
  media(r, 256, 0, 210000);
  assert(!r->pending && r->clock_offset == 0);
  media(r, 256, 1, 213600);
  assert(o.used == 12 && r->last_pcr == 210000);
  iptv_recovery_destroy(r);
  puts("IPTV_STREAM_RECONNECT=PASS");
}

static void test_bypass(iptv_stream_recovery_t *r)
{
  output_t o = {0};
  uint8_t p[188], first[188], data[184] = {0};
  assert(!iptv_recovery_init(r, 8, 2, output, &o));
  packet(p, 8191, 0, 0, data, sizeof data, -1);
  memcpy(first, p, sizeof p);
  assert(!iptv_recovery_feed(r, p));
  assert(!iptv_recovery_feed(r, p));
  assert(!o.used);
  assert(!iptv_recovery_feed(r, p));
  assert(r->mode == IPTV_RECOVERY_BYPASS && o.used == 3);
  assert(!memcmp(first, o.packets[0], sizeof first));
  assert(!memcmp(first, o.packets[2], sizeof first));
  assert(!iptv_recovery_boundary(r));
  assert(!iptv_recovery_feed(r, p) && o.used == 4);
  o.fail = 1;
  assert(iptv_recovery_feed(r, p) == -1);
  assert(r->mode == IPTV_RECOVERY_FAILED);
  iptv_recovery_destroy(r);
  puts("IPTV_STREAM_BYPASS=PASS");
}

int main(void)
{
  iptv_stream_recovery_t *r = malloc(sizeof(*r));
  assert(r);
  test_reconnect(r);
  test_bypass(r);
  free(r);
  puts("IPTV_STREAM_RECOVERY=PASS");
  return 0;
}

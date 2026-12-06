/*
 * Standalone regression for the ordered PES queue.
 * GPL-3.0-or-later.
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../src/input/mpegts/iptv/iptv_pes_queue.h"

static void packet(uint8_t *p, unsigned pid, unsigned cc, int start,
                   size_t payload)
{
  assert(payload && payload <= 184);
  memset(p, 0xff, IPTV_TS_SIZE);
  p[0] = 0x47;
  p[1] = ((pid >> 8) & 31) | (start ? 0x40 : 0);
  p[2] = pid;
  p[3] = (payload == 184 ? 0x10 : 0x30) | cc;
  if (payload < 184) {
    p[4] = 183 - payload;
    if (p[4]) p[5] = 0;
  }
}

static void pes(uint8_t *p, unsigned pid, unsigned cc, unsigned len)
{
  packet(p, pid, cc, 1, 184);
  p[4] = 0; p[5] = 0; p[6] = 1;
  p[7] = 0xe0;
  p[8] = len >> 8; p[9] = len;
}

static unsigned pop_pid(iptv_pes_queue_t *q)
{
  uint8_t p[188];
  iptv_ts_packet_t t;
  assert(iptv_pes_pop(q, p) == 1);
  assert(!iptv_ts_parse(p, &t));
  return t.pid;
}

int main(void)
{
  iptv_pes_queue_t *q = malloc(sizeof(*q));
  uint8_t p[188], out[188];
  assert(q);
  assert(iptv_pes_init(q, 0) == -1);
  assert(!iptv_pes_init(q, 8));
  q->selected[256] = q->selected[257] = 1;

  /* A complete bounded PES releases without waiting for next PUSI. */
  pes(p, 256, 0, 100);
  assert(!iptv_pes_push(q, p));
  assert(iptv_pes_pop(q, out) == 1);
  assert(!memcmp(p, out, sizeof p));

  /* Interleaved PSI and audio must not overtake held video. */
  pes(p, 256, 1, 0);
  assert(!iptv_pes_push(q, p));
  packet(p, 0, 0, 1, 184);
  assert(!iptv_pes_push(q, p));
  pes(p, 257, 0, 100);
  assert(!iptv_pes_push(q, p));
  assert(!iptv_pes_pop(q, out));
  pes(p, 256, 2, 0);
  assert(!iptv_pes_push(q, p));
  assert(pop_pid(q) == 256);
  assert(pop_pid(q) == 0);
  assert(pop_pid(q) == 257);
  assert(!iptv_pes_pop(q, out));
  iptv_pes_boundary(q);
  assert(!iptv_pes_pop(q, out));
  assert(q->dropped == 1);

  /* Declared length not satisfied at next PUSI: discard old generation. */
  pes(p, 256, 5, 600);
  assert(!iptv_pes_push(q, p));
  pes(p, 256, 6, 100);
  assert(!iptv_pes_push(q, p));
  assert(pop_pid(q) == 256);
  assert(!iptv_pes_pop(q, out));
  assert(q->dropped == 2);

  /* A fragmented six-byte PES fixed header is assembled before release. */
  packet(p, 257, 3, 1, 3);
  p[185] = 0; p[186] = 0; p[187] = 1;
  assert(!iptv_pes_push(q, p));
  assert(!iptv_pes_pop(q, out));
  packet(p, 257, 4, 0, 7);
  p[181] = 0xc0; p[182] = 0; p[183] = 4;
  assert(!iptv_pes_push(q, p));
  assert(pop_pid(q) == 257);
  assert(pop_pid(q) == 257);

  /* Missing continuity invalidates an incomplete generation. */
  pes(p, 256, 7, 0);
  assert(!iptv_pes_push(q, p));
  packet(p, 256, 9, 0, 184);
  assert(!iptv_pes_push(q, p));
  assert(!iptv_pes_pop(q, out));
  assert(q->dropped == 4);

  /* Full queue must not consume the next packet. */
  pes(p, 256, 10, 0);
  assert(!iptv_pes_push(q, p));
  for (unsigned i = 0; i < 7; i++) {
    packet(p, 0, i, 1, 184);
    assert(!iptv_pes_push(q, p));
  }
  assert(q->used == 8);
  assert(iptv_pes_push(q, p) == 1);
  assert(q->used == 8);
  iptv_pes_boundary(q);
  for (unsigned i = 0; i < 7; i++)
    assert(pop_pid(q) == 0);
  assert(!iptv_pes_pop(q, out));
  assert(q->dropped == 5);
  iptv_pes_destroy(q);
  free(q);
  puts("IPTV_PES_QUEUE=PASS");
  return 0;
}

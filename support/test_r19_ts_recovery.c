/*
 * R19 MPEG-TS recovery primitives: standalone C11 regression.
 * cc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
 *    support/test_r19_ts_recovery.c -o /tmp/test_r19 && /tmp/test_r19
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../src/input/mpegts/iptv/r19_ts_recovery.h"

static void packet(uint8_t *p, unsigned pid, unsigned cc, unsigned afc)
{
  memset(p, 0xff, R19_TS_SIZE);
  p[0] = 0x47;
  p[1] = (pid >> 8) & 31;
  p[2] = pid;
  p[3] = (afc << 4) | cc;
  if (afc & 2) {
    p[4] = afc == 2 ? 183 : 1;
    p[5] = 0;
  }
}

static void stamp(uint8_t *p, unsigned prefix, uint64_t value)
{
  p[0] = (prefix << 4) | 1;
  p[1] = 0;
  p[2] = 1;
  p[3] = 0;
  p[4] = 1;
  r19_ts_stamp_write(p, value);
}

static void test_clock(void)
{
  assert(r19_ts_clock_diff(10, R19_TS_CLOCK_MASK - 9) == 20);
  assert(r19_ts_clock_diff(R19_TS_CLOCK_MASK - 9, 10) == -20);
  assert(r19_ts_clock_add(R19_TS_CLOCK_MASK, 1) == 0);
  assert(r19_ts_clock_add(0, -1) == R19_TS_CLOCK_MASK);
  assert(r19_ts_rebase(2100720, 1747920, 3600, 9000) == 356400);
  assert(r19_ts_rebase(R19_TS_CLOCK_MASK - 9, 10, 3600, 9000) == 0);
  assert(r19_ts_rebase(10000, 20000, 3600, 9000) == 0);
  assert(r19_ts_rebase(10000, 9999, 3600, 9000) == 0);
  puts("R19_CLOCK=PASS");
}

static void test_packet(void)
{
  uint8_t p[188], old[188];
  r19_ts_packet_t t;
  packet(p, 256, 3, 3);
  assert(!r19_ts_parse(p, &t));
  assert(t.pid == 256 && t.cc == 3 && t.payload_offset == 6);
  p[4] = 183;
  assert(r19_ts_parse(p, &t) == -1);
  p[4] = 255;
  assert(r19_ts_parse(p, &t) == -1);
  p[3] = 0;
  assert(r19_ts_parse(p, &t) == -1);
  packet(p, 256, 3, 2);
  assert(!r19_ts_parse(p, &t) && !t.payload);
  p[4] = 0;
  assert(r19_ts_parse(p, &t) == -1);
  packet(p, 256, 3, 3);
  p[4] = 13;
  p[5] = 0x18;
  r19_ts_pcr_write(p + 6, R19_TS_CLOCK_MASK - 10);
  r19_ts_pcr_write(p + 12, 1000);
  memcpy(old, p, sizeof p);
  assert(!r19_ts_shift_adaptation(p, 25));
  assert(r19_ts_pcr_read(p + 6) == 14);
  assert(r19_ts_pcr_read(p + 12) == 1025);
  assert((p[10] & 127) == (old[10] & 127));
  assert(p[11] == old[11] && p[17] == old[17]);
  assert(!memcmp(p + 18, old + 18, sizeof p - 18));
  p[4] = 7; /* PCR fits, OPCR does not */
  memcpy(old, p, sizeof p);
  assert(r19_ts_shift_adaptation(p, 100) == -1);
  assert(!memcmp(old, p, sizeof p));
  puts("R19_PACKET_PCR_OPCR=PASS");
}

static void test_pes(void)
{
  uint8_t p[64] = {0, 0, 1, 0xe0, 0, 0, 0x80, 0xc0, 10};
  uint8_t old[64];
  uint64_t pts, dts;
  stamp(p + 9, 3, 5000);
  stamp(p + 14, 1, 1400);
  memcpy(old, p, sizeof p);
  assert(r19_ts_shift_pes(p, 18, 12345) == 1);
  assert(!memcmp(old, p, sizeof p));
  assert(!r19_ts_shift_pes(p, sizeof p, 12345));
  assert(!r19_ts_stamp_read(p + 9, 3, &pts));
  assert(!r19_ts_stamp_read(p + 14, 1, &dts));
  assert(pts == 17345 && dts == 13745);
  assert(pts - dts == 3600);
  assert(!memcmp(old, p, 9));
  assert(!memcmp(old + 19, p + 19, sizeof p - 19));
  p[14] &= 0xfe;
  memcpy(old, p, sizeof p);
  assert(r19_ts_shift_pes(p, sizeof p, 99) == -1);
  assert(!memcmp(old, p, sizeof p));
  p[3] = 0xc0;
  p[7] = 0x80;
  p[8] = 5;
  stamp(p + 9, 2, R19_TS_CLOCK_MASK);
  assert(!r19_ts_shift_pes(p, 14, 2));
  assert(!r19_ts_stamp_read(p + 9, 2, &pts) && pts == 1);
  p[7] = 0x40;
  assert(r19_ts_shift_pes(p, sizeof p, 1) == -1);
  puts("R19_PES_TIMESTAMP=PASS");
}

static void test_cc(void)
{
  r19_ts_cc_t s = {0};
  uint8_t p[188], old[188];
  packet(p, 256, 5, 1);
  memcpy(old, p, sizeof p);
  assert(!r19_ts_cc_apply(&s, p));
  assert(!memcmp(old, p, sizeof p));
  packet(p, 257, 12, 1);
  assert(!r19_ts_cc_apply(&s, p));
  r19_ts_cc_boundary(&s);
  packet(p, 256, 4, 1);
  assert(!r19_ts_cc_apply(&s, p) && (p[3] & 15) == 6);
  packet(p, 256, 5, 1);
  assert(!r19_ts_cc_apply(&s, p) && (p[3] & 15) == 7);
  packet(p, 256, 8, 1); /* preserve an upstream gap */
  assert(!r19_ts_cc_apply(&s, p) && (p[3] & 15) == 10);
  packet(p, 256, 8, 2); /* adaptation only does not increment */
  assert(!r19_ts_cc_apply(&s, p) && (p[3] & 15) == 10);
  packet(p, 257, 1, 1);
  assert(!r19_ts_cc_apply(&s, p) && (p[3] & 15) == 13);
  r19_ts_cc_boundary(&s);
  packet(p, 256, 15, 2);
  assert(!r19_ts_cc_apply(&s, p) && (p[3] & 15) == 10);
  packet(p, 256, 0, 1);
  assert(!r19_ts_cc_apply(&s, p) && (p[3] & 15) == 11);
  packet(p, 256, 3, 3);
  p[5] = 0x80; /* respect upstream discontinuity */
  assert(!r19_ts_cc_apply(&s, p) && (p[3] & 15) == 3);
  packet(p, 8191, 14, 1);
  memcpy(old, p, sizeof p);
  assert(!r19_ts_cc_apply(&s, p));
  assert(!memcmp(old, p, sizeof p));
  puts("R19_CC_BOUNDARY=PASS");
}

int main(void)
{
  test_clock();
  test_packet();
  test_pes();
  test_cc();
  puts("R19_TS_RECOVERY_PRIMITIVES=PASS");
  return 0;
}

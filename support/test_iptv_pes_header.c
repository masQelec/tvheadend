/* Fragmented PES timestamp regression. GPL-3.0-or-later. */
#include <assert.h>
#include <stdio.h>
#include "../src/input/mpegts/iptv/iptv_pes_header.h"

static void packet(uint8_t *p, unsigned pid, unsigned cc, int start,
                   const uint8_t *data, size_t n)
{
  assert(n && n <= 184);
  memset(p, 0xff, 188);
  p[0] = 0x47;
  p[1] = ((pid >> 8) & 31) | (start ? 0x40 : 0);
  p[2] = pid;
  p[3] = (n == 184 ? 0x10 : 0x30) | cc;
  if (n < 184) {
    p[4] = 183 - n;
    if (p[4]) p[5] = 0;
  }
  memcpy(p + 188 - n, data, n);
}

static void stamp(uint8_t *p, unsigned prefix, uint64_t value)
{
  p[0] = (prefix << 4) | 1;
  iptv_ts_stamp_write(p, value);
}

int main(void)
{
  uint8_t pes[264] = {0,0,1,0xe0,0,0,0x80,0xc0,10};
  uint8_t expected[264], packets[3][188], original[3][188], other[188];
  iptv_pes_header_t h;
  uint64_t pts, dts;
  stamp(pes + 9, 3, 3000);
  stamp(pes + 14, 1, 2000);
  memcpy(expected, pes, sizeof pes);
  assert(!iptv_ts_shift_pes(expected, sizeof expected, 90000));

  /* Exercise every possible split of the 19-byte timestamp header. */
  for (size_t split = 1; split < 19; split++) {
    packet(packets[0], 256, 15, 1, pes, split);
    packet(packets[1], 256, 0, 0, pes + split, 19 - split);
    memcpy(original, packets, 2 * 188);
    iptv_pes_header_reset(&h);
    assert(iptv_pes_header_feed(&h, packets[0], 90000) == 0);
    assert(!memcmp(original, packets, 2 * 188));
    packet(other, 257, 3, 1, pes, 19);
    assert(iptv_pes_header_feed(&h, other, 90000) == 2);
    assert(iptv_pes_header_feed(&h, packets[1], 90000) == 1);
    assert(!memcmp(packets[0] + 188 - split, expected, split));
    assert(!memcmp(packets[1] + 188 - (19 - split), expected + split, 19 - split));
    assert(!memcmp(packets[0], original[0], 188 - split));
    assert(!memcmp(packets[1], original[1], 188 - (19 - split)));
  }

  /* A maximum-size header can span several packets. */
  pes[8] = 255;
  packet(packets[0], 256, 0, 1, pes, 9);
  packet(packets[1], 256, 1, 0, pes + 9, 184);
  packet(packets[2], 256, 2, 0, pes + 193, 71);
  iptv_pes_header_reset(&h);
  assert(iptv_pes_header_feed(&h, packets[0], 90000) == 0);
  assert(iptv_pes_header_feed(&h, packets[1], 90000) == 0);
  assert(iptv_pes_header_feed(&h, packets[2], 90000) == 1);
  assert(!iptv_ts_stamp_read(packets[1] + 4, 3, &pts));
  assert(!iptv_ts_stamp_read(packets[1] + 9, 1, &dts));
  assert(pts == 93000 && dts == 92000);

  /* Interrupted header must not mutate bytes. */
  pes[8] = 10;
  packet(packets[0], 256, 2, 1, pes, 12);
  packet(packets[1], 256, 4, 0, pes + 12, 7);
  memcpy(original, packets, 2 * 188);
  iptv_pes_header_reset(&h);
  assert(iptv_pes_header_feed(&h, packets[0], 100) == 0);
  assert(iptv_pes_header_feed(&h, packets[1], 100) == -1);
  assert(!memcmp(original, packets, 2 * 188));

  /* Invalid DTS marker must not partially rewrite PTS. */
  pes[14] &= 0xfe;
  packet(packets[0], 256, 2, 1, pes, 12);
  packet(packets[1], 256, 3, 0, pes + 12, 7);
  memcpy(original, packets, 2 * 188);
  iptv_pes_header_reset(&h);
  assert(iptv_pes_header_feed(&h, packets[0], 100) == 0);
  assert(iptv_pes_header_feed(&h, packets[1], 100) == -1);
  assert(!memcmp(original, packets, 2 * 188));

  puts("IPTV_PES_HEADER=PASS");
  return 0;
}

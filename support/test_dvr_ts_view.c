/* Synthetic deterministic seek/read regression, including unaligned reads. */
#include <assert.h>
#include <stdio.h>
#include <fcntl.h>
#include "../src/dvr/dvr_ts_view.h"

static void packet(uint8_t *p, unsigned pid, unsigned cc, unsigned afc)
{
  memset(p, 0xff, 188);
  p[0] = 0x47;
  p[1] = pid >> 8;
  p[2] = pid;
  p[3] = (afc << 4) | cc;
  if (afc == 2) { p[4] = 183; p[5] = 0; }
}
int main(void)
{
  char a[] = "/tmp/dvr-ts-a-XXXXXX", b[] = "/tmp/dvr-ts-b-XXXXXX";
  uint8_t raw[8*188], expected[sizeof(raw)], out[sizeof(raw)];
  uint8_t offsets[2*DVR_TS_PID_COUNT];
  int fa = mkstemp(a), fb = mkstemp(b);
  dvr_segment_t segments[] = {{fa, 4*188}, {fb, 4*188}};
  dvr_segment_view_t v;
  size_t i, n;
  assert(fa >= 0 && fb >= 0);
  assert(!unlink(a) && !unlink(b));
  packet(raw+0*188, 256, 14, 1);
  packet(raw+1*188, 257, 5, 1);
  packet(raw+2*188, 256, 15, 1);
  packet(raw+3*188, 257, 5, 2);
  packet(raw+4*188, 256, 8, 1);
  packet(raw+5*188, 257, 0, 2);
  packet(raw+6*188, 257, 1, 1);
  packet(raw+7*188, 256, 10, 1); /* preserve an existing CC gap */
  memcpy(expected, raw, sizeof(raw));
  expected[4*188+3] = 0x10;
  expected[5*188+3] = 0x25;
  expected[6*188+3] = 0x16;
  expected[7*188+3] = 0x12;
  assert(write(fa, raw, 4*188) == 4*188);
  assert(write(fb, raw+4*188, 4*188) == 4*188);
  assert(!dvr_ts_index(segments, 2, offsets));
  assert(!dvr_segment_view_init(&v, segments, 2));
  assert(dvr_ts_read(&v, offsets, out, sizeof(out)) == sizeof(out));
  assert(!memcmp(expected, out, sizeof(out)));
  for (i = sizeof(out); i-- > 0;) {
    assert(dvr_segment_view_seek(&v, i, SEEK_SET) == (int64_t)i);
    for (n = 1; n <= 7 && n <= sizeof(out)-i; n++) {
      assert(dvr_segment_view_seek(&v, i, SEEK_SET) == (int64_t)i);
      assert(dvr_ts_read(&v, offsets, out, n) == (ssize_t)n);
      assert(!memcmp(expected+i, out, n));
    }
  }
  assert(dvr_segment_view_seek(&v, 0, SEEK_SET) == 0);
  assert(!ftruncate(fb, 187));
  assert(dvr_ts_read(&v, offsets, out, sizeof(out)) == -1);
  assert(v.position == 0);
  close(fa); close(fb);
  puts("DVR_TS_VIEW=PASS");
  return 0;
}

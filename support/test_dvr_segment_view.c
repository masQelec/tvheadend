/* Standalone regression test; no recording files or devices are touched.
 * cc -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -Wall -Wextra -Werror \
 *   -std=c11 support/test_dvr_segment_view.c -o /tmp/test_dvr_segment_view
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include "../src/dvr/dvr_segment_view.h"

int main(void)
{
  char a[] = "/tmp/dvr-segment-a-XXXXXX";
  char b[] = "/tmp/dvr-segment-b-XXXXXX";
  unsigned char out[32];
  int fa = mkstemp(a), fb = mkstemp(b);
  dvr_segment_view_t v;
  dvr_segment_t segments[] = {{fa, 5}, {fb, 7}};
  assert(fa >= 0 && fb >= 0);
  assert(!unlink(a) && !unlink(b));
  assert(write(fa, "ABCDE", 5) == 5);
  assert(write(fb, "FGHIJKL", 7) == 7);
  assert(!dvr_segment_view_init(&v, segments, 2));
  assert(v.size == 12);
  assert(dvr_segment_view_read(&v, out, 8) == 8);
  assert(!memcmp(out, "ABCDEFGH", 8));
  assert(v.position == 8);
  assert(dvr_segment_view_seek(&v, -5, SEEK_CUR) == 3);
  assert(dvr_segment_view_read(&v, out, 6) == 6);
  assert(!memcmp(out, "DEFGHI", 6));
  assert(dvr_segment_view_seek(&v, -2, SEEK_END) == 10);
  assert(dvr_segment_view_read(&v, out, sizeof(out)) == 2);
  assert(!memcmp(out, "KL", 2));
  assert(dvr_segment_view_read(&v, out, sizeof(out)) == 0);
  assert(dvr_segment_view_seek(&v, -13, SEEK_END) == -1);
  assert(v.position == 12);
  assert(dvr_segment_view_seek(&v, INT64_MAX, SEEK_SET) == INT64_MAX);
  assert(dvr_segment_view_seek(&v, 1, SEEK_CUR) == -1);
  assert(dvr_segment_view_read(&v, out, 1) == 0);
  assert(dvr_segment_view_seek(&v, 4, SEEK_SET) == 4);
  assert(!ftruncate(fb, 1));
  assert(dvr_segment_view_read(&v, out, 5) == -1 && errno == EIO);
  assert(v.position == 4);
  segments[1].size = INT64_MAX;
  assert(dvr_segment_view_init(&v, segments, 2) == -1);
  segments[1].size = 0;
  assert(dvr_segment_view_init(&v, segments, 2) == -1);
  /* Sparse synthetic file: ensure offsets above FAT32's ceiling work. */
  const int64_t large = INT64_C(4294967296) + 188;
  assert(!ftruncate(fa, (off_t)large));
  assert(pwrite(fa, "XY", 2, (off_t)(large - 2)) == 2);
  assert(pwrite(fb, "Z", 1, 0) == 1);
  segments[0].size = large;
  segments[1].size = 1;
  assert(!dvr_segment_view_init(&v, segments, 2));
  assert(dvr_segment_view_seek(&v, large - 2, SEEK_SET) == large - 2);
  assert(dvr_segment_view_read(&v, out, 3) == 3);
  assert(!memcmp(out, "XYZ", 3));
  assert(dvr_segment_view_read(&v, out, 1) == 0);
  close(fa);
  close(fb);
  puts("DVR_SEGMENT_VIEW=PASS");
  return 0;
}

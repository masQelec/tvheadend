/* Immutable TS view with deterministic CC correction at arbitrary
 * byte offsets. Index construction scans the source once; callers must
 * perform it outside the global lock and not on a growing recording.
 */
#ifndef DVR_TS_VIEW_H
#define DVR_TS_VIEW_H
#include "dvr_segment_view.h"
#include "dvr_ts_cc.h"
#include <stdlib.h>

static inline int
dvr_ts_index(const dvr_segment_t *segments, size_t count, uint8_t *offsets)
{
  if (!segments || !count || !offsets || count > SIZE_MAX / DVR_TS_PID_COUNT) {
    errno = EINVAL;
    return -1;
  }
  dvr_ts_cc_t *state = calloc(1, sizeof(*state));
  uint8_t *buf = malloc(188 * 512);
  size_t i;
  int rc = -1;
  if (!state || !buf) goto done;
  for (i = 0; i < count; i++) {
    int64_t pos = 0;
    dvr_segment_view_t single;
    if (segments[i].size % 188 ||
        dvr_segment_view_init(&single, segments + i, 1)) goto done;
    dvr_ts_cc_begin(state);
    while (pos < single.size) {
      size_t n = single.size - pos > 188 * 512 ?
                 188 * 512 : (size_t)(single.size - pos);
      size_t j;
      if (dvr_segment_view_read(&single, buf, n) != (ssize_t)n) goto done;
      for (j = 0; j < n; j += 188)
        if (dvr_ts_cc_packet(state, buf + j)) goto done;
      pos += n;
    }
    memcpy(offsets + i * DVR_TS_PID_COUNT, state->offset, DVR_TS_PID_COUNT);
  }
  rc = 0;
done:
  free(state);
  free(buf);
  return rc;
}

/* Correct only CC bytes within the requested interval. For a read
 * beginning inside a TS header, obtain the missing header bytes with
 * pread through an independent view. The cursor is committed on success.
 */
static inline ssize_t
dvr_ts_read(dvr_segment_view_t *view, const uint8_t *offsets,
            void *buffer, size_t count)
{
  dvr_segment_view_t tmp = *view;
  uint8_t *out = buffer;
  int64_t pos = tmp.position, base = 0;
  ssize_t n = dvr_segment_view_read(&tmp, buffer, count);
  size_t i;
  if (n <= 0) return n;
  for (i = 0; i < view->count; i++) {
    int64_t end = base + view->segments[i].size;
    int64_t lo = pos > base ? pos : base;
    int64_t hi = tmp.position < end ? tmp.position : end;
    if (lo < hi) {
      int64_t p = lo - (lo - base) % 188;
      for (; p < hi; ) {
        if (hi - p > 3 && p + 3 >= lo) {
          uint8_t header[4];
          if (p >= lo) {
            memcpy(header, out + (size_t)(p - pos), 4);
          } else {
            dvr_segment_view_t probe = *view;
            probe.position = p;
            if (dvr_segment_view_read(&probe, header, 4) != 4) return -1;
          }
          if (header[0] != 0x47) { errno = EIO; return -1; }
          dvr_ts_cc_apply(offsets + i * DVR_TS_PID_COUNT, header);
          out[(size_t)(p + 3 - pos)] = header[3];
        }
        if (hi - p <= 188) break;
        p += 188;
      }
    }
    base = end;
    if (base >= tmp.position) break;
  }
  view->position = tmp.position;
  return n;
}
#endif

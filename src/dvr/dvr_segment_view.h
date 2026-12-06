/* Immutable, seekable view of completed MPEG-TS segments.
 * The caller supplies already authorized descriptors and retains ownership.
 * No filesystem paths, allocation, or writes occur here.
 * This layer deliberately does not normalize transport timestamps or CC.
 */
#ifndef DVR_SEGMENT_VIEW_H
#define DVR_SEGMENT_VIEW_H
#include <errno.h>
#include <stdint.h>
#include <stddef.h>
#include <sys/types.h>
#include <unistd.h>
#include <limits.h>

typedef struct {
  int fd;
  int64_t size;
} dvr_segment_t;

typedef struct {
  const dvr_segment_t *segments;
  size_t count;
  int64_t size;
  int64_t position;
} dvr_segment_view_t;

static inline int
dvr_segment_view_init(dvr_segment_view_t *view, const dvr_segment_t *segments,
              size_t count)
{
  size_t i;
  int64_t total = 0;
  if (!view || !segments || !count) {
    errno = EINVAL;
    return -1;
  }
  for (i = 0; i < count; i++) {
    if (segments[i].fd < 0 || segments[i].size <= 0 ||
        segments[i].size > INT64_MAX - total) {
      errno = EINVAL;
      return -1;
    }
    total += segments[i].size;
  }
  view->segments = segments;
  view->count = count;
  view->size = total;
  view->position = 0;
  return 0;
}

static inline int64_t
dvr_segment_view_seek(dvr_segment_view_t *view, int64_t off, int whence)
{
  int64_t base;
  switch (whence) {
  case SEEK_SET: base = 0; break;
  case SEEK_CUR: base = view->position; break;
  case SEEK_END: base = view->size; break;
  default: errno = EINVAL; return -1;
  }
  if ((off < 0 && off < -base) ||
      (off > 0 && off > INT64_MAX - base)) {
    errno = EINVAL;
    return -1;
  }
  view->position = base + off;
  return view->position;
}

/* Return EOF only at the logical end. A truncated/missing segment is an
 * error, never a request to silently skip to the next segment. An error
 * does not advance the logical cursor. Bytes copied on error are invalid.
 */
static inline ssize_t
dvr_segment_view_read(dvr_segment_view_t *view, void *buffer, size_t count)
{
  size_t i, done = 0;
  int64_t offset = view->position;
  unsigned char *out = buffer;
  if (count > (size_t)SSIZE_MAX || (count && !buffer)) {
    errno = EINVAL;
    return -1;
  }
  if (!count || offset >= view->size)
    return 0;
  for (i = 0; i < view->count && done < count; i++) {
    const dvr_segment_t *segment = &view->segments[i];
    if (offset >= segment->size) {
      offset -= segment->size;
      continue;
    }
    while (offset < segment->size && done < count) {
      size_t n = count - done;
      int64_t available = segment->size - offset;
      ssize_t r;
      if ((uint64_t)n > (uint64_t)available)
        n = (size_t)available;
      if ((int64_t)(off_t)offset != offset) {
        errno = EOVERFLOW;
        return -1;
      }
      do {
        r = pread(segment->fd, out + done, n, (off_t)offset);
      } while (r < 0 && errno == EINTR);
      if (r <= 0) {
        if (!r) errno = EIO;
        return -1;
      }
      done += (size_t)r;
      offset += r;
    }
    offset = 0;
  }
  view->position += (int64_t)done;
  return (ssize_t)done;
}
#endif

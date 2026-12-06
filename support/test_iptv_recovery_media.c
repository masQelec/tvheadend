/*
 * Exercise the production recovery primitives against a real MPEG-TS.
 * GPL-3.0-or-later.
 * Usage: test_iptv_recovery_media SOURCE OUTPUT MODE [CAPACITY]
 * MODE: normal, restart, resume, repeated
 * The simulated upstream cut occurs at packet 4480 (4 seconds in the
 * laboratory fixture). No timestamps or payload in the input are edited.
 */
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "../src/input/mpegts/iptv/iptv_stream_recovery.h"

typedef struct {
  FILE *out;
  uint64_t count;
} sink_t;

typedef struct {
  size_t max_queue, max_probe;
  uint64_t fed, first_output, max_silent, last_output_at;
  unsigned boundaries;
} metrics_t;

static int emit(void *opaque, const uint8_t *p)
{
  sink_t *s = opaque;
  if (fwrite(p, 1, IPTV_TS_SIZE, s->out) != IPTV_TS_SIZE)
    return -1;
  s->count++;
  return 0;
}

static int read_packets(iptv_stream_recovery_t *r, FILE *in,
                        uint64_t count, metrics_t *m, sink_t *s)
{
  uint8_t p[IPTV_TS_SIZE];
  size_t n;
  uint64_t i = 0, before;
  while (i < count && (n = fread(p, 1, sizeof(p), in))) {
    if (n != sizeof(p) || p[0] != 0x47)
      return -1;
    before = s->count;
    m->fed++;
    if (iptv_recovery_feed(r, p))
      return -1;
    if (r->queue.used > m->max_queue)
      m->max_queue = r->queue.used;
    if (r->probe_used > m->max_probe)
      m->max_probe = r->probe_used;
    if (s->count != before) {
      uint64_t gap = m->fed - m->last_output_at;
      if (!m->first_output)
        m->first_output = m->fed;
      if (gap > m->max_silent)
        m->max_silent = gap;
      m->last_output_at = m->fed;
    }
    i++;
  }
  return ferror(in) ? -1 : 0;
}

static int cut(iptv_stream_recovery_t *r, metrics_t *m)
{
  if (r->mode != IPTV_RECOVERY_ACTIVE || !r->have_pcr || r->pending)
    return -1;
  if (iptv_recovery_boundary(r))
    return -1;
  m->boundaries++;
  return 0;
}

int main(int argc, char **argv)
{
  iptv_stream_recovery_t *r = NULL;
  sink_t s = {0};
  metrics_t m = {0};
  FILE *in = NULL;
  char *end;
  size_t capacity = 16384;
  unsigned mode;
  int rc = 1;
  clock_t start = clock();
  int initialized = 0;

  if (argc != 4 && argc != 5)
    return 2;
  if (!strcmp(argv[3], "normal")) mode = 0;
  else if (!strcmp(argv[3], "restart")) mode = 1;
  else if (!strcmp(argv[3], "resume")) mode = 2;
  else if (!strcmp(argv[3], "repeated")) mode = 3;
  else return 2;
  if (argc == 5) {
    unsigned long v;
    errno = 0;
    v = strtoul(argv[4], &end, 10);
    if (errno || *end || v < 1024 || v > 65536)
      return 2;
    capacity = (size_t)v;
  }
  in = fopen(argv[1], "rb");
  s.out = fopen(argv[2], "wb");
  r = calloc(1, sizeof(*r));
  if (!in || !s.out || !r ||
      iptv_recovery_init(r, capacity, 1024, emit, &s))
    goto done;
  initialized = 1;

  if (mode) {
    if (read_packets(r, in, 4480, &m, &s) || m.fed != 4480 ||
        cut(r, &m))
      goto report;
    if (mode != 2 && fseek(in, 0, SEEK_SET))
      goto report;
    if (mode == 3) {
      if (read_packets(r, in, 8960, &m, &s) || m.fed != 13440 ||
          cut(r, &m) || fseek(in, 0, SEEK_SET))
        goto report;
    }
  }
  if (read_packets(r, in, UINT64_MAX, &m, &s))
    goto report;
  if (r->mode != IPTV_RECOVERY_ACTIVE || !r->have_pcr || r->pending)
    goto report;
  /* End of the fixture is treated as an interrupted live connection;
   * unresolved tails are intentionally discarded, not certified. */
  if (iptv_recovery_boundary(r) || fflush(s.out))
    goto report;
  rc = 0;

report:
  printf("MODE=%s\n", argv[3]);
  printf("RECOVERY_MODE=%u\n", r->mode);
  printf("BOUNDARIES=%u\n", m.boundaries);
  printf("INPUT_PACKETS=%" PRIu64 "\n", m.fed);
  printf("OUTPUT_PACKETS=%" PRIu64 "\n", s.count);
  printf("DROPPED_PACKETS=%" PRIu64 "\n", r->queue.dropped);
  printf("QUEUE_CAPACITY=%zu\n", capacity);
  printf("QUEUE_HIGH_WATER_PACKETS=%zu\n", m.max_queue);
  printf("PROBE_HIGH_WATER_PACKETS=%zu\n", m.max_probe);
  printf("FIRST_OUTPUT_INPUT_PACKETS=%" PRIu64 "\n", m.first_output);
  printf("MAX_INPUT_PACKETS_WITHOUT_OUTPUT=%" PRIu64 "\n", m.max_silent);
  printf("ALLOCATED_BYTES=%zu\n", sizeof(*r) +
         capacity * sizeof(iptv_pes_slot_t) + 1024 * IPTV_TS_SIZE);
  printf("CLOCK_OFFSET_90KHZ=%" PRId64 "\n", r->clock_offset);
  printf("CPU_SECONDS=%.6f\n", (double)(clock() - start) / CLOCKS_PER_SEC);
  if (!rc && m.fed != s.count + r->queue.dropped) {
    fprintf(stderr, "Packet accounting mismatch\n");
    rc = 1;
  }
done:
  if (initialized)
    iptv_recovery_destroy(r);
  free(r);
  if (in)
    fclose(in);
  if (s.out && fclose(s.out))
    rc = 1;
  printf("IPTV_RECOVERY_MEDIA=%s\n", rc ? "FAIL" : "PASS");
  return rc;
}

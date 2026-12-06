/*
 * IPTV recovery: patch a PES optional header spanning TS packets.
 * GPL-3.0-or-later.
 * The caller owns stable, writable packet storage until completion.
 * A failed or incomplete header never changes packet bytes.
 */
#ifndef TVH_IPTV_PES_HEADER_H
#define TVH_IPTV_PES_HEADER_H
#include "iptv_ts_recovery.h"
#include <string.h>

#define IPTV_PES_HEADER_MAX 264U

typedef struct {
  uint8_t bytes[IPTV_PES_HEADER_MAX];
  uint8_t *location[IPTV_PES_HEADER_MAX];
  size_t used, need;
  unsigned pid, cc, active, finished;
} iptv_pes_header_t;

static inline void
iptv_pes_header_reset(iptv_pes_header_t *h)
{
  memset(h, 0, sizeof(*h));
}

/* Return 1: complete and patched; 0: awaiting more data;
 * -1: invalid/interrupted; 2: unrelated PID or adaptation only.
 * Supply one selected PES PID, never PSI or encrypted payload.
 * Do not release or relocate any referenced packet before reset. */
static inline int
iptv_pes_header_feed(iptv_pes_header_t *h, uint8_t p[IPTV_TS_SIZE],
                     int64_t offset)
{
  iptv_ts_packet_t t;
  size_t pos;
  if (iptv_ts_parse(p, &t))
    goto invalid;
  if (h->active && t.pid != h->pid)
    return 2;
  if (t.tei || t.scrambled || (t.discontinuity && h->active))
    goto invalid;
  if (!t.payload)
    return 2;
  if (h->finished)
    goto invalid;
  if (!h->active) {
    if (!t.pusi)
      goto invalid;
    h->active = 1;
    h->pid = t.pid;
  } else if (t.pusi || t.cc != ((h->cc + 1) & 15)) {
    goto invalid;
  }
  h->cc = t.cc;
  for (pos = t.payload_offset; pos < IPTV_TS_SIZE; pos++) {
    size_t i = h->used;
    if (i >= IPTV_PES_HEADER_MAX)
      goto invalid;
    h->bytes[i] = p[pos];
    h->location[i] = &p[pos];
    h->used++;
    if (h->used == 9)
      h->need = 9U + h->bytes[8];
    if (h->need && h->used == h->need) {
      if (iptv_ts_shift_pes(h->bytes, h->used, offset))
        goto invalid;
      for (i = 0; i < h->used; i++)
        *h->location[i] = h->bytes[i];
      h->finished = 1;
      return 1;
    }
  }
  return 0;
invalid:
  iptv_pes_header_reset(h);
  return -1;
}
#endif

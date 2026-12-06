/*
 * IPTV ordered PES tail queue. GPL-3.0-or-later.
 * Standalone policy: caller supplies elementary-stream PID membership
 * from a validated PMT. No PSI parsing or timestamp rewriting here.
 * Hold each PES until its next PUSI, preserving transport packet order.
 * A reconnect discards only unresolved PES generations. The caller must
 * report the loss and must not silently repair continuity across it.
 */
#ifndef TVH_IPTV_PES_QUEUE_H
#define TVH_IPTV_PES_QUEUE_H
#include "iptv_ts_recovery.h"
#include <stdlib.h>
#include <string.h>

typedef struct {
  uint8_t packet[IPTV_TS_SIZE];
  uint64_t generation;
  unsigned pid;
  unsigned state; /* 0 ready, 1 held, 2 dropped */
} iptv_pes_slot_t;

typedef struct {
  iptv_pes_slot_t *slots;
  size_t capacity, head, used;
  uint64_t serial;
  uint64_t active[IPTV_TS_PID_COUNT];
  size_t remaining[IPTV_TS_PID_COUNT];
  uint8_t header[IPTV_TS_PID_COUNT][6];
  uint8_t header_size[IPTV_TS_PID_COUNT];
  uint8_t bounded[IPTV_TS_PID_COUNT];
  uint8_t selected[IPTV_TS_PID_COUNT];
  uint8_t last_cc[IPTV_TS_PID_COUNT];
  uint8_t have_cc[IPTV_TS_PID_COUNT];
  uint64_t dropped;
} iptv_pes_queue_t;

/* Capacity is an explicit memory/latency policy of the caller. */
static inline int
iptv_pes_init(iptv_pes_queue_t *q, size_t capacity)
{
  memset(q, 0, sizeof(*q));
  if (!capacity || capacity > SIZE_MAX / sizeof(*q->slots))
    return -1;
  q->slots = calloc(capacity, sizeof(*q->slots));
  if (!q->slots)
    return -1;
  q->capacity = capacity;
  return 0;
}

static inline void
iptv_pes_destroy(iptv_pes_queue_t *q)
{
  free(q->slots);
  memset(q, 0, sizeof(*q));
}

static inline void
iptv_pes_finish(iptv_pes_queue_t *q, unsigned pid, unsigned drop)
{
  uint64_t gen = q->active[pid];
  size_t i;
  if (!gen)
    return;
  for (i = 0; i < q->used; i++) {
    iptv_pes_slot_t *s = &q->slots[(q->head + i) % q->capacity];
    if (s->state == 1 && s->pid == pid && s->generation == gen) {
      s->state = drop ? 2 : 0;
      q->dropped += !!drop;
    }
  }
  q->active[pid] = 0;
  q->remaining[pid] = 0;
  q->header_size[pid] = q->bounded[pid] = 0;
}

/* Return 1 when full, without consuming the packet or changing state.
 * Caller must drain, or explicitly abort/restart; never silently bypass. */
static inline int
iptv_pes_push(iptv_pes_queue_t *q, const uint8_t p[IPTV_TS_SIZE])
{
  iptv_ts_packet_t t;
  iptv_pes_slot_t *s;
  unsigned pid, damaged = 0;
  if (!q->slots || iptv_ts_parse(p, &t))
    return -1;
  if (q->used == q->capacity)
    return 1;
  pid = t.pid;
  if (q->selected[pid]) {
    if (t.tei || t.scrambled || t.discontinuity ||
        (q->have_cc[pid] &&
         t.cc != ((q->last_cc[pid] + t.payload) & 15))) {
      iptv_pes_finish(q, pid, 1);
      damaged = 1;
    }
    q->last_cc[pid] = t.cc;
    q->have_cc[pid] = 1;
    if (t.payload && t.pusi && !t.tei && !t.scrambled) {
      iptv_pes_finish(q, pid, q->header_size[pid] < 6 ||
                      (q->bounded[pid] && q->remaining[pid] != 0));
      if (++q->serial == 0)
        ++q->serial;
      q->active[pid] = q->serial;
      damaged = 0;
    }
  }
  s = &q->slots[(q->head + q->used) % q->capacity];
  memcpy(s->packet, p, IPTV_TS_SIZE);
  s->pid = pid;
  s->generation = q->active[pid];
  s->state = 0;
  if (q->selected[pid] && t.payload) {
    if (damaged || !s->generation) {
      s->state = 2;
      q->dropped++;
    } else {
      s->state = 1;
    }
  } else if (q->selected[pid] && s->generation) {
    s->state = 1;
  }
  q->used++;
  if (s->state == 1 && t.payload) {
    const uint8_t *data = p + t.payload_offset;
    size_t n = IPTV_TS_SIZE - t.payload_offset;
    while (n && q->header_size[pid] < 6) {
      q->header[pid][q->header_size[pid]++] = *data++;
      n--;
      if (q->header_size[pid] == 6) {
        const uint8_t *h = q->header[pid];
        if (h[0] || h[1] || h[2] != 1) {
          iptv_pes_finish(q, pid, 1);
          return 0;
        }
        q->remaining[pid] = ((unsigned)h[4] << 8) | h[5];
        q->bounded[pid] = q->remaining[pid] != 0;
      }
    }
    if (q->bounded[pid]) {
      if (n >= q->remaining[pid])
        iptv_pes_finish(q, pid, 0);
      else
        q->remaining[pid] -= n;
    }
  }
  return 0;
}

/* Drop unresolved tails on all selected PIDs. Never join old and new
 * connection payload. Completed PES and unselected packets remain ready. */
static inline void
iptv_pes_boundary(iptv_pes_queue_t *q)
{
  unsigned pid;
  for (pid = 0; pid < IPTV_TS_PID_COUNT; pid++) {
    iptv_pes_finish(q, pid, 1);
    q->have_cc[pid] = 0;
  }
}

/* Return one ordered ready packet, skipping explicitly dropped slots. */
static inline int
iptv_pes_pop(iptv_pes_queue_t *q, uint8_t p[IPTV_TS_SIZE])
{
  while (q->used) {
    iptv_pes_slot_t *s = &q->slots[q->head];
    unsigned state = s->state;
    if (state == 1)
      return 0;
    if (state == 0)
      memcpy(p, s->packet, IPTV_TS_SIZE);
    q->head = (q->head + 1) % q->capacity;
    q->used--;
    if (state == 0)
      return 1;
  }
  return 0;
}
#endif

/*
 * Native IPTV transport recovery coordinator. GPL-3.0-or-later.
 *
 * The caller supplies aligned 188-byte TS packets, serializes calls,
 * and invokes boundary only after the previous upstream worker exits.
 * HLS must not enter this coordinator. The output callback consumes a
 * packet synchronously and returns zero on success.
 *
 * Conservative eligibility: single clear program, supported PES stream
 * types, stable PAT/PMT and a valid PCR clock. Unsupported discovery
 * falls back to original bytes; an already protected stream fails
 * explicitly rather than mixing incompatible clock domains.
 */
#ifndef TVH_IPTV_STREAM_RECOVERY_H
#define TVH_IPTV_STREAM_RECOVERY_H
#include "iptv_program_map.h"
#include "iptv_pes_queue.h"
#include "iptv_pes_header.h"

typedef int (*iptv_recovery_emit_t)(void *, const uint8_t *);

enum {
  IPTV_RECOVERY_PROBE = 0,
  IPTV_RECOVERY_ACTIVE,
  IPTV_RECOVERY_BYPASS,
  IPTV_RECOVERY_FAILED
};

typedef struct {
  iptv_pes_queue_t queue;
  iptv_ts_cc_t cc;
  iptv_program_map_t map, candidate;
  iptv_psi_section_t pat, pmt;
  uint8_t *probe;
  size_t probe_capacity, probe_used;
  unsigned mode, pending, map_confirmed, have_pcr, incoming_pcr;
  uint64_t last_pcr, first_pcr, emitted;
  int64_t clock_offset;
  iptv_recovery_emit_t emit;
  void *opaque;
} iptv_stream_recovery_t;

static inline int
iptv_recovery_init(iptv_stream_recovery_t *r, size_t capacity,
                   size_t probe_capacity, iptv_recovery_emit_t emit,
                   void *opaque)
{
  memset(r, 0, sizeof(*r));
  if (!emit || !probe_capacity || probe_capacity > capacity ||
      probe_capacity > SIZE_MAX / IPTV_TS_SIZE)
    return -1;
  if (iptv_pes_init(&r->queue, capacity))
    return -1;
  r->probe = malloc(probe_capacity * IPTV_TS_SIZE);
  if (!r->probe) {
    iptv_pes_destroy(&r->queue);
    return -1;
  }
  r->probe_capacity = probe_capacity;
  r->emit = emit;
  r->opaque = opaque;
  return 0;
}

static inline void
iptv_recovery_destroy(iptv_stream_recovery_t *r)
{
  iptv_pes_destroy(&r->queue);
  free(r->probe);
  memset(r, 0, sizeof(*r));
}

static inline int
iptv_recovery_fail(iptv_stream_recovery_t *r)
{
  r->mode = IPTV_RECOVERY_FAILED;
  return -1;
}

static inline int
iptv_recovery_emit(iptv_stream_recovery_t *r, const uint8_t *p)
{
  if (r->emit(r->opaque, p))
    return iptv_recovery_fail(r);
  r->emitted++;
  return 0;
}

static inline int
iptv_recovery_supported(const iptv_program_map_t *m)
{
  unsigned pid;
  if (!m->valid || m->pcr_pid == m->pmt_pid)
    return 0;
  for (pid = 0; pid < IPTV_TS_PID_COUNT; pid++) {
    if (!m->elementary[pid])
      continue;
    switch (m->stream_type[pid]) {
      case 0x01: case 0x02: /* MPEG video */
      case 0x03: case 0x04: /* MPEG audio */
      case 0x0f: case 0x11: /* AAC */
      case 0x10: case 0x1b: case 0x24: /* MPEG4, AVC, HEVC */
        break;
      case 0x81: /* AC-3 with explicit registration descriptor */
        if (m->private_audio[pid] != 0x6a)
          return 0;
        break;
      case 0x06: /* Explicitly identified DVB private audio */
        if (m->private_audio[pid] != 0x6a && m->private_audio[pid] != 0x7a)
          return 0;
        break;
      default:
        return 0;
    }
  }
  return 1;
}

static inline int
iptv_recovery_same_map(const iptv_program_map_t *a,
                       const iptv_program_map_t *b)
{
  return a->valid && b->valid && a->program == b->program &&
    a->pmt_pid == b->pmt_pid && a->pcr_pid == b->pcr_pid &&
    !memcmp(a->elementary, b->elementary, sizeof(a->elementary)) &&
    !memcmp(a->stream_type, b->stream_type, sizeof(a->stream_type)) &&
    !memcmp(a->private_audio, b->private_audio, sizeof(a->private_audio));
}

/* Return 1 when a complete supported PMT is available, -1 for a
 * structurally valid but unsupported map. Bad CRC/partial sections
 * are not used to change the current program. */
static inline int
iptv_recovery_map_feed(iptv_stream_recovery_t *r,
                       const uint8_t *p, const iptv_ts_packet_t *t)
{
  unsigned old_pid;
  int n;
  if (t->pid == 0) {
    n = iptv_psi_feed(&r->pat, p);
    if (n != 1)
      return 0;
    old_pid = r->candidate.pmt_pid;
    if (iptv_program_pat(&r->candidate, r->pat.bytes, r->pat.need))
      return -1;
    if (old_pid != r->candidate.pmt_pid)
      memset(&r->pmt, 0, sizeof(r->pmt));
    if (r->mode == IPTV_RECOVERY_ACTIVE &&
        (r->candidate.program != r->map.program ||
         r->candidate.pmt_pid != r->map.pmt_pid))
      return -1;
  } else if (r->candidate.program && t->pid == r->candidate.pmt_pid) {
    n = iptv_psi_feed(&r->pmt, p);
    if (n != 1)
      return 0;
    if (iptv_program_pmt(&r->candidate, r->pmt.bytes, r->pmt.need) ||
        !iptv_recovery_supported(&r->candidate))
      return -1;
    if (r->mode == IPTV_RECOVERY_ACTIVE &&
        !iptv_recovery_same_map(&r->map, &r->candidate))
      return -1;
    return 1;
  }
  return 0;
}

static inline int
iptv_recovery_pcr(const uint8_t *p, const iptv_ts_packet_t *t,
                  uint64_t *value)
{
  if (!(t->afc & 2) || !p[4] || !(p[5] & 0x10))
    return 0;
  if (p[4] < 7 || t->tei)
    return -1;
  *value = iptv_ts_pcr_read(p + 6);
  return 1;
}

static inline void
iptv_recovery_drop_generation(iptv_pes_queue_t *q, unsigned pid,
                              uint64_t generation)
{
  size_t i;
  for (i = 0; i < q->used; i++) {
    iptv_pes_slot_t *s = &q->slots[(q->head + i) % q->capacity];
    if (s->state == 0 && s->pid == pid && s->generation == generation) {
      s->state = 2;
      q->dropped++;
    }
  }
}

/* The PES queue guarantees stable storage until pop. A ready PUSI
 * may have a fragmented optional header, so patch the complete
 * header before releasing its first transport packet. */
static inline int
iptv_recovery_patch_header(iptv_stream_recovery_t *r,
                           const iptv_pes_slot_t *first)
{
  iptv_pes_header_t h;
  iptv_pes_queue_t *q = &r->queue;
  size_t i;
  iptv_pes_header_reset(&h);
  for (i = 0; i < q->used; i++) {
    iptv_pes_slot_t *s = &q->slots[(q->head + i) % q->capacity];
    int n;
    if (s->state != 0 || s->pid != first->pid ||
        s->generation != first->generation)
      continue;
    n = iptv_pes_header_feed(&h, s->packet, r->clock_offset);
    if (n == 1)
      return 0;
    if (n < 0)
      break;
  }
  return -1;
}

static inline int
iptv_recovery_drain(iptv_stream_recovery_t *r)
{
  iptv_pes_queue_t *q = &r->queue;
  uint8_t p[IPTV_TS_SIZE];
  iptv_ts_packet_t t;
  uint64_t pcr;
  int n;
  if (r->pending)
    return 0;
  while (q->used) {
    iptv_pes_slot_t *s = &q->slots[q->head];
    if (s->state == 1)
      break;
    if (s->state == 2) {
      q->head = (q->head + 1) % q->capacity;
      q->used--;
      continue;
    }
    if (iptv_ts_parse(s->packet, &t))
      return iptv_recovery_fail(r);
    if (r->clock_offset && t.pusi && t.payload && s->generation &&
        q->selected[t.pid] && iptv_recovery_patch_header(r, s)) {
      iptv_recovery_drop_generation(q, s->pid, s->generation);
      continue;
    }
    if (iptv_pes_pop(q, p) != 1)
      return iptv_recovery_fail(r);
    if (r->clock_offset &&
        (t.pid == r->map.pcr_pid || r->map.elementary[t.pid]) &&
        iptv_ts_shift_adaptation(p, r->clock_offset))
      return iptv_recovery_fail(r);
    if (iptv_ts_cc_apply(&r->cc, p))
      return iptv_recovery_fail(r);
    if (t.pid == r->map.pcr_pid) {
      n = iptv_recovery_pcr(p, &t, &pcr);
      if (n < 0)
        return iptv_recovery_fail(r);
      if (n > 0) {
        r->last_pcr = pcr;
        r->have_pcr = 1;
      }
    }
    if (iptv_recovery_emit(r, p))
      return -1;
  }
  return 0;
}

static inline int
iptv_recovery_active_packet(iptv_stream_recovery_t *r, const uint8_t *p)
{
  iptv_ts_packet_t t;
  uint64_t pcr;
  int n;
  if (iptv_ts_parse(p, &t))
    return iptv_recovery_fail(r);
  if (r->map.elementary[t.pid] && t.scrambled)
    return iptv_recovery_fail(r);
  n = iptv_recovery_map_feed(r, p, &t);
  if (n < 0)
    return iptv_recovery_fail(r);
  if (n > 0)
    r->map_confirmed = 1;
  if (r->pending && !r->incoming_pcr && t.pid == r->map.pcr_pid) {
    n = iptv_recovery_pcr(p, &t, &pcr);
    if (n < 0)
      return iptv_recovery_fail(r);
    if (n > 0) {
      r->first_pcr = pcr;
      r->incoming_pcr = 1;
    }
  }
  if (iptv_pes_push(&r->queue, p))
    return iptv_recovery_fail(r);
  if (r->pending && r->map_confirmed && r->incoming_pcr) {
    /* Clock offset is absolute for this connection, not accumulated
     * per packet. Leave a forward jump or a natural clock wrap intact.
     * A 100 ms guard after a backward PCR reset is a starting policy;
     * downstream A/V DTS continuity still requires regression testing. */
    r->clock_offset = r->have_pcr ?
      iptv_ts_rebase(r->last_pcr, r->first_pcr, 9000, 0) : 0;
    r->pending = 0;
  }
  return iptv_recovery_drain(r);
}

static inline int
iptv_recovery_bypass(iptv_stream_recovery_t *r)
{
  size_t i;
  r->mode = IPTV_RECOVERY_BYPASS;
  for (i = 0; i < r->probe_used; i++)
    if (iptv_recovery_emit(r, r->probe + i * IPTV_TS_SIZE))
      return -1;
  r->probe_used = 0;
  return 0;
}

static inline int
iptv_recovery_feed(iptv_stream_recovery_t *r, const uint8_t *p)
{
  iptv_ts_packet_t t;
  size_t i;
  int n;
  if (r->mode == IPTV_RECOVERY_FAILED)
    return -1;
  if (r->mode == IPTV_RECOVERY_ACTIVE)
    return iptv_recovery_active_packet(r, p);
  if (r->mode == IPTV_RECOVERY_BYPASS)
    return iptv_recovery_emit(r, p);
  if (r->probe_used == r->probe_capacity) {
    if (iptv_recovery_bypass(r))
      return -1;
    return iptv_recovery_emit(r, p);
  }
  memcpy(r->probe + r->probe_used++ * IPTV_TS_SIZE, p, IPTV_TS_SIZE);
  if (iptv_ts_parse(p, &t))
    return iptv_recovery_bypass(r);
  n = iptv_recovery_map_feed(r, p, &t);
  if (n < 0)
    return iptv_recovery_bypass(r);
  if (!n)
    return 0;
  r->map = r->candidate;
  memcpy(r->queue.selected, r->map.elementary, sizeof(r->queue.selected));
  r->mode = IPTV_RECOVERY_ACTIVE;
  memset(&r->candidate, 0, sizeof(r->candidate));
  memset(&r->pat, 0, sizeof(r->pat));
  memset(&r->pmt, 0, sizeof(r->pmt));
  for (i = 0; i < r->probe_used; i++)
    if (iptv_recovery_active_packet(r, r->probe + i * IPTV_TS_SIZE))
      return -1;
  r->probe_used = 0;
  return 0;
}

/* Drain only old complete units before establishing the next epoch.
 * If the interrupted connection never established a verified clock,
 * discard its entire pending queue rather than releasing mixed epochs. */
static inline int
iptv_recovery_boundary(iptv_stream_recovery_t *r)
{
  size_t i;
  if (r->mode == IPTV_RECOVERY_FAILED)
    return -1;
  if (r->mode == IPTV_RECOVERY_BYPASS)
    return 0;
  if (r->mode == IPTV_RECOVERY_PROBE)
    return iptv_recovery_bypass(r);
  iptv_pes_boundary(&r->queue);
  if (r->pending) {
    for (i = 0; i < r->queue.used; i++) {
      iptv_pes_slot_t *s = &r->queue.slots[
        (r->queue.head + i) % r->queue.capacity];
      if (s->state == 0)
        r->queue.dropped++;
    }
    r->queue.head = r->queue.used = 0;
  } else if (iptv_recovery_drain(r)) {
    return -1;
  }
  iptv_ts_cc_boundary(&r->cc);
  memset(&r->candidate, 0, sizeof(r->candidate));
  memset(&r->pat, 0, sizeof(r->pat));
  memset(&r->pmt, 0, sizeof(r->pmt));
  r->pending = 1;
  r->map_confirmed = r->incoming_pcr = 0;
  return 0;
}

#endif

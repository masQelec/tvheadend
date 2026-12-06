/*
 * IPTV native MPEG-TS recovery primitives.
 * GPL-3.0-or-later; internal helpers, not a demuxer.
 *
 * The caller must establish packet alignment, complete PES headers,
 * program/clock-domain membership and a genuine reconnect boundary.
 * These helpers never infer that lost payload can be reconstructed.
 */
#ifndef TVH_IPTV_TS_RECOVERY_H
#define TVH_IPTV_TS_RECOVERY_H

#include <stdint.h>
#include <stddef.h>

#define IPTV_TS_SIZE 188U
#define IPTV_TS_PID_COUNT 8192U
#define IPTV_TS_CLOCK_MASK ((UINT64_C(1) << 33) - 1)
#define IPTV_TS_CLOCK_HALF (UINT64_C(1) << 32)

static inline int64_t
iptv_ts_clock_diff(uint64_t a, uint64_t b)
{
  uint64_t d = (a - b) & IPTV_TS_CLOCK_MASK;
  return d >= IPTV_TS_CLOCK_HALF ?
    (int64_t)d - (int64_t)(IPTV_TS_CLOCK_MASK + 1) : (int64_t)d;
}

static inline uint64_t
iptv_ts_clock_add(uint64_t value, int64_t offset)
{
  return (value + (uint64_t)offset) & IPTV_TS_CLOCK_MASK;
}

/* Return a common 90 kHz offset for a backward clock reset.
 * Do not turn forward gaps or normal 33-bit wrap into resets.
 * The caller chooses a positive minimum step for the clock domain. */
static inline int64_t
iptv_ts_rebase(uint64_t previous, uint64_t incoming,
              unsigned minimum_step, unsigned tolerance)
{
  int64_t delta = iptv_ts_clock_diff(incoming, previous);
  if (delta >= -(int64_t)tolerance)
    return 0;
  return (int64_t)minimum_step - delta;
}

typedef struct {
  unsigned pid;
  unsigned afc;
  unsigned cc;
  unsigned pusi;
  unsigned tei;
  unsigned scrambled;
  unsigned discontinuity;
  unsigned payload;
  size_t payload_offset;
} iptv_ts_packet_t;

/* Reject malformed adaptation lengths before accessing payload/PCR. */
static inline int
iptv_ts_parse(const uint8_t p[IPTV_TS_SIZE], iptv_ts_packet_t *out)
{
  unsigned n, afc;
  if (p[0] != 0x47)
    return -1;
  afc = (p[3] >> 4) & 3;
  if (!afc)
    return -1;
  out->pid = ((p[1] & 31U) << 8) | p[2];
  out->pusi = !!(p[1] & 0x40);
  out->tei = !!(p[1] & 0x80);
  out->scrambled = !!(p[3] & 0xc0);
  out->afc = afc;
  out->cc = p[3] & 15;
  out->discontinuity = 0;
  out->payload = afc & 1;
  out->payload_offset = 4;
  if (afc & 2) {
    n = p[4];
    if (n > 183 || (afc == 3 && n > 182) ||
        (afc == 2 && n != 183))
      return -1;
    out->payload_offset = 5 + n;
    if (n)
      out->discontinuity = !!(p[5] & 0x80);
  }
  return 0;
}

/* PCR and OPCR share the same 90 kHz base; preserve their extension
 * and reserved bits. The caller supplies a validated field. */
static inline uint64_t
iptv_ts_pcr_read(const uint8_t *p)
{
  return ((uint64_t)p[0] << 25) | ((uint64_t)p[1] << 17) |
         ((uint64_t)p[2] << 9) | ((uint64_t)p[3] << 1) |
         ((uint64_t)p[4] >> 7);
}

static inline void
iptv_ts_pcr_write(uint8_t *p, uint64_t value)
{
  value &= IPTV_TS_CLOCK_MASK;
  p[0] = value >> 25;
  p[1] = value >> 17;
  p[2] = value >> 9;
  p[3] = value >> 1;
  p[4] = (p[4] & 0x7f) | ((value & 1) << 7);
}

/* Shift PCR and OPCR atomically with respect to validation. */
static inline int
iptv_ts_shift_adaptation(uint8_t p[IPTV_TS_SIZE], int64_t offset)
{
  iptv_ts_packet_t t;
  unsigned flags, need, pos;
  if (iptv_ts_parse(p, &t))
    return -1;
  if (!(t.afc & 2) || !p[4])
    return 0;
  flags = p[5];
  need = 1 + ((flags & 0x10) ? 6 : 0) +
             ((flags & 0x08) ? 6 : 0);
  if (p[4] < need)
    return -1;
  pos = 6;
  if (flags & 0x10) {
    iptv_ts_pcr_write(p + pos,
      iptv_ts_clock_add(iptv_ts_pcr_read(p + pos), offset));
    pos += 6;
  }
  if (flags & 0x08)
    iptv_ts_pcr_write(p + pos,
      iptv_ts_clock_add(iptv_ts_pcr_read(p + pos), offset));
  return 0;
}

/* A PES timestamp occupies five bytes and contains three marker bits.
 * Reject malformed markers and unexpected prefix, including PTS-only
 * headers incorrectly labelled DTS. */
static inline int
iptv_ts_stamp_read(const uint8_t *p, unsigned prefix, uint64_t *value)
{
  if ((p[0] >> 4) != prefix ||
      !(p[0] & 1) || !(p[2] & 1) || !(p[4] & 1))
    return -1;
  *value = ((uint64_t)(p[0] & 14) << 29) |
           ((uint64_t)p[1] << 22) |
           ((uint64_t)(p[2] & 254) << 14) |
           ((uint64_t)p[3] << 7) | ((uint64_t)p[4] >> 1);
  return 0;
}

static inline void
iptv_ts_stamp_write(uint8_t *p, uint64_t value)
{
  value &= IPTV_TS_CLOCK_MASK;
  p[0] = (p[0] & 0xf1) | ((value >> 29) & 14);
  p[1] = value >> 22;
  p[2] = ((value >> 14) & 254) | 1;
  p[3] = value >> 7;
  p[4] = ((value << 1) & 254) | 1;
}

/* Operate on a complete contiguous PES optional header, NOT an
 * arbitrary TS packet payload. Return 1 when more bytes are needed,
 * -1 for invalid header, 0 for success or a supported header without
 * timestamps. Never modify just one timestamp of an invalid pair. */
static inline int
iptv_ts_shift_pes(uint8_t *p, size_t size, int64_t offset)
{
  unsigned flags, need;
  uint64_t pts, dts = 0;
  if (size < 6)
    return 1;
  if (p[0] || p[1] || p[2] != 1)
    return -1;
  /* Only audio/video/private_stream_1 here: PSI and padding are not PES
   * optional headers. Other stream ids must be handled by the caller. */
  if (!((p[3] >= 0xc0 && p[3] <= 0xef) || p[3] == 0xbd))
    return -1;
  if (size < 9)
    return 1;
  if ((p[6] & 0xc0) != 0x80)
    return -1;
  flags = (p[7] >> 6) & 3;
  if (flags == 1)
    return -1;
  need = flags == 3 ? 10 : flags == 2 ? 5 : 0;
  if (p[8] < need)
    return -1;
  if (size < 9U + p[8])
    return 1;
  if (!need)
    return 0;
  if (iptv_ts_stamp_read(p + 9, flags, &pts))
    return -1;
  if (flags == 3 && iptv_ts_stamp_read(p + 14, 1, &dts))
    return -1;
  iptv_ts_stamp_write(p + 9, iptv_ts_clock_add(pts, offset));
  if (flags == 3)
    iptv_ts_stamp_write(p + 14, iptv_ts_clock_add(dts, offset));
  return 0;
}

/* Offset per PID is established ONCE at a known reconnect boundary.
 * Preserve all subsequent upstream counter increments and gaps.
 * This intentionally differs from regenerating every output CC. */
typedef struct {
  uint8_t last[IPTV_TS_PID_COUNT];
  uint8_t seen[IPTV_TS_PID_COUNT];
  uint8_t offset[IPTV_TS_PID_COUNT];
  uint8_t pending[IPTV_TS_PID_COUNT];
} iptv_ts_cc_t;

static inline void
iptv_ts_cc_boundary(iptv_ts_cc_t *s)
{
  unsigned pid;
  for (pid = 0; pid < IPTV_TS_PID_COUNT; pid++)
    s->pending[pid] = s->seen[pid];
}

static inline int
iptv_ts_cc_apply(iptv_ts_cc_t *s, uint8_t p[IPTV_TS_SIZE])
{
  iptv_ts_packet_t t;
  unsigned pid, cc;
  if (iptv_ts_parse(p, &t))
    return -1;
  pid = t.pid;
  if (pid == 8191 || t.tei)
    return 0;
  if (t.discontinuity) {
    s->seen[pid] = 0;
    s->pending[pid] = 0;
    s->offset[pid] = 0;
  }
  if (s->pending[pid]) {
    s->offset[pid] =
      (s->last[pid] + t.payload + 16 - t.cc) & 15;
    s->pending[pid] = 0;
  }
  cc = (t.cc + s->offset[pid]) & 15;
  p[3] = (p[3] & 0xf0) | cc;
  s->last[pid] = cc;
  s->seen[pid] = 1;
  return 0;
}

#endif

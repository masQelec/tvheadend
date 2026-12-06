/*
 * IPTV recovery: bounded MPEG-TS PSI section assembly and program map.
 * GPL-3.0-or-later.
 * Single-program policy: reject multi-program tables instead of applying
 * one clock offset across unrelated PCR domains.
 */
#ifndef TVH_IPTV_PROGRAM_MAP_H
#define TVH_IPTV_PROGRAM_MAP_H
#include "iptv_ts_recovery.h"
#include <string.h>

#define IPTV_PSI_MAX 1024U
typedef struct {
  uint8_t bytes[IPTV_PSI_MAX];
  size_t used, need;
  unsigned seen, cc;
} iptv_psi_section_t;

typedef struct {
  unsigned program, pmt_pid, pcr_pid, valid;
  uint8_t elementary[IPTV_TS_PID_COUNT];
  uint8_t stream_type[IPTV_TS_PID_COUNT];
  uint8_t private_audio[IPTV_TS_PID_COUNT]; /* audio identity: 0x6a AC-3, 0x7a E-AC-3 */
} iptv_program_map_t;

static inline uint32_t
iptv_psi_crc(const uint8_t *p, size_t n)
{
  uint32_t crc = UINT32_MAX;
  while (n--) {
    crc ^= (uint32_t)*p++ << 24;
    for (unsigned i = 0; i < 8; i++)
      crc = (crc << 1) ^ ((crc & UINT32_C(0x80000000)) ?
                          UINT32_C(0x04c11db7) : 0);
  }
  return crc;
}

static inline void
iptv_psi_reset(iptv_psi_section_t *s)
{
  s->used = s->need = 0;
}

/* Return 1 at a complete section, 0 while assembling, -1 if invalid.
 * Caller must consume the section before feeding another packet.
 * This intentionally handles one section per packet, sufficient only
 * for current single-section PAT/PMT. Additional sections are rejected
 * by the program map policy rather than silently merged. */
static inline int
iptv_psi_append(iptv_psi_section_t *s, const uint8_t *p, size_t n)
{
  while (n && (!s->need || s->used < s->need)) {
    if (!s->used && *p == 0xff)
      return 0;
    if (s->used >= sizeof(s->bytes))
      goto invalid;
    s->bytes[s->used++] = *p++;
    n--;
    if (s->used == 3) {
      size_t len = ((s->bytes[1] & 15U) << 8) | s->bytes[2];
      if (!(s->bytes[1] & 0x80) || len < 9 || len > 1021)
        goto invalid;
      s->need = 3 + len;
    }
  }
  if (s->need && s->used == s->need) {
    if (iptv_psi_crc(s->bytes, s->need))
      goto invalid;
    while (n--)
      if (*p++ != 0xff)
        goto invalid;
    return 1;
  }
  return 0;
invalid:
  iptv_psi_reset(s);
  return -1;
}

static inline int
iptv_psi_feed(iptv_psi_section_t *s, const uint8_t p[IPTV_TS_SIZE])
{
  iptv_ts_packet_t t;
  const uint8_t *data;
  size_t n, pointer;
  if (iptv_ts_parse(p, &t))
    goto invalid;
  if (t.tei || t.scrambled)
    goto invalid;
  if (t.discontinuity) {
    iptv_psi_reset(s);
    s->seen = 0;
  }
  if (!t.payload)
    return 0;
  if (s->seen && t.cc != ((s->cc + 1) & 15))
    iptv_psi_reset(s);
  s->seen = 1;
  s->cc = t.cc;
  data = p + t.payload_offset;
  n = IPTV_TS_SIZE - t.payload_offset;
  if (t.pusi) {
    if (!n)
      goto invalid;
    pointer = *data++;
    n--;
    if (pointer > n)
      goto invalid;
    /* A pointer completing an earlier section is not supported by this
     * narrow assembler; do not silently certify the discarded section. */
    if (s->used && s->used != s->need && pointer)
      goto invalid;
    iptv_psi_reset(s);
    data += pointer;
    n -= pointer;
  } else if (!s->used || (s->need && s->used == s->need)) {
    return 0;
  }
  return iptv_psi_append(s, data, n);
invalid:
  iptv_psi_reset(s);
  s->seen = 0;
  return -1;
}

static inline int
iptv_psi_current_single(const uint8_t *p, size_t n, unsigned table)
{
  return n >= 12 && p[0] == table &&
    (((size_t)(p[1] & 15) << 8) | p[2]) + 3 == n &&
    (p[1] & 0x80) && (p[5] & 1) &&
    p[6] == 0 && p[7] == 0 && !iptv_psi_crc(p, n);
}

static inline int
iptv_program_pat(iptv_program_map_t *m, const uint8_t *p, size_t n)
{
  unsigned program = 0, pid = 0;
  if (!iptv_psi_current_single(p, n, 0) || (n - 12) % 4)
    goto invalid;
  for (size_t i = 8; i < n - 4; i += 4) {
    unsigned candidate = ((unsigned)p[i] << 8) | p[i+1];
    if (!candidate)
      continue;
    if (program)
      goto invalid;
    program = candidate;
    pid = ((p[i+2] & 31U) << 8) | p[i+3];
    if (pid < 0x10 || pid >= 8191)
      goto invalid;
  }
  if (!program)
    goto invalid;
  if (m->program != program || m->pmt_pid != pid) {
    memset(m, 0, sizeof(*m));
    m->program = program;
    m->pmt_pid = pid;
  }
  return 0;
invalid:
  memset(m, 0, sizeof(*m));
  return -1;
}

/* Validate descriptor framing; recognize only explicit DVB audio tags.
 * Conflicting private stream identities remain unsupported. */
static inline int
iptv_program_descriptors(const uint8_t *p, size_t n, uint8_t *audio, unsigned *registered_ac3)
{
  unsigned tag;
  size_t len;
  *audio = 0;
  *registered_ac3 = 0;
  while (n) {
    if (n < 2)
      return -1;
    tag = p[0];
    len = p[1];
    if (len > n - 2)
      return -1;
    if (tag == 0x05) {
      if (len < 4)
        return -1;
      if (!memcmp(p + 2, "AC-3", 4))
        *registered_ac3 = 1;
    }
    if (tag == 0x6a || tag == 0x7a) {
      size_t required = 1;
      unsigned flags;
      if (!len)
        return -1;
      flags = p[2];
      for (unsigned bit = 0x80; bit >= 0x10; bit >>= 1)
        if (flags & bit)
          required++;
      if (tag == 0x7a)
        for (unsigned bit = 4; bit; bit >>= 1)
          if (flags & bit)
            required++;
      if (len < required || (*audio && *audio != tag))
        return -1;
      *audio = tag;
    }
    p += len + 2;
    n -= len + 2;
  }
  return 0;
}

static inline int
iptv_program_pmt(iptv_program_map_t *m, const uint8_t *p, size_t n)
{
  iptv_program_map_t next;
  size_t pos, info;
  unsigned count = 0, registered_ac3;
  uint8_t program_audio;
  if (n < 16 || !m->program || !iptv_psi_current_single(p, n, 2) ||
      (((unsigned)p[3] << 8) | p[4]) != m->program)
    goto invalid;
  memset(&next, 0, sizeof(next));
  next.program = m->program;
  next.pmt_pid = m->pmt_pid;
  next.pcr_pid = ((p[8] & 31U) << 8) | p[9];
  if (next.pcr_pid < 0x10 || next.pcr_pid >= 8191)
    goto invalid;
  pos = 12 + (((size_t)p[10] & 15U) << 8) + p[11];
  if (pos > n - 4 ||
      iptv_program_descriptors(p + 12, pos - 12, &program_audio,
                               &registered_ac3))
    goto invalid;
  while (pos < n - 4) {
    unsigned pid;
    if (n - 4 - pos < 5)
      goto invalid;
    pid = ((p[pos+1] & 31U) << 8) | p[pos+2];
    info = ((p[pos+3] & 15U) << 8) | p[pos+4];
    if (pid < 0x10 || pid >= 8191 || pid == next.pmt_pid ||
        next.elementary[pid] || info > n - 4 - pos - 5)
      goto invalid;
    if (iptv_program_descriptors(p + pos + 5, info,
                                 &next.private_audio[pid], &registered_ac3))
      goto invalid;
    if (p[pos] == 0x81) {
      if (registered_ac3 && next.private_audio[pid] == 0x7a)
        goto invalid;
      next.private_audio[pid] = registered_ac3 ? 0x6a : 0;
    } else if (p[pos] != 0x06) {
      next.private_audio[pid] = 0;
    }
    next.elementary[pid] = 1;
    next.stream_type[pid] = p[pos];
    count++;
    pos += 5 + info;
  }
  if (!count)
    goto invalid;
  next.valid = 1;
  *m = next;
  return 0;
invalid:
  m->valid = 0;
  memset(m->elementary, 0, sizeof(m->elementary));
  memset(m->stream_type, 0, sizeof(m->stream_type));
  memset(m->private_audio, 0, sizeof(m->private_audio));
  return -1;
}
#endif

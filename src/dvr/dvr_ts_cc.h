/* Deterministic MPEG-TS boundary counter adjustment.
 * A constant offset per PID preserves within-segment discontinuities.
 * Clock and payload bytes are untouched. Not a timestamp repair.
 */
#ifndef DVR_TS_CC_H
#define DVR_TS_CC_H
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <errno.h>

#define DVR_TS_SIZE 188
#define DVR_TS_PID_COUNT 8192
typedef struct {
  uint8_t last[DVR_TS_PID_COUNT];
  uint8_t known[DVR_TS_PID_COUNT];
  uint8_t offset[DVR_TS_PID_COUNT];
  uint8_t seen[DVR_TS_PID_COUNT];
} dvr_ts_cc_t;

static inline void
dvr_ts_cc_begin(dvr_ts_cc_t *state)
{
  memset(state->seen, 0, sizeof(state->seen));
  memset(state->offset, 0, sizeof(state->offset));
}

static inline int
dvr_ts_cc_packet(dvr_ts_cc_t *state, const uint8_t *p)
{
  unsigned pid, afc, cc;
  if (p[0] != 0x47) goto invalid;
  pid = ((p[1] & 31U) << 8) | p[2];
  afc = (p[3] >> 4) & 3U;
  cc = p[3] & 15U;
  if (!afc || ((afc & 2) &&
      (p[4] > 183 || (afc == 3 && p[4] == 183))))
    goto invalid;
  if (pid == 8191) return 0;
  if (!state->seen[pid]) {
    state->offset[pid] = state->known[pid] ?
      (state->last[pid] + !!(afc & 1) + 16U - cc) & 15U : 0;
    state->seen[pid] = 1;
  }
  state->last[pid] = (cc + state->offset[pid]) & 15U;
  state->known[pid] = 1;
  return 0;
invalid:
  errno = EINVAL;
  return -1;
}

/* Once offsets have been computed for an immutable segment, applying
 * them is independent of seek order and does not require mutable state.
 * 'header' is the four-byte TS header. Caller validates packet alignment.
 */
static inline void
dvr_ts_cc_apply(const uint8_t offsets[DVR_TS_PID_COUNT], uint8_t header[4])
{
  unsigned pid = ((header[1] & 31U) << 8) | header[2];
  if (pid != 8191)
    header[3] = (header[3] & 240U) |
                ((header[3] + offsets[pid]) & 15U);
}
#endif

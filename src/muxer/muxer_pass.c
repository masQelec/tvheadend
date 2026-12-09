/*
 *  tvheadend, simple muxer that just passes the input along
 *  Copyright (C) 2012 John Törnblom
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program.  If not, see <htmlui://www.gnu.org/licenses/>.
 */

#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <assert.h>
#include <sys/stat.h>

#include "tvheadend.h"
#include "streaming.h"
#include "epg.h"
#include "service.h"
#include "input/mpegts/dvb.h"
#include "muxer_pass.h"
#include "spawn.h"
#include "dvr/dvr_fat32.h"
#include "dvr/dvr_usb_storage.h"
#include "dvr/dvr_usb_secure_open.h"
#include "parsers/parsers.h"

#define PASS_PID_COUNT 8192
#define PASS_START_LIMIT (188 * 12000)
#define PASS_START_SECONDS 10
#define PASS_CLOCK_JUMP (10 * 90000)
#define PASS_CLOCK_PES_WINDOW (6 * 90000)
#define PASS_CLOCK_LOOKAHEAD (188 * 256)
/* Keep the search candidate small; grow only the loss-preserving backup.
 * Round down to a whole transport packet. */
#define PASS_START_BACKUP_MAX ((16U * 1024U * 1024U / 188U) * 188U)

typedef struct pass_muxer {
  muxer_t;

  /* File descriptor stuff */
  off_t pm_off;
  uint64_t pm_rotation_limit;
  int pm_rotation_checked;
  int64_t pm_mount_check;
  int   pm_fd;
  int   pm_ofd;
  int   pm_seekable;
  int   pm_error;
  int   pm_spawn_pid;

  /* Filename is also used for logging */
  char *pm_filename;

  /* Streaming components */
  streaming_start_t *pm_ss;
  uint16_t          *pm_pid_map;
  int8_t            *pm_pid_cc;
  uint8_t           *pm_pid_rewrite_cc;
  uint8_t           *pm_pid_buf;
  size_t             pm_pid_buf_size;
  uint8_t            pm_pid_active;
  int                pm_clock_enabled;
  int                pm_clock_pid;
  int64_t            pm_clock_pcr;
  int64_t            pm_clock_offset;
  int64_t            pm_clock_lead;
  sbuf_t             pm_clock_buffer;

  /* Bounded, file-local IPTV video startup gate. */
  int pm_start_wait;
  int pm_start_pid;
  int pm_start_hevc;
  int pm_start_codec_mismatch;
  int pm_start_codec_pending;
  int pm_start_codec_blocked;
  unsigned pm_start_sets;
  unsigned pm_start_zeros;
  int pm_start_nal;
  int pm_start_cc;
  int pm_start_pat;
  int pm_start_pmt;
  uint8_t *pm_start_buf;
  size_t pm_start_len;
  int64_t pm_start_deadline;
  uint8_t *pm_start_backup;
  size_t pm_start_backup_len;
  size_t pm_start_backup_capacity;
  int pm_start_degraded;
  int pm_start_replaying;
  uint8_t pm_start_audio[PASS_PID_COUNT / 8];
  uint8_t pm_start_audio_seen[PASS_PID_COUNT / 8];

  /* TS muxing */
  uint8_t  pm_rewrite_sdt;
  uint8_t  pm_rewrite_nit;
  uint8_t  pm_rewrite_eit;

  uint16_t pm_pmt_pid;
  uint16_t pm_src_sid;
  uint16_t pm_dst_sid;
  uint16_t pm_src_tsid;
  uint16_t pm_dst_tsid;
  uint16_t pm_src_onid;
  uint16_t pm_dst_onid;

  mpegts_psi_table_t pm_pat;
  mpegts_psi_table_t pm_pmt;
  mpegts_psi_table_t pm_sdt;
  mpegts_psi_table_t pm_nit;
  mpegts_psi_table_t pm_eit;

} pass_muxer_t;


static void
pass_muxer_write(muxer_t *m, const void *data, size_t size);

static void
pass_muxer_start_finish(pass_muxer_t *pm, int synchronized, const char *reason);

static void
pass_muxer_start_reset(pass_muxer_t *pm);

static uint16_t
pass_muxer_map_pid(const pass_muxer_t *pm, uint16_t pid)
{
  if (pm->pm_pid_map == NULL || pid >= PASS_PID_COUNT)
    return pid;
  return pm->pm_pid_map[pid];
}

static int
pass_muxer_component_match(const streaming_start_component_t *old,
                           const streaming_start_component_t *new)
{
  int audio_match;
  int index_match;
  int language_match;
  int score;

  if (old->es_type != new->es_type)
    return -1;

  audio_match = SCT_ISAUDIO(new->es_type) &&
                old->es_audio_type == new->es_audio_type;
  index_match = old->es_index == new->es_index;
  language_match = old->es_lang[0] && new->es_lang[0] &&
                   !memcmp(old->es_lang, new->es_lang,
                           sizeof(old->es_lang));

  /* Follow a real language match first. Without one, the stable component
   * index remains the primary identity; audio role breaks language ties. */
  if (language_match)
    score = 16 + (audio_match ? 4 : 0) + (index_match ? 2 : 0);
  else
    score = (index_match ? 8 : 0) + (audio_match ? 2 : 0);
  if (old->es_parent_pid && old->es_parent_pid == new->es_parent_pid)
    score++;
  return score;
}

static int
pass_muxer_stable_component(const streaming_start_component_t *ssc)
{
  return ssc->es_pid >= 0 && ssc->es_pid < PASS_PID_COUNT &&
         (SCT_ISAV(ssc->es_type) || ssc->es_type == SCT_TELETEXT ||
          ssc->es_type == SCT_DVBSUB || ssc->es_type == SCT_PCR);
}

static int
pass_muxer_pid_conflict(const streaming_start_t *ss,
                        const streaming_start_component_t *ssc,
                        uint16_t output_pid)
{
  int i;

  if (output_pid == ssc->es_pid)
    return 0;
  if (output_pid == DVB_PAT_PID || output_pid == ss->ss_pmt_pid ||
      output_pid == ss->ss_pcr_pid)
    return 1;
  for (i = 0; i < ss->ss_num_components; i++)
    if (&ss->ss_components[i] != ssc &&
        ss->ss_components[i].es_pid == output_pid)
      return 1;
  return 0;
}

static uint16_t *
pass_muxer_pid_map_create(void)
{
  uint16_t *map;
  int i;

  map = malloc(sizeof(*map) * PASS_PID_COUNT);
  if (map == NULL)
    return NULL;
  for (i = 0; i < PASS_PID_COUNT; i++)
    map[i] = i;
  return map;
}

static int
pass_muxer_pid_state_init(pass_muxer_t *pm, uint16_t *map)
{
  int8_t *cc;
  uint8_t *rewrite_cc;

  cc = malloc(PASS_PID_COUNT);
  rewrite_cc = calloc(PASS_PID_COUNT, sizeof(*rewrite_cc));
  if (cc == NULL || rewrite_cc == NULL) {
    free(cc);
    free(rewrite_cc);
    return -1;
  }
  memset(cc, -1, PASS_PID_COUNT);
  pm->pm_pid_map = map;
  pm->pm_pid_cc = cc;
  pm->pm_pid_rewrite_cc = rewrite_cc;
  return 0;
}

static int
pass_muxer_best_component(const pass_muxer_t *pm,
                          const streaming_start_component_t *new,
                          const uint8_t *used)
{
  const streaming_start_component_t *old;
  int best;
  int best_score;
  int i;
  int score;

  best = -1;
  best_score = -1;
  for (i = 0; i < pm->pm_ss->ss_num_components; i++) {
    old = &pm->pm_ss->ss_components[i];
    if (used[i] || !pass_muxer_stable_component(old))
      continue;
    score = pass_muxer_component_match(old, new);
    if (score > best_score) {
      best = i;
      best_score = score;
    }
  }
  return best;
}

static void
pass_muxer_map_component(pass_muxer_t *pm, const streaming_start_t *ss,
                         const streaming_start_component_t *new,
                         uint16_t *map, uint8_t *used, uint8_t *claimed)
{
  const streaming_start_component_t *old;
  int best;
  uint16_t output_pid;

  if (!pass_muxer_stable_component(new))
    return;
  best = pass_muxer_best_component(pm, new, used);
  if (best < 0)
    return;

  old = &pm->pm_ss->ss_components[best];
  output_pid = pass_muxer_map_pid(pm, old->es_pid);
  if (output_pid >= PASS_PID_COUNT || claimed[output_pid] ||
      pass_muxer_pid_conflict(ss, new, output_pid))
    return;

  used[best] = 1;
  claimed[output_pid] = 1;
  map[new->es_pid] = output_pid;
  if (new->es_pid == output_pid)
    return;

  pm->pm_pid_active = 1;
  pm->pm_pid_rewrite_cc[output_pid] = 1;
  tvhdebug(LS_PASS, "%s: remap input PID %d (%s) to stable PID %d",
           pm->pm_filename ?: "Pass muxer", new->es_pid,
           streaming_component_type2txt(new->es_type), output_pid);
}

static void
pass_muxer_update_pid_map(pass_muxer_t *pm, const streaming_start_t *ss)
{
  uint16_t *map;
  uint8_t *used;
  uint8_t claimed[PASS_PID_COUNT] = { 0 };
  int i;

  if (!pm->pm_seekable || !pm->m_config.u.pass.m_rewrite_pmt)
    return;

  map = pass_muxer_pid_map_create();
  if (map == NULL)
    return;

  if (pm->pm_pid_map == NULL) {
    if (pass_muxer_pid_state_init(pm, map))
      free(map);
    return;
  }

  if (pm->pm_ss == NULL) {
    free(pm->pm_pid_map);
    pm->pm_pid_map = map;
    return;
  }

  used = calloc(pm->pm_ss->ss_num_components, sizeof(*used));
  if (used == NULL) {
    free(map);
    return;
  }
  for (i = 0; i < ss->ss_num_components; i++)
    pass_muxer_map_component(pm, ss, &ss->ss_components[i], map, used, claimed);

  free(used);
  free(pm->pm_pid_map);
  pm->pm_pid_map = map;
}

static void
pass_muxer_track_cc(pass_muxer_t *pm, const uint8_t *tsb, int len, uint16_t pid)
{
  if (pm->pm_pid_cc == NULL || pid >= PASS_PID_COUNT)
    return;
  while (len >= 188) {
    pm->pm_pid_cc[pid] = tsb[3] & 0x0f;
    tsb += 188;
    len -= 188;
  }
}

static void
pass_muxer_remap_ts(pass_muxer_t *pm, uint8_t *pkt, int len,
                    uint16_t output_pid)
{
  int adaptation_control;
  int cc;
  int left;

  for (left = len; left >= 188; pkt += 188, left -= 188) {
    adaptation_control = (pkt[3] >> 4) & 0x03;
    cc = pkt[3] & 0x0f;
    if (pm->pm_pid_cc && pm->pm_pid_cc[output_pid] >= 0) {
      cc = pm->pm_pid_cc[output_pid];
      if (adaptation_control == 1 || adaptation_control == 3)
        cc = (cc + 1) & 0x0f;
      pkt[3] = (pkt[3] & 0xf0) | cc;
    }
    pkt[1] = (pkt[1] & 0xe0) | (output_pid >> 8);
    pkt[2] = output_pid & 0xff;
    if (pm->pm_pid_cc)
      pm->pm_pid_cc[output_pid] = cc;
  }
}

/*
 * Rewrite a PAT packet to only include the service included in the transport stream.
 */
static void
pass_muxer_pat_cb(mpegts_psi_table_t *mt, const uint8_t *buf, int len)
{
  pass_muxer_t *pm;
  uint8_t out[16], *ob;
  int ol, l;

  if (buf[0])
    return;

  pm = (pass_muxer_t*)mt->mt_opaque;

  memcpy(out, buf, 5 + 3);

  out[1] = 0x80;
  out[2] = 13; /* section_length (number of bytes after this field, including CRC) */
  out[3] = pm->pm_dst_tsid >> 8;
  out[4] = pm->pm_dst_tsid;
  out[7] = 0;

  out[8] = pm->pm_dst_sid >> 8;
  out[9] = pm->pm_dst_sid;
  out[10] = 0xe0 | ((pm->pm_pmt_pid & 0x1f00) >> 8);
  out[11] = pm->pm_pmt_pid & 0x00ff;

  ol = dvb_table_append_crc32(out, 12, sizeof(out));

  if (ol > 0 && (l = dvb_table_remux(mt, out, ol, &ob)) > 0) {
    pass_muxer_write((muxer_t *)pm, ob, l);
    if (!pm->pm_error)
      pm->pm_start_pat = 1;
    free(ob);
  }
}

/*
 *
 */
static void
pass_muxer_start_reject_pmt(pass_muxer_t *pm)
{
  if (!pm->pm_start_codec_pending)
    return;
  pm->pm_start_codec_pending = 0;
  pm->pm_start_codec_blocked = 1;
  pass_muxer_start_reset(pm);
  tvhwarn(LS_PASS,
          "IPTV recording: contradictory startup PMT, recovery disabled");
}

static void
pass_muxer_pmt_cb(mpegts_psi_table_t *mt, const uint8_t *buf, int len)
{
  pass_muxer_t *pm;
  uint8_t out[1024], *ob;
  uint8_t present[8192 / 8] = { 0 };
  uint16_t sid, pid;
  int l, ol, i;
  int startup_video_type = -1;
  const streaming_start_component_t *ssc;

  if (len < 12 || !(buf[5] & 1))
    return;
  memcpy(out, buf, ol = 3);
  buf += ol;
  len -= ol;

  sid = (buf[0] << 8) | buf[1];
  l = (buf[7] & 0x0f) << 8 | buf[8];

  if (l > len - 9)
    return;

  pm = (pass_muxer_t*)mt->mt_opaque;
  if (sid != pm->pm_src_sid)
    return;

  /* Do not combine a PMT with the other component generation. */
  pid = (buf[5] & 0x1f) << 8 | buf[6];
  if (pid != pm->pm_ss->ss_pcr_pid) {
    tvhdebug(LS_PASS, "%s: defer PMT: PCR PID %d != current %d",
             pm->pm_filename ?: "Pass muxer", pid, pm->pm_ss->ss_pcr_pid);
    pass_muxer_start_reject_pmt(pm);
    return;
  }

  out[ol + 0] = pm->pm_dst_sid >> 8;
  out[ol + 1] = pm->pm_dst_sid & 0xff;
  memcpy(out + ol + 2, buf + 2, 7);
  pid = (buf[5] & 0x1f) << 8 | buf[6];
  pid = pass_muxer_map_pid(pm, pid);
  out[ol + 5] = (out[ol + 5] & 0xe0) | (pid >> 8);
  out[ol + 6] = pid & 0xff;

  ol  += 9;     /* skip common descriptors */
  buf += 9 + l;
  len -= 9 + l;

  /* no common descriptors */
  out[7+3] &= 0xf0;
  out[8+3] = 0;

  while (len >= 5) {
    pid = (buf[1] & 0x1f) << 8 | buf[2];
    present[pid / 8] |= 1 << (pid % 8);
    l   = (buf[3] & 0xf) << 8 | buf[4];

    if (l > len - 5)
      return;

    if (sizeof(out) < ol + l + 5 + 4 /* crc */) {
      tvherror(LS_PASS, "PMT entry too long (%i)", l);
      return;
    }

    for (i = 0; i < pm->pm_ss->ss_num_components; i++) {
      ssc = &pm->pm_ss->ss_components[i];
      if (ssc->es_pid == pid)
        break;
    }
    if (i < pm->pm_ss->ss_num_components) {
      if (pm->pm_start_wait &&
          pid == pm->pm_start_pid)
        startup_video_type = buf[0];
      memcpy(out + ol, buf, 5 + l);
      pid = pass_muxer_map_pid(pm, pid);
      out[ol + 1] = (out[ol + 1] & 0xe0) | (pid >> 8);
      out[ol + 2] = pid & 0xff;
      ol += 5 + l;
    }

    buf += 5 + l;
    len -= 5 + l;
  }

  /* A partial overlap (for example unchanged teletext) is not sufficient.
   * Check selected ES, rather than rejecting unselected broadcast data PIDs.
   * A dedicated PCR component need not have an ES entry in the PMT. */
  for (i = 0; i < pm->pm_ss->ss_num_components; i++) {
    ssc = &pm->pm_ss->ss_components[i];
    if (ssc->es_pid < 0 || ssc->es_pid >= 8192 ||
        (!SCT_ISAV(ssc->es_type) && ssc->es_type != SCT_TELETEXT &&
         ssc->es_type != SCT_DVBSUB))
      continue;
    pid = ssc->es_pid;
    if (!(present[pid / 8] & (1 << (pid % 8)))) {
      tvhdebug(LS_PASS, "%s: defer PMT: selected PID %d is absent",
               pm->pm_filename ?: "Pass muxer", pid);
      pass_muxer_start_reject_pmt(pm);
      return;
    }
  }

  /* The PMT and streaming start may arrive in either order on a PID change. */
  if (ol == 12 || len)
    return;

  /*
   * Only a complete current PMT may authorize a startup
   * codec transition. Contradictions permanently disable
   * the special recovery path for this recording startup.
   */
  if (pm->pm_start_wait && !pm->pm_start_codec_blocked &&
      startup_video_type >= 0) {
    int expected = pm->pm_start_hevc ? 0x24 : 0x1b;
    int announced = startup_video_type == 0x24 ? SCT_HEVC :
                    startup_video_type == 0x1b ? SCT_H264 :
                    SCT_NONE;

    if (pm->pm_start_codec_pending) {
      if (announced != pm->pm_start_codec_pending)
        pass_muxer_start_reject_pmt(pm);
    } else if (startup_video_type != expected &&
               announced != SCT_NONE) {
      pm->pm_start_codec_mismatch = 1;
      if (!pm->pm_start_backup_len && !pm->pm_start_len) {
        pm->pm_start_codec_pending = announced;
        tvhdebug(LS_PASS,
                 "IPTV recording: startup codec transition pending pid=%d type=0x%02x",
                 pm->pm_start_pid, startup_video_type);
      }
    }
  }

  /* update section length */
  out[1] = (out[1] & 0xf0) | ((ol + 4 - 3) >> 8);
  out[2] = (ol + 4 - 3) & 0xff;

  ol = dvb_table_append_crc32(out, ol, sizeof(out));

  if (ol > 0 && (l = dvb_table_remux(mt, out, ol, &ob)) > 0) {
    pass_muxer_write((muxer_t *)pm, ob, l);
    if (!pm->pm_error)
      pm->pm_start_pmt = 1;
    free(ob);
  }
}

/*
 *
 */
static void
pass_muxer_sdt_cb(mpegts_psi_table_t *mt, const uint8_t *buf, int len)
{
  pass_muxer_t *pm;
  uint8_t out[1024], *ob;
  uint16_t sid;
  int l, ol;

  /* filter out the other transponders */
  if (buf[0] != 0x42)
    return;

  pm = (pass_muxer_t*)mt->mt_opaque;
  ol   = 8 + 3;
  memcpy(out, buf, ol);
  buf += ol;
  len -= ol;

  out[3] = pm->pm_dst_tsid >> 8;
  out[4] = pm->pm_dst_tsid;
  out[8] = pm->pm_dst_onid >> 8;
  out[9] = pm->pm_dst_onid;

  while (len >= 5) {
    sid = (buf[0] << 8) | buf[1];
    l = (buf[3] & 0x0f) << 8 | buf[4];
    if (l > len - 5)
      return;
    if (sid != pm->pm_src_sid) {
      buf += l + 5;
      len -= l + 5;
      continue;
    }
    if (sizeof(out) < ol + l + 5 + 4 /* crc */) {
      tvherror(LS_PASS, "SDT entry too long (%i)", l);
      return;
    }
    out[ol + 0] = pm->pm_dst_sid >> 8;
    out[ol + 1] = pm->pm_dst_sid & 0xff;
    memcpy(out + ol + 2, buf + 2, l + 3);
    /* set free CA */
    out[ol + 3] = out[ol + 3] & ~0x10;
    ol += l + 5;
    break;
  }

  /* update section length */
  out[1] = (out[1] & 0xf0) | ((ol + 4 - 3) >> 8);
  out[2] = (ol + 4 - 3) & 0xff;

  ol = dvb_table_append_crc32(out, ol, sizeof(out));

  if (ol > 0 && (l = dvb_table_remux(mt, out, ol, &ob)) > 0) {
    pass_muxer_write((muxer_t *)pm, ob, l);
    free(ob);
  }
}

/*
 *
 */
static void
pass_muxer_nit_cb(mpegts_psi_table_t *mt, const uint8_t *buf, int len)
{
  pass_muxer_t *pm;
  uint8_t out[4096], *ob, dtag;
  int l, ol, lptr, dlen;

  /* filter out the other networks */
  if (buf[0] != 0x40)
    return;

  if (len < 10)
    return;

  pm = (pass_muxer_t*)mt->mt_opaque;

  memcpy(out, buf, ol = 10);
  l = (buf[8] & 0x0f) << 8 | buf[9];
  buf += 10;
  len -= 10;

  if (pm->m_config.u.pass.m_rewrite_sid > 0) {
    out[3] = 0;
    out[4] = 1;
  }

  while (l > 1 && len > 1) {
    dtag = buf[0];
    dlen = buf[1];
    if (dtag == DVB_DESC_PRIVATE_DATA) {
      if (sizeof(out) - 32 < ol) {
        tvherror(LS_PASS, "NIT entry too long (%i)", ol);
        return;
      }
      memcpy(out + ol, buf, dlen + 2);
      ol += dlen + 2;
    }
    dlen += 2;
    buf += dlen;
    len -= dlen;
      l -= dlen;
  }
  out[8] &= 0xf0;
  out[8] |= ((ol - 10) >> 8) & 0x0f;
  out[9] = (ol - 10) & 0xff;

  if (sizeof(out) - 32 < ol) {
    tvherror(LS_PASS, "NIT entry too long (%i)", ol);
    return;
  }

  /* mux info length */
  lptr = ol;
  ol += 2;

  /* mux info */
  out[ol++] = pm->pm_dst_tsid >> 8;
  out[ol++] = pm->pm_dst_tsid;
  out[ol++] = pm->pm_dst_onid >> 8;
  out[ol++] = pm->pm_dst_onid;
  /* mux tags */
  out[ol++] = 0xf0;
  out[ol++] = 5;
  out[ol++] = DVB_DESC_SERVICE_LIST;
  out[ol++] = 3;
  out[ol++] = pm->pm_dst_sid >> 8;
  out[ol++] = pm->pm_dst_sid;
  out[ol++] = 0x11;
  /* update section length */
  out[lptr+0] = 0xf0 | (ol - lptr - 2) >> 8;
  out[lptr+1] = (ol - lptr - 2) & 0xff;

  /* update section length */
  out[1] = (out[1] & 0xf0) | ((ol + 4 - 3) >> 8);
  out[2] = (ol + 4 - 3) & 0xff;

  ol = dvb_table_append_crc32(out, ol, sizeof(out));

  if (ol > 0 && (l = dvb_table_remux(mt, out, ol, &ob)) > 0) {
    pass_muxer_write((muxer_t *)pm, ob, l);
    free(ob);
  }
}

/*
 *
 */
static void
pass_muxer_eit_cb(mpegts_psi_table_t *mt, const uint8_t *buf, int len)
{
  pass_muxer_t *pm;
  uint16_t sid;
  uint8_t *sbuf, *out;
  int olen;

  /* filter out wrong tables */
  if (buf[0] < 0x4e || buf[0] > 0x6f || len < 14)
    return;

  pm = (pass_muxer_t*)mt->mt_opaque;
  sid = (buf[3] << 8) | buf[4];

  /* TODO: set free_CA_mode bit to zero */

  sbuf = malloc(len + 4);
  memcpy(sbuf, buf, len);
  sbuf[3] = pm->pm_dst_sid >> 8;
  sbuf[4] = pm->pm_dst_sid;
  sbuf[8] = pm->pm_dst_tsid >> 8;
  sbuf[9] = pm->pm_dst_tsid;
  sbuf[10] = pm->pm_dst_onid >> 8;
  sbuf[11] = pm->pm_dst_onid;

  if (sid != pm->pm_src_sid) {
    len = 14; /* no events, just keep the SI tables consistent */
    sbuf[1] &= 0xf0;
    sbuf[1] |= ((len - 3 + 4) >> 8) & 0x0f;
    sbuf[2] = (len - 3 + 4) & 0xff;
  }

  len = dvb_table_append_crc32(sbuf, len, len + 4);
  if (len > 0 && (olen = dvb_table_remux(mt, sbuf, len, &out)) > 0) {
    pass_muxer_write((muxer_t *)pm, out, olen);
    free(out);
  }

  free(sbuf);
}

/**
 * Figure out the mime-type for the muxed data stream
 */
static const char*
pass_muxer_mime(muxer_t* m, const struct streaming_start *ss)
{
  int i;
  int has_audio;
  int has_video;
  muxer_container_type_t mc;
  const streaming_start_component_t *ssc;
  const source_info_t *si = &ss->ss_si;
  const char *mime = m->m_config.u.pass.m_mime;

  if (mime && mime[0])
    return mime;

  has_audio = 0;
  has_video = 0;

  for(i=0; i < ss->ss_num_components; i++) {
    ssc = &ss->ss_components[i];

    if(ssc->ssc_disabled)
      continue;

    has_video |= SCT_ISVIDEO(ssc->es_type);
    has_audio |= SCT_ISAUDIO(ssc->es_type);
  }

  if(si->si_type == S_MPEG_TS)
    mc = MC_MPEGTS;
  else if(si->si_type == S_MPEG_PS)
    mc = MC_MPEGPS;
  else
    mc = MC_UNKNOWN;

  if(has_video)
    return muxer_container_type2mime(mc, 1);
  else if(has_audio)
    return muxer_container_type2mime(mc, 0);
  else
    return muxer_container_type2mime(MC_UNKNOWN, 0);
}


/**
 * Generate the pmt and pat from a streaming start message
 */

/*
 * Metadata-only streaming START updates must not abandon an
 * in-progress video access-point search. Require the same ordered
 * component identities and PID mapping inputs before retaining
 * buffered transport packets.
 *
 * Resolution, aspect ratio and frame duration may become known
 * after the initial START without changing the transport map.
 */
static int
pass_muxer_start_map_matches(const streaming_start_t *old,
                             const streaming_start_t *new,
                             int codec_pid, int codec_type)
{
  const streaming_start_component_t *a, *b;
  int i;

  if (!old || !new ||
      old->ss_service_id != new->ss_service_id ||
      old->ss_pmt_pid != new->ss_pmt_pid ||
      old->ss_pcr_pid != new->ss_pcr_pid ||
      old->ss_si.si_tsid != new->ss_si.si_tsid ||
      old->ss_si.si_onid != new->ss_si.si_onid ||
      old->ss_num_components != new->ss_num_components)
    return 0;

  for (i = 0; i < old->ss_num_components; i++) {
    a = &old->ss_components[i];
    b = &new->ss_components[i];

    if (a->es_index != b->es_index ||
        a->es_pid != b->es_pid ||
        (a->es_type != b->es_type &&
         !(a->es_pid == codec_pid &&
           b->es_type == codec_type &&
           ((a->es_type == SCT_H264 && codec_type == SCT_HEVC) ||
            (a->es_type == SCT_HEVC && codec_type == SCT_H264)))) ||
        a->ssc_disabled != b->ssc_disabled ||
        a->ssc_muxer_disabled != b->ssc_muxer_disabled ||
        a->es_audio_type != b->es_audio_type ||
        a->es_parent_pid != b->es_parent_pid ||
        a->es_composition_id != b->es_composition_id ||
        a->es_ancillary_id != b->es_ancillary_id ||
        memcmp(a->es_lang, b->es_lang, sizeof(a->es_lang)))
      return 0;
  }

  return 1;
}

static int
pass_muxer_start_map_compatible(const streaming_start_t *old,
                                const streaming_start_t *new)
{
  return pass_muxer_start_map_matches(old, new, -1, SCT_NONE);
}

static int
pass_muxer_start_codec_confirmed(pass_muxer_t *pm,
                                 const streaming_start_t *ss)
{
  int i;

  if (!pm->pm_start_wait || !pm->pm_start_codec_pending ||
      pm->pm_start_codec_blocked ||
      !pass_muxer_start_map_matches(pm->pm_ss, ss,
                                    pm->pm_start_pid,
                                    pm->pm_start_codec_pending))
    return 0;

  for (i = 0; i < ss->ss_num_components; i++)
    if (ss->ss_components[i].es_pid == pm->pm_start_pid &&
        ss->ss_components[i].es_type == pm->pm_start_codec_pending &&
        !ss->ss_components[i].ssc_disabled)
      return 1;

  return 0;
}

static void
pass_muxer_write_ts_bytes(muxer_t *m, const uint8_t *src, size_t write_len);

static void
pass_muxer_write_ts(muxer_t *m, const uint8_t *p, size_t left);

static void
pass_muxer_clock_flush(pass_muxer_t *pm);

static int
pass_muxer_reconfigure(muxer_t* m, const struct streaming_start *ss)
{
  pass_muxer_t *pm = (pass_muxer_t*)m;
  const streaming_start_component_t *ssc;
  int i;
  int keep_start = pm->pm_start_wait &&
    pass_muxer_start_map_compatible(pm->pm_ss, ss);
  int recover_start = !keep_start &&
    pass_muxer_start_codec_confirmed(pm, ss);
  int had_pat = pm->pm_start_pat;
  int had_pmt = pm->pm_start_pmt;

  /*
   * Keep the original deadline, backup and access-point parser
   * state for metadata-only updates. Genuine map changes must
   * still flush with the previous generation.
   */
  if (recover_start) {
    tvhdebug(LS_PASS,
             "IPTV recording: startup codec confirmed, replaying %zu buffered bytes",
             pm->pm_start_backup_len);
  } else if (keep_start)
    tvhdebug(LS_PASS, "IPTV recording: compatible startup reconfiguration");
  else if (pm->pm_start_wait && pm->pm_ss) {
    tvhwarn(LS_PASS,
            "IPTV recording: incompatible startup reconfiguration codec_mismatch=%d backup=%zu",
            pm->pm_start_codec_mismatch,
            pm->pm_start_backup_len);
    pass_muxer_start_finish(pm, 0, "reconfigure");
  }
  pass_muxer_clock_flush(pm);
  pm->pm_clock_pid = ss->ss_pcr_pid;

  if (pm->pm_start_wait && !keep_start) {
    memset(pm->pm_start_audio, 0, sizeof(pm->pm_start_audio));
    pm->pm_start_len = 0;
    pm->pm_start_sets = pm->pm_start_zeros = 0;
    pm->pm_start_nal = 0;
    pm->pm_start_cc = -1;
    pm->pm_start_pat = pm->pm_start_pmt = 0;
    pm->pm_start_pid = -1;
    for (i = 0; i < ss->ss_num_components; i++) {
      ssc = &ss->ss_components[i];
      if (ssc->ssc_disabled || ssc->es_pid <= 0 || ssc->es_pid >= PASS_PID_COUNT)
        continue;
      if (SCT_ISAUDIO(ssc->es_type))
        pm->pm_start_audio[ssc->es_pid / 8] |= 1U << (ssc->es_pid % 8);
      if (ssc->es_type == SCT_H264 || ssc->es_type == SCT_HEVC) {
        pm->pm_start_pid = ssc->es_pid;
        pm->pm_start_hevc = ssc->es_type == SCT_HEVC;
      }
    }
    if (pm->pm_start_pid < 0)
      pm->pm_start_deadline = 0;
  }

  pm->pm_src_sid     = ss->ss_service_id;
  pm->pm_src_tsid    = ss->ss_si.si_tsid;
  pm->pm_src_onid    = ss->ss_si.si_onid;
  if (pm->m_config.u.pass.m_rewrite_sid > 0) {
    pm->pm_dst_sid   = pm->m_config.u.pass.m_rewrite_sid;
    pm->pm_dst_tsid  = 1;
    pm->pm_dst_onid  = 1;
  } else {
    pm->pm_dst_sid   = pm->pm_src_sid;
    pm->pm_dst_tsid  = pm->pm_src_tsid;
    pm->pm_dst_onid  = pm->pm_src_onid;
  }
  pm->pm_pmt_pid     = ss->ss_pmt_pid;
  pm->pm_rewrite_sdt = !!pm->m_config.u.pass.m_rewrite_sdt;
  pm->pm_rewrite_nit = !!pm->m_config.u.pass.m_rewrite_nit;
  pm->pm_rewrite_eit = !!pm->m_config.u.pass.m_rewrite_eit;

  if (!keep_start && !recover_start)
    pass_muxer_update_pid_map(pm, ss);

  for(i=0; i < ss->ss_num_components; i++) {
    ssc = &ss->ss_components[i];
    if (!SCT_ISVIDEO(ssc->es_type) && !SCT_ISAUDIO(ssc->es_type))
      continue;
    if (ssc->es_pid == DVB_SDT_PID && pm->pm_rewrite_sdt) {
      tvhwarn(LS_PASS, "SDT PID shared with A/V, rewrite disabled");
      pm->pm_rewrite_sdt = 0;
    }
    if (ssc->es_pid == DVB_NIT_PID && pm->pm_rewrite_nit) {
      tvhwarn(LS_PASS, "NIT PID shared with A/V, rewrite disabled");
      pm->pm_rewrite_nit = 0;
    }
    if (ssc->es_pid == DVB_EIT_PID && pm->pm_rewrite_eit) {
      tvhwarn(LS_PASS, "EIT PID shared with A/V, rewrite disabled");
      pm->pm_rewrite_eit = 0;
    }
  }


  if (pm->m_config.u.pass.m_rewrite_pmt) {

    if (pm->pm_ss)
      streaming_start_unref(pm->pm_ss);
    pm->pm_ss = streaming_start_copy(ss);

    /* Reset input assembly, but keep the output continuity counter. */
    dvb_table_parse_reinit_input(&pm->pm_pmt);
    pm->pm_pmt.mt_pid = pm->pm_pmt_pid;
  }

  if (recover_start) {
    uint8_t *backup = pm->pm_start_backup;

    pm->pm_start_codec_pending = 0;
    pm->pm_start_codec_mismatch = 0;
    pm->pm_start_pat = had_pat;
    pm->pm_start_pmt = had_pmt;

    if (pm->pm_start_backup_len) {
      pm->pm_start_replaying = 1;
      pass_muxer_write_ts(m, backup, pm->pm_start_backup_len);
      pm->pm_start_replaying = 0;
      if (!pm->pm_start_wait)
        free(backup);
    }
  }

  return 0;
}


/**
 * Init the passthrough muxer with streams
 */
static int
pass_muxer_init(muxer_t* m, struct streaming_start *ss, const char *name)
{
  pass_muxer_t *pm = (pass_muxer_t *)m;
  int i, videos = 0, supported = 0;

  pm->pm_clock_enabled = pm->pm_seekable && m->m_config.m_type == MC_PASS &&
    pm->pm_spawn_pid <= 0 && ss->ss_si.si_network_type &&
    !strcmp(ss->ss_si.si_network_type, "IPTV");

  /* Restrict to ordinary file recordings with a rewritten programme
   * map and exactly one supported video stream. Raw muxes and live
   * sockets keep their original byte-for-byte startup behaviour. */
  if (pm->pm_seekable && m->m_config.m_type == MC_PASS &&
      m->m_config.u.pass.m_rewrite_pat && m->m_config.u.pass.m_rewrite_pmt &&
      ss->ss_si.si_network_type && !strcmp(ss->ss_si.si_network_type, "IPTV")) {
    for (i = 0; i < ss->ss_num_components; i++) {
      const streaming_start_component_t *ssc = &ss->ss_components[i];
      if (!ssc->ssc_disabled && SCT_ISVIDEO(ssc->es_type)) {
        videos++;
        supported = ssc->es_type == SCT_H264 || ssc->es_type == SCT_HEVC;
      }
    }
    if (videos == 1 && supported) {
      pm->pm_start_buf = malloc(PASS_START_LIMIT);
      pm->pm_start_backup = malloc(PASS_START_LIMIT);
      if (!pm->pm_start_buf || !pm->pm_start_backup) {
        free(pm->pm_start_buf);
        free(pm->pm_start_backup);
        pm->pm_start_buf = pm->pm_start_backup = NULL;
        return -1;
      }
      pm->pm_start_backup_capacity = PASS_START_LIMIT;
      pm->pm_start_wait = 1;
      pm->pm_start_deadline = mclk() + sec2mono(PASS_START_SECONDS);
    }
  }
  return pass_muxer_reconfigure(m, ss);
}

/**
 * Open the spawned task on demand
 */
static int
pass_muxer_open2(pass_muxer_t *pm)
{
  const char *cmdline = pm->m_config.u.pass.m_cmdline;
  char **argv = NULL;

  pm->pm_spawn_pid = -1;
  if (cmdline && cmdline[0]) {
    argv = NULL;
    if (spawn_parse_args(&argv, 64, cmdline, NULL))
      goto error;
    if (spawn_with_passthrough(argv[0], argv, NULL, pm->pm_ofd, &pm->pm_fd, &pm->pm_spawn_pid, 1)) {
      tvherror(LS_PASS, "Unable to start pipe '%s' (wrong executable?)", cmdline);
      goto error;
    }
    spawn_free_args(argv);
  } else {
    pm->pm_fd = pm->pm_ofd;
  }
  return 0;

error:
  if (argv)
    spawn_free_args(argv);
  pm->pm_error = ENOMEM;
  return -1;
}

/**
 * Open the muxer as a stream muxer (using a non-seekable socket)
 */
static int
pass_muxer_open_stream(muxer_t *m, int fd)
{
  pass_muxer_t *pm = (pass_muxer_t*)m;

  pm->pm_off      = 0;
  pm->pm_ofd      = fd;
  pm->pm_seekable = 0;
  pm->pm_filename = strdup("Live stream");

  return pass_muxer_open2(pm);
}


/**
 * Open the file and set the file descriptor
 */
/*
 * G3BD-P54: adopt an existing file descriptor in file mode.
 *
 * This function is not called by DVR yet.
 * Descriptor ownership on success belongs to the muxer.
 */
static int
pass_muxer_open_fd(muxer_t *m, int fd, const char *filename)
{
  pass_muxer_t *pm = (pass_muxer_t *)m;
  struct stat st;
  char *name;

  if (fd < 0 || !filename)
    return -1;

  /* G3BD-P79: only adopt a regular recording file. */
  /* G3BD-P83: distinguish fstat failure from non-regular FD. */
  if (fstat(fd, &st) != 0) {
    pm->pm_error = errno;
    pm->m_errors++;
    return -1;
  }
  if (!S_ISREG(st.st_mode)) {
    errno = EINVAL;
    pm->pm_error = EINVAL;
    pm->m_errors++;
    return -1;
  }

  name = strdup(filename);
  if (!name) {
    pm->pm_error = ENOMEM;
    pm->m_errors++;
    return -1;
  }

  if (fchmod(fd, pm->m_config.m_file_permissions))
    tvhwarn(LS_PASS, "%s: Unable to change permissions -- %s",
            filename, strerror(errno));

  pm->pm_off = 0;
  pm->pm_seekable = 1;
  pm->pm_ofd = fd;
  pm->pm_filename = name;

  /*
   * G3BD-P56 ownership contract:
   * Success: muxer owns fd.
   * Failure: caller retains fd; remove all muxer references.
   */
  if (pass_muxer_open2(pm) != 0) {
    pm->pm_ofd = -1;
    pm->pm_fd = -1;
    pm->pm_seekable = 0;
    pm->pm_spawn_pid = -1;
    free(pm->pm_filename);
    pm->pm_filename = NULL;
    pm->m_errors++;
    return -1;
  }

  return 0;
}

static int
pass_muxer_open_file(muxer_t *m, const char *filename)
{
  int fd;
  pass_muxer_t *pm = (pass_muxer_t*)m;

  tvhtrace(LS_PASS, "Creating file \"%s\" with file permissions \"%o\"", filename, pm->m_config.m_file_permissions);
 
  fd = open(filename, O_WRONLY | O_CREAT | O_TRUNC, pm->m_config.m_file_permissions);

  if(fd < 0) {
    pm->pm_error = errno;
    tvherror(LS_PASS, "%s: Unable to create file, open failed -- %s",
	     filename, strerror(errno));
    pm->m_errors++;
    return -1;
  }

  /* bypass umask settings */
  if (fchmod(fd, pm->m_config.m_file_permissions))
    tvherror(LS_PASS, "%s: Unable to change permissions -- %s",
             filename, strerror(errno));

  pm->pm_off      = 0;
  pm->pm_seekable = 1;
  pm->pm_ofd      = fd;
  pm->pm_filename = strdup(filename);

  return pass_muxer_open2(pm);
}


/**
 * Write data to the file descriptor
 */
static void
pass_muxer_write_chunk(muxer_t *m, const void *data, size_t size)
{
  pass_muxer_t *pm = (pass_muxer_t*)m;
  int ret;

  if(pm->pm_error) {
    pm->m_errors++;
    return;
  } 
  
  if (pm->m_config.m_output_chunk > 0) {
    ret = tvh_write_in_chunks(pm->pm_fd, data, size, pm->m_config.m_output_chunk);
  } else {
    ret = tvh_write(pm->pm_fd, data, size);
  }

  if(ret) {
    pm->pm_error = errno;
    if (!MC_IS_EOS_ERROR(errno))
      tvherror(LS_PASS, "%s: Write failed -- %s", pm->pm_filename,
	       strerror(errno));
    else
      /* this is an end-of-streaming notification */
      m->m_eos = 1;
    m->m_errors++;
    if (pm->pm_seekable) {
      muxer_cache_update(m, pm->pm_fd, pm->pm_off, 0);
      pm->pm_off = lseek(pm->pm_fd, 0, SEEK_CUR);
    }
  } else {
    if (pm->pm_seekable)
      muxer_cache_update(m, pm->pm_fd, pm->pm_off, 0);
    pm->pm_off += size;
  }
}


/* Keep the transport stream intact across filesystem boundaries. */
static void
pass_muxer_write(muxer_t *m, const void *data, size_t size)
{
  pass_muxer_t *pm = (pass_muxer_t *)m;
  const uint8_t *bytes = data;
  size_t chunk;
  if (!m->m_rotate_fd || !pm->pm_seekable ||
      pm->pm_fd != pm->pm_ofd || pm->pm_spawn_pid > 0) {
    pass_muxer_write_chunk(m, data, size);
    return;
  }
  if (!pm->pm_error && mclk() >= pm->pm_mount_check) {
    const char *path = pm->pm_filename;
    const char *end = path && !strncmp(path, "/var/media/", 11)
      ? strchr(path + 11, '/') : NULL;
    unsigned long id;
    char mount[PATH_MAX];
    if (!end || (size_t)(end - path) >= sizeof(mount))
      goto disconnected;
    memcpy(mount, path, end - path);
    mount[end - path] = 0;
    if (dvr_usb_storage_check_mount_identity(mount, &id) != 1 ||
        !dvr_usb_secure_root_matches_id(pm->pm_fd, id))
      goto disconnected;
    pm->pm_mount_check = mclk() + sec2mono(1);
  }
  if (!pm->pm_rotation_checked) {
    if (dvr_fat32_limit_fd(pm->pm_fd, &pm->pm_rotation_limit))
      goto fail;
    pm->pm_rotation_checked = 1;
  }
  if (!pm->pm_rotation_limit) {
    pass_muxer_write_chunk(m, data, size);
    return;
  }
  while (size && !pm->pm_error) {
    if (pm->pm_off < 0 ||
        dvr_fat32_chunk(pm->pm_off, size, pm->pm_rotation_limit, &chunk))
      goto fail;
    if (!chunk) {
      int oldfd = pm->pm_fd;
      int next;
      if (fsync(oldfd)) goto fail;
      next = m->m_rotate_fd(m, oldfd, m->m_rotate_opaque);
      if (next < 0) goto fail;
      pm->pm_fd = pm->pm_ofd = next;
      pm->pm_off = 0;
      if (close(oldfd)) goto fail;
      continue;
    }
    pass_muxer_write_chunk(m, bytes, chunk);
    bytes += chunk;
    size -= chunk;
  }
  return;
disconnected:
  pm->pm_error = ENODEV;
  m->m_errors++;
  tvhwarn(LS_PASS, "Recording USB mount is no longer available");
  return;
fail:
  pm->pm_error = errno ? errno : EIO;
  m->m_errors++;
  tvherror(LS_PASS, "FAT recording segment rotation failed");
}

/**
 * Write TS packets to the file descriptor
 */
static int
pass_muxer_rewrite_enabled(const pass_muxer_t *pm)
{
  return pm->m_config.u.pass.m_rewrite_pat ||
         pm->m_config.u.pass.m_rewrite_pmt ||
         pm->pm_rewrite_sdt || pm->pm_rewrite_nit || pm->pm_rewrite_eit;
}

static int
pass_muxer_output_buffer(pass_muxer_t *pm, const uint8_t *src, size_t len)
{
  uint8_t *buf;

  if (!pm->pm_pid_active)
    return 0;
  if (pm->pm_pid_buf_size < len) {
    buf = realloc(pm->pm_pid_buf, len);
    if (buf == NULL) {
      pm->pm_error = ENOMEM;
      pm->m_errors++;
      return -1;
    }
    pm->pm_pid_buf = buf;
    pm->pm_pid_buf_size = len;
  }
  memcpy(pm->pm_pid_buf, src, len);
  return 0;
}

static int
pass_muxer_rewrite_pid(const pass_muxer_t *pm, int pid)
{
  return (pm->m_config.u.pass.m_rewrite_pat && pid == DVB_PAT_PID) ||
         (pm->m_config.u.pass.m_rewrite_pmt && pid == pm->pm_pmt_pid) ||
         (pm->pm_rewrite_sdt && pid == DVB_SDT_PID) ||
         (pm->pm_rewrite_nit && pid == DVB_NIT_PID) ||
         (pm->pm_rewrite_eit && pid == DVB_EIT_PID);
}

static void
pass_muxer_parse_tables(pass_muxer_t *pm, const uint8_t *src, int len, int pid)
{
  if (pid == DVB_PAT_PID)
    dvb_table_parse(&pm->pm_pat, "-", src, len, 1, 0, pass_muxer_pat_cb);
  else if (pid == DVB_SDT_PID)
    dvb_table_parse(&pm->pm_sdt, "-", src, len, 1, 0, pass_muxer_sdt_cb);
  else if (pid == DVB_NIT_PID)
    dvb_table_parse(&pm->pm_nit, "-", src, len, 1, 0, pass_muxer_nit_cb);
  else if (pid == DVB_EIT_PID)
    dvb_table_parse(&pm->pm_eit, "-", src, len, 1, 0, pass_muxer_eit_cb);

  if (pid == pm->pm_pmt_pid)
    dvb_table_parse(&pm->pm_pmt, "-", src, len, 1, 0, pass_muxer_pmt_cb);
}

static void
pass_muxer_flush_table(muxer_t *m, pass_muxer_t *pm, const uint8_t *pkt,
                       size_t write_len, const uint8_t *src, int len, int pid)
{
  if (write_len)
    pass_muxer_write(m, pkt, write_len);
  pass_muxer_parse_tables(pm, src, len, pid);
}

static void
pass_muxer_process_payload(pass_muxer_t *pm, const uint8_t *src, size_t offset,
                           int len, int pid)
{
  uint16_t output_pid;

  output_pid = pass_muxer_map_pid(pm, pid);
  if (output_pid != pid ||
      (pm->pm_pid_rewrite_cc && pm->pm_pid_rewrite_cc[output_pid]))
    pass_muxer_remap_ts(pm, pm->pm_pid_buf + offset, len, output_pid);
  else
    pass_muxer_track_cc(pm, src, len, output_pid);
}

static void
pass_muxer_write_ts_output(muxer_t *m, const uint8_t *src, size_t write_len)
{
  pass_muxer_t *pm = (pass_muxer_t*)m;
  int len;
  int pid;
  const uint8_t *out;
  const uint8_t *pkt;
  size_t left;
  size_t offset;

  pkt = src;
  if (pass_muxer_rewrite_enabled(pm)) {
    if (pass_muxer_output_buffer(pm, src, write_len))
      return;

    out = pm->pm_pid_active ? pm->pm_pid_buf : src;
    pkt = out;
    left = write_len;
    offset = 0;
    write_len = 0;
    while (left > 0) {
      pid = (src[1] & 0x1f) << 8 | src[2];
      len = mpegts_word_count(src, left, 0x001FFF00);
      if (pass_muxer_rewrite_pid(pm, pid)) {
        pass_muxer_flush_table(m, pm, pkt, write_len, src, len, pid);
        pkt = out + len;
        write_len = 0;
      } else {
        pass_muxer_process_payload(pm, src, offset, len, pid);
        write_len += len;
      }
      src += len;
      out += len;
      offset += len;
      left -= len;
    }
  }

  if (write_len)
    pass_muxer_write(m, pkt, write_len);
}

static int64_t
pass_clock_delta(int64_t from, int64_t to)
{
  int64_t delta = (to - from) & PTS_MASK;
  return delta > PTS_MASK / 2 ? delta - (PTS_MASK + 1) : delta;
}

static int64_t
pass_clock_pcr(const pass_muxer_t *pm, const uint8_t *p)
{
  if (((p[1] & 0x1f) << 8 | p[2]) != pm->pm_clock_pid ||
      (p[1] & 0x80) || !(p[3] & 0x20) || p[4] < 7 ||
      p[4] > 183 || !(p[5] & 0x10))
    return PTS_UNSET;
  return ((int64_t)p[6] << 25) | ((int64_t)p[7] << 17) |
         ((int64_t)p[8] << 9) | ((int64_t)p[9] << 1) | (p[10] >> 7);
}

static void
pass_clock_advance(pass_muxer_t *pm, int64_t pcr)
{
  if (pm->pm_clock_pcr != PTS_UNSET) {
    int64_t delta = pass_clock_delta(pm->pm_clock_pcr, pcr);
    if (llabs(delta) >= PASS_CLOCK_JUMP) {
      /* Keep the new clock beyond the presentation times already written. */
      pm->pm_clock_offset = (pm->pm_clock_offset + pm->pm_clock_lead +
                             30001 - delta) & PTS_MASK;
      pm->pm_clock_lead = 0;
      tvhdebug(LS_PASS, "%s: rebase recording PCR %"PRId64" to %"PRId64,
               pm->pm_filename, pm->pm_clock_pcr, pcr);
    } else {
      pm->pm_clock_lead = MAX(0, pm->pm_clock_lead - delta);
    }
  }
  pm->pm_clock_pcr = pcr;
}

/* Gather the timestamp fields of a PES, which may span TS packets. */
static int
pass_clock_pes(uint8_t *p, size_t len, uint8_t **where, uint8_t *header)
{
  uint8_t *end = p + MIN(len, PASS_CLOCK_LOOKAHEAD);
  int pid = ((p[1] & 0x1f) << 8) | p[2];
  int cc = p[3] & 15;
  int needed = 9, got = 0, offset;

  if (!(p[1] & 0x40) || !(p[3] & 0x10) ||
      ((p[3] & 0x20) && p[4] >= 183))
    return 0;
  for (; p < end; p += 188) {
    if ((((p[1] & 0x1f) << 8) | p[2]) != pid)
      continue;
    if (!(p[3] & 0x10))
      continue;
    if ((p[1] & 0x80) || (p[3] & 0xc0) ||
        (p[3] & 15) != cc || (got && (p[1] & 0x40)))
      return 0;
    cc = (cc + 1) & 15;
    offset = (p[3] & 0x20) ? 5 + p[4] : 4;
    for (; offset < 188; offset++) {
      where[got] = p + offset;
      header[got++] = p[offset];
      if (got == 9) {
        if (header[0] || header[1] || header[2] != 1 ||
            (header[6] & 0xc0) != 0x80 || !(header[7] & 0x80))
          return 0;
        needed = (header[7] & 0x40) ? 19 : 14;
        if (header[8] < needed - 9)
          return 0;
      }
      if (got == needed) {
        if ((header[9] & 0xf1) != (needed == 19 ? 0x31 : 0x21) ||
            !(header[11] & header[13] & 1) ||
            (needed == 19 && ((header[14] & 0xf1) != 0x11 ||
                             !(header[16] & header[18] & 1))))
          return 0;
        return needed;
      }
    }
  }
  return len < PASS_CLOCK_LOOKAHEAD ? -1 : 0;
}

static void
pass_clock_set_pts(uint8_t **where, int64_t ts)
{
  *where[0] = (*where[0] & 0xf1) | ((ts >> 29) & 0x0e);
  *where[1] = ts >> 22;
  *where[2] = ((ts >> 14) & 0xfe) | 1;
  *where[3] = ts >> 7;
  *where[4] = ((ts << 1) & 0xfe) | 1;
}

static int
pass_clock_confirm(const pass_muxer_t *pm, uint8_t *p, size_t len,
                   int64_t pcr, int64_t dts)
{
  uint8_t *where[19], header[19];
  size_t i;
  int pes;

  if (dts != PTS_UNSET) {
    if (llabs(pass_clock_delta(pcr, dts)) < PASS_CLOCK_PES_WINDOW)
      return 1;
    if (llabs(pass_clock_delta(pm->pm_clock_pcr, dts)) < PASS_CLOCK_PES_WINDOW)
      return 0;
  }

  for (i = 188; i < len && i < PASS_CLOCK_LOOKAHEAD; i += 188) {
    pes = pass_clock_pes(p + i, len - i, where, header);
    if (pes <= 0)
      continue;
    dts = getpts(header + (pes == 19 ? 14 : 9));
    if (llabs(pass_clock_delta(pcr, dts)) < PASS_CLOCK_PES_WINDOW)
      return 1;
    if (llabs(pass_clock_delta(pm->pm_clock_pcr, dts)) < PASS_CLOCK_PES_WINDOW)
      return 0;
  }
  return len < PASS_CLOCK_LOOKAHEAD ? -1 : 0;
}

static size_t
pass_muxer_retime(pass_muxer_t *pm, int flush)
{
  uint8_t *start = pm->pm_clock_buffer.sb_data;
  size_t len = pm->pm_clock_buffer.sb_ptr, i, j;
  int64_t pcr, next, pts, lead;
  uint8_t *where[19], header[19];
  int pes, confirmed;

  for (i = 0; i < len; i += 188) {
    uint8_t *p = start + i;
    int64_t dts = PTS_UNSET;
    pcr = pass_clock_pcr(pm, p);
    pes = pass_clock_pes(p, len - i, where, header);
    if (pes < 0 && !flush)
      break;

    if (pes > 0) {
      dts = getpts(header + (pes == 19 ? 14 : 9));
      /* Audio PES may precede the first PCR of a new epoch. */
      if (pcr == PTS_UNSET && pm->pm_clock_pcr != PTS_UNSET &&
          llabs(pass_clock_delta(pm->pm_clock_pcr, dts)) >= PASS_CLOCK_JUMP) {
        next = PTS_UNSET;
        for (j = i + 188; j < len && j - i < PASS_CLOCK_LOOKAHEAD; j += 188) {
          next = pass_clock_pcr(pm, start + j);
          if (next != PTS_UNSET)
            break;
        }
        if (next == PTS_UNSET && !flush && len - i < PASS_CLOCK_LOOKAHEAD)
          break;
        if (next != PTS_UNSET &&
            llabs(pass_clock_delta(next, dts)) < PASS_CLOCK_PES_WINDOW)
          pass_clock_advance(pm, next);
      }
    }

    if (pcr != PTS_UNSET) {
      confirmed = 1;
      if (pm->pm_clock_pcr != PTS_UNSET &&
          llabs(pass_clock_delta(pm->pm_clock_pcr, pcr)) >= PASS_CLOCK_JUMP)
        confirmed = pass_clock_confirm(pm, p, len - i, pcr, dts);
      if (confirmed < 0 && !flush)
        break;
      if (confirmed > 0)
        pass_clock_advance(pm, pcr);
      pcr = (pcr + pm->pm_clock_offset) & PTS_MASK;
      p[6] = pcr >> 25;
      p[7] = pcr >> 17;
      p[8] = pcr >> 9;
      p[9] = pcr >> 1;
      p[10] = (p[10] & 0x7f) | ((pcr & 1) << 7);
    }

    if (pes > 0) {
      pts = getpts(header + 9);
      if (pm->pm_clock_pcr != PTS_UNSET) {
        lead = pass_clock_delta(pm->pm_clock_pcr, pts);
        if (lead < PASS_CLOCK_JUMP)
          pm->pm_clock_lead = MAX(pm->pm_clock_lead, lead);
      }
      if (pm->pm_clock_offset) {
        pass_clock_set_pts(where + 9, (pts + pm->pm_clock_offset) & PTS_MASK);
        if (pes == 19)
          pass_clock_set_pts(where + 14, (dts + pm->pm_clock_offset) & PTS_MASK);
      }
    }
  }
  return i;
}

static void
pass_muxer_clock_flush(pass_muxer_t *pm)
{
  if (pm->pm_clock_buffer.sb_ptr) {
    size_t bytes = pass_muxer_retime(pm, 1);
    pass_muxer_write_ts_output((muxer_t *)pm, pm->pm_clock_buffer.sb_data, bytes);
    sbuf_cut(&pm->pm_clock_buffer, bytes);
  }
}

static void
pass_muxer_write_ts_bytes(muxer_t *m, const uint8_t *src, size_t write_len)
{
  pass_muxer_t *pm = (pass_muxer_t *)m;
  if (!pm->pm_clock_enabled) {
    pass_muxer_write_ts_output(m, src, write_len);
    return;
  }

  sbuf_append(&pm->pm_clock_buffer, src, write_len);
  size_t bytes = pass_muxer_retime(pm, 0);
  if (bytes) {
    pass_muxer_write_ts_output(m, pm->pm_clock_buffer.sb_data, bytes);
    sbuf_cut(&pm->pm_clock_buffer, bytes);
  }
}


/**
 * Write a packet directly to the file descriptor
 */
/* Scan Annex B start codes across TS packet boundaries, but never
 * across an abandoned PES. Require the parameter-set NAL types before
 * an IDR (H.264) or BLA/IDR (HEVC). This is a conservative structural
 * check, not a full decoder or parameter-set ID validation. */
static int
pass_muxer_start_scan(pass_muxer_t *pm, const uint8_t *p, size_t len)
{
  unsigned b, type, required = pm->pm_start_hevc ? 7 : 3;
  while (len--) {
    b = *p++;
    if (pm->pm_start_nal) {
      pm->pm_start_nal = 0;
      pm->pm_start_zeros = 0;
      if (b & 0x80)
        return -1;
      type = pm->pm_start_hevc ? (b >> 1) & 63 : b & 31;
      if (pm->pm_start_hevc) {
        if (type >= 32 && type <= 34)
          pm->pm_start_sets |= 1U << (type - 32);
        else if (type <= 31)
          return (type >= 16 && type <= 20 &&
                  pm->pm_start_sets == required) ? 1 : -1;
      } else {
        if (type == 7 || type == 8)
          pm->pm_start_sets |= 1U << (type - 7);
        else if (type >= 1 && type <= 5)
          return (type == 5 && pm->pm_start_sets == required) ? 1 : -1;
      }
    } else if (b == 0) {
      if (pm->pm_start_zeros < 3)
        pm->pm_start_zeros++;
    } else {
      if (b == 1 && pm->pm_start_zeros >= 2)
        pm->pm_start_nal = 1;
      pm->pm_start_zeros = 0;
    }
  }
  return 0;
}

static void
pass_muxer_start_reset(pass_muxer_t *pm)
{
  pm->pm_start_len = 0;
  pm->pm_start_sets = pm->pm_start_zeros = 0;
  pm->pm_start_nal = 0;
  pm->pm_start_cc = -1;
  memset(pm->pm_start_audio_seen, 0, sizeof(pm->pm_start_audio_seen));
}

/* The fallback preserves the original packet sequence from the start
 * of the file, except programme tables already written by the normal
 * PSI path. Do not silently lose a recording just because no suitable
 * random access point is available within the bounded search window. */
static void
pass_muxer_start_finish(pass_muxer_t *pm, int synchronized, const char *reason)
{
  const uint8_t *data = synchronized ? pm->pm_start_buf : pm->pm_start_backup;
  size_t len = synchronized ? pm->pm_start_len : pm->pm_start_backup_len;

  pm->pm_start_wait = 0;
  if (!synchronized) {
    pm->pm_start_degraded = 1;
    tvhwarn(LS_PASS, "IPTV recording: initial access point unavailable, preserving media (reason=%s backup=%zu capacity=%zu)",
            reason, pm->pm_start_backup_len, pm->pm_start_backup_capacity);
  } else {
    tvhdebug(LS_PASS, "IPTV recording: initial video access point found (backup=%zu candidate=%zu capacity=%zu)",
             pm->pm_start_backup_len, pm->pm_start_len, pm->pm_start_backup_capacity);
  }
  /* The PID rewrite path may allocate a second output buffer of the
   * supplied length. Replay in bounded, aligned chunks so a large
   * fallback does not require another equally large allocation. */
  while (len && !pm->pm_error) {
    size_t chunk = MIN(len, (size_t)(188 * 256));
    pass_muxer_write_ts_bytes((muxer_t *)pm, data, chunk);
    data += chunk;
    len -= chunk;
  }
  free(pm->pm_start_buf);
  /* The caller owns the replay input until its last packet is written. */
  if (!pm->pm_start_replaying)
    free(pm->pm_start_backup);
  pm->pm_start_buf = pm->pm_start_backup = NULL;
  pm->pm_start_len = pm->pm_start_backup_len = 0;
  pm->pm_start_backup_capacity = 0;
}

static void
pass_muxer_write_ts(muxer_t *m, const uint8_t *p, size_t left)
{
  pass_muxer_t *pm = (pass_muxer_t *)m;
  const uint8_t *payload;
  size_t off;
  int pid, afc, cc, result, start;

  if (!pm->pm_start_wait) {
    if (left)
      pass_muxer_write_ts_bytes(m, p, left);
    return;
  }
  if (left % 188) {
    pm->pm_error = EINVAL;
    m->m_errors++;
    return;
  }
  while (pm->pm_start_wait && left >= 188 && !pm->pm_error) {
    if (mclk() >= pm->pm_start_deadline) {
      pass_muxer_start_finish(pm, 0, "deadline");
      break;
    }
    if (p[0] != 0x47 || (p[1] & 0x80) || (p[3] & 0xc0)) {
      pass_muxer_start_reset(pm);
      goto next;
    }
    pid = ((p[1] & 0x1f) << 8) | p[2];
    /* Write only programme tables while seeking. They use the normal
     * rewrite path and are never duplicated in the candidate buffer. */
    if (pid == DVB_PAT_PID || pid == pm->pm_pmt_pid ||
        (pid == DVB_SDT_PID && !pm->pm_start_backup_len &&
         pid != pm->pm_start_pid &&
         !(pm->pm_start_audio[pid / 8] & (1U << (pid % 8))))) {
      pass_muxer_write_ts_bytes(m, p, 188);
      goto next;
    }
    if (!pm->pm_start_replaying) {
      if (pm->pm_start_backup_len > pm->pm_start_backup_capacity - 188) {
        size_t capacity = MIN(pm->pm_start_backup_capacity * 2,
                              (size_t)PASS_START_BACKUP_MAX);
        uint8_t *backup;
        if (capacity <= pm->pm_start_backup_capacity) {
          pass_muxer_start_finish(pm, 0, "capacity");
          break;
        }
        backup = realloc(pm->pm_start_backup, capacity);
        if (!backup) {
          /* realloc failure preserves the old allocation. Flush it and
           * let the normal write path consume the current packet once. */
          pass_muxer_start_finish(pm, 0, "allocation");
          break;
        }
        pm->pm_start_backup = backup;
        pm->pm_start_backup_capacity = capacity;
        tvhdebug(LS_PASS, "IPTV recording: startup backup grown to %zu bytes",
                 capacity);
      }
      memcpy(pm->pm_start_backup + pm->pm_start_backup_len, p, 188);
      pm->pm_start_backup_len += 188;
    }
    if (pm->pm_start_codec_pending ||
        pm->pm_start_codec_blocked)
      goto next;
    if (pid != pm->pm_start_pid) {
      if (pm->pm_start_len) {
        unsigned bit = 1U << (pid % 8);
        if (pm->pm_start_audio[pid / 8] & bit) {
          if (p[1] & 0x40)
            pm->pm_start_audio_seen[pid / 8] |= bit;
          if (!(pm->pm_start_audio_seen[pid / 8] & bit))
            goto next;
        }
        if (pm->pm_start_len > PASS_START_LIMIT - 188)
          pass_muxer_start_reset(pm);
        else {
          memcpy(pm->pm_start_buf + pm->pm_start_len, p, 188);
          pm->pm_start_len += 188;
        }
      }
      goto next;
    }
    afc = (p[3] >> 4) & 3;
    cc = p[3] & 15;
    start = !!(p[1] & 0x40);
    if (afc == 0) {
      pass_muxer_start_reset(pm);
      goto next;
    }
    if ((afc & 2) && (p[4] > 183 ||
        (p[4] && (p[5] & 0x80))))
      pass_muxer_start_reset(pm);
    if (!(afc & 1)) {
      if (pm->pm_start_len && pm->pm_start_len <= PASS_START_LIMIT - 188) {
        memcpy(pm->pm_start_buf + pm->pm_start_len, p, 188);
        pm->pm_start_len += 188;
      }
      goto next;
    }
    off = 4;
    if (afc & 2)
      off += 1 + p[4];
    if (off >= 188) {
      pass_muxer_start_reset(pm);
      goto next;
    }
    payload = p + off;
    if (start) {
      /* A parameter-set-only PES may precede the IDR PES. Preserve the
       * candidate across valid consecutive video PES boundaries. */
      if (!pm->pm_start_len || cc != ((pm->pm_start_cc + 1) & 15))
        pass_muxer_start_reset(pm);
      /* Only start at a complete MPEG-2 PES header in this TS packet. */
      if (188 - off < 9 || payload[0] || payload[1] ||
          payload[2] != 1 || (payload[3] & 0xf0) != 0xe0 ||
          (payload[6] & 0xc0) != 0x80) {
        pass_muxer_start_reset(pm);
        goto next;
      }
      off += 9 + payload[8];
      if (off > 188) {
        pass_muxer_start_reset(pm);
        goto next;
      }
    } else if (!pm->pm_start_len ||
               cc != ((pm->pm_start_cc + 1) & 15)) {
      pass_muxer_start_reset(pm);
      goto next;
    }
    if (pm->pm_start_len > PASS_START_LIMIT - 188) {
      pass_muxer_start_reset(pm);
      goto next;
    }
    pm->pm_start_cc = cc;
    memcpy(pm->pm_start_buf + pm->pm_start_len, p, 188);
    pm->pm_start_len += 188;
    result = pass_muxer_start_scan(pm, p + off, 188 - off);
    if (result < 0 || (result > 0 && (!pm->pm_start_pat || !pm->pm_start_pmt))) {
      pass_muxer_start_reset(pm);
    } else if (result > 0) {
      pass_muxer_start_finish(pm, 1, "access-point");
    }
next:
    p += 188;
    left -= 188;
  }
  /* A failed replay already wrote the complete backup as fallback. */
  if (pm->pm_start_replaying && pm->pm_start_degraded)
    return;
  while (left && !pm->pm_error) {
    size_t chunk = pm->pm_start_replaying ? MIN(left, (size_t)(188 * 256)) : left;
    pass_muxer_write_ts_bytes(m, p, chunk);
    p += chunk;
    left -= chunk;
  }
}

static int
pass_muxer_write_pkt(muxer_t *m, streaming_message_type_t smt, void *data)
{
  pktbuf_t *pb = (pktbuf_t*)data;
  pass_muxer_t *pm = (pass_muxer_t*)m;

  assert(smt == SMT_MPEGTS);

  switch(smt) {
  case SMT_MPEGTS:
    pass_muxer_write_ts(m, pktbuf_ptr(pb), pktbuf_len(pb));
    break;
  default:
    //TODO: add support for v4l (MPEG-PS)
    break;
  }

  pktbuf_ref_dec(pb);

  return pm->pm_error;
}


/**
 * NOP
 */
static int
pass_muxer_write_meta(muxer_t *m, struct epg_broadcast *eb, const char *comment)
{
  return 0;
}


/**
 * Close the file descriptor
 */
static int
pass_muxer_close(muxer_t *m)
{
  pass_muxer_t *pm = (pass_muxer_t*)m;

  if (pm->pm_start_wait)
    pass_muxer_start_finish(pm, 0, "close");
  pass_muxer_clock_flush(pm);
  if (pm->pm_start_degraded)
    m->m_errors++;
  if(pm->pm_spawn_pid > 0)
    spawn_kill(pm->pm_spawn_pid, tvh_kill_to_sig(pm->m_config.u.pass.m_killsig),
               pm->m_config.u.pass.m_killtimeout);
  if(pm->pm_seekable && close(pm->pm_ofd)) {
    pm->pm_error = errno;
    tvherror(LS_PASS, "%s: Unable to close file, close failed -- %s",
	     pm->pm_filename, strerror(errno));
    pm->m_errors++;
    return -1;
  }

  return 0;
}


/**
 * Free all memory associated with the muxer
 */
static void
pass_muxer_destroy(muxer_t *m)
{
  pass_muxer_t *pm = (pass_muxer_t*)m;

  if(pm->pm_filename)
    free(pm->pm_filename);

  if (pm->pm_ss)
    streaming_start_unref(pm->pm_ss);
  sbuf_free(&pm->pm_clock_buffer);

  free(pm->pm_pid_map);
  free(pm->pm_pid_cc);
  free(pm->pm_pid_rewrite_cc);
  free(pm->pm_pid_buf);
  free(pm->pm_start_buf);
  free(pm->pm_start_backup);

  dvb_table_parse_done(&pm->pm_pat);
  dvb_table_parse_done(&pm->pm_pmt);
  dvb_table_parse_done(&pm->pm_sdt);
  dvb_table_parse_done(&pm->pm_nit);
  dvb_table_parse_done(&pm->pm_eit);

  muxer_config_free(&pm->m_config);
  muxer_hints_free(pm->m_hints);
  free(pm);
}


/**
 * Create a new passthrough muxer
 */
muxer_t*
pass_muxer_create(const muxer_config_t *m_cfg,
                  const muxer_hints_t *hints)
{
  pass_muxer_t *pm;

  if(m_cfg->m_type != MC_PASS && m_cfg->m_type != MC_RAW)
    return NULL;

  pm = calloc(1, sizeof(pass_muxer_t));
  pm->m_open_stream  = pass_muxer_open_stream;
  pm->m_open_file    = pass_muxer_open_file;
  pm->m_open_fd      = pass_muxer_open_fd;
  pm->m_init         = pass_muxer_init;
  pm->m_reconfigure  = pass_muxer_reconfigure;
  pm->m_mime         = pass_muxer_mime;
  pm->m_write_meta   = pass_muxer_write_meta;
  pm->m_write_pkt    = pass_muxer_write_pkt;
  pm->m_close        = pass_muxer_close;
  pm->m_destroy      = pass_muxer_destroy;
  pm->pm_fd          = -1;
  pm->pm_ofd         = -1;
  pm->pm_spawn_pid   = -1;
  pm->pm_clock_pcr   = PTS_UNSET;

  dvb_table_parse_init(&pm->pm_pat, "pass-pat", LS_TBL_PASS, DVB_PAT_PID,
                       DVB_PAT_BASE, DVB_PAT_MASK, pm);
  dvb_table_parse_init(&pm->pm_pmt, "pass-pmt", LS_TBL_PASS, 100,
                       DVB_PMT_BASE, DVB_PMT_MASK, pm);
  dvb_table_parse_init(&pm->pm_sdt, "pass-sdt", LS_TBL_PASS, DVB_SDT_PID,
                       DVB_SDT_BASE, DVB_SDT_MASK, pm);
  dvb_table_parse_init(&pm->pm_nit, "pass-nit", LS_TBL_PASS, DVB_NIT_PID,
                       DVB_NIT_BASE, DVB_NIT_MASK, pm);
  dvb_table_parse_init(&pm->pm_eit, "pass-eit", LS_TBL_PASS, DVB_EIT_PID,
                       0, 0, pm);

  if (m_cfg->u.pass.m_rewrite_sid > 0)
    pm->m_caps |= MC_CAP_ANOTHER_SERVICE;

  return (muxer_t *)pm;
}

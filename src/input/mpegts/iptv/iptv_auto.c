/*
 *  IPTV - automatic network based on playlists
 *
 *  Copyright (C) 2015 Jaroslav Kysela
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
 *  along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "tvheadend.h"
#include "http.h"
#include "iptv_private.h"
#include "input/mpegts/mpegts_mux_sched.h"
#include "channels.h"
#include "bouquet.h"
#include "subscriptions.h"
#include "dvr/dvr.h"
#include "htsp_server.h"
#include "download.h"
#include "epggrab.h"
#include "misc/m3u.h"
#include "htsmsg_json.h"

#include <fcntl.h>
#include <sys/stat.h>

/* Automatic playlist maintenance must preserve channels referenced by
 * pending or running DVR entries. Manual administrator deletion retains
 * its existing semantics. The download callback owns global_lock. */
static int
iptv_auto_mux_has_pending_dvr(mpegts_mux_t *mm)
{
  mpegts_service_t *ms;
  idnode_list_mapping_t *ilm;
  dvr_entry_t *de;

  lock_assert(&global_lock);
  LIST_FOREACH(ms, &mm->mm_services, s_dvb_mux_link) {
    LIST_FOREACH(ilm, &ms->s_channels, ilm_in1_link) {
      channel_t *ch = (channel_t *)ilm->ilm_in2;
      LIST_FOREACH(de, &ch->ch_dvrs, de_channel_link) {
        if (de->de_sched_state == DVR_SCHEDULED ||
            de->de_sched_state == DVR_RECORDING)
          return 1;
      }
    }
  }
  return 0;
}

typedef struct auto_private {
  iptv_network_t *in_network;
  download_t      in_download;
  mtimer_t        in_auto_timer;
} auto_private_t;

/*
 *
 */
static int _epgcfg_from_str(const char *str, char *manual, size_t manual_len)
{
  static struct strtab cfgs[] = {
    { "0",                 MM_EPG_DISABLE },
    { "none",              MM_EPG_DISABLE },
    { "disable",           MM_EPG_DISABLE },
    { "off",               MM_EPG_DISABLE },
    { "1",                 MM_EPG_ENABLE },
    { "all",               MM_EPG_ENABLE },
    { "enable",            MM_EPG_ENABLE },
    { "on",                MM_EPG_ENABLE },
    { "force",             MM_EPG_FORCE },
    { NULL }
  };
  int r = str ? str2val(str, cfgs) : -1;
  if (manual) *manual = '\0';
  if (r < 0) {
    const char *s = epggrab_ota_check_module_id(str);
    if (s) {
      r = MM_EPG_MANUAL;
      if (manual)
        strlcpy(manual, s, manual_len);
    }
  }
  return r;
}

/*
 *
 */
/*
 * G3-AL laboratory candidate: snapshot effective names before changing the
 * IPTV mux name; notify only auto-named channels whose effective name changed.
 */
typedef struct iptv_auto_channel_snapshot {
  channel_t *channel;
  char *old_name;
} iptv_auto_channel_snapshot_t;

static void
iptv_auto_channel_snapshots_free(iptv_auto_channel_snapshot_t *items, size_t count)
{
  size_t i;
  for (i = 0; i < count; i++)
    free(items[i].old_name);
  free(items);
}

static int
iptv_auto_channel_snapshots_take(mpegts_mux_t *mm,
                                 iptv_auto_channel_snapshot_t **items,
                                 size_t *count)
{
  mpegts_service_t *ms;
  idnode_list_mapping_t *ilm;
  iptv_auto_channel_snapshot_t *new_items;
  channel_t *ch;
  const char *name;
  size_t i;

  LIST_FOREACH(ms, &mm->mm_services, s_dvb_mux_link) {
    LIST_FOREACH(ilm, &ms->s_channels, ilm_in1_link) {
      ch = (channel_t *)ilm->ilm_in2;
      if (!ch->ch_autoname || (ch->ch_name && *ch->ch_name))
        continue;
      for (i = 0; i < *count; i++)
        if ((*items)[i].channel == ch)
          break;
      if (i < *count)
        continue;

      new_items = realloc(*items, (*count + 1) * sizeof(**items));
      if (!new_items)
        return -1;
      *items = new_items;
      (*items)[*count].channel = ch;
      (*items)[*count].old_name = NULL;
      (*count)++;
      name = channel_get_name(ch, NULL);
      (*items)[*count - 1].old_name = strdup(name ?: "");
      if (!(*items)[*count - 1].old_name)
        return -1;
    }
  }
  return 0;
}


/*
 * G3-AN candidate, synthetic HTTP playlist laboratory only:
 * Preflight CUID uniqueness and active-mux URL changes BEFORE mutating any mux.
 * No name-based adoption, no silent duplicate CUID or ambiguous URL mapping.
 */
/*
 * G3AW-R2B: add M3U groups to already mapped IPTV channels.
 *
 * ADD ONLY. Existing associations have no provenance metadata,
 * so removing them here would risk deleting manual assignments.
 *
 * Called only by the HTTP/HTTPS auto-network download callback
 * while global_lock is held.
 */
/*
 * G3AW-R2C5: remember only channel/tag links created by this
 * IPTV reconciler. No historical association is adopted.
 *
 * Persisted format (per mux):
 *   v1\n
 *   32-hex-channel-uuid:32-hex-tag-uuid\n
 *
 * This is a write-only ledger at this stage. No removals.
 */
/* G3AW-R2C22: complete ledger validation for writer. */
static int g3aw_managed_link_lookup(
  iptv_mux_t *im, channel_t *ch, channel_tag_t *ct);

static int
g3aw_record_managed_tag_link(iptv_mux_t *im,
                             channel_t *ch, channel_tag_t *ct)
{
  char channel_uuid[UUID_HEX_SIZE];
  char tag_uuid[UUID_HEX_SIZE];
  char entry[2 * UUID_HEX_SIZE + 4];
  const char *old = im->mm_iptv_managed_tag_links;
  const char *p;
  char *updated;
  size_t old_len, entry_len, header_len;
  int n;
  int ownership_state;


  /*
   * G3AW-R2C22:
   * Validate the complete ownership ledger before any append.
   * A corrupt or globally duplicated ledger must never be extended.
   */
  ownership_state = g3aw_managed_link_lookup(im, ch, ct);

  if (ownership_state < 0)
    return -1;

  if (ownership_state == 1)
    return 0;

  idnode_uuid_as_str(&ch->ch_id, channel_uuid);
  idnode_uuid_as_str(&ct->ct_id, tag_uuid);

  n = snprintf(entry, sizeof(entry), "%s:%s\n",
               channel_uuid, tag_uuid);
  if (n < 0 || (size_t)n >= sizeof(entry))
    return -1;

  entry_len = (size_t)n;
  header_len = old && *old ? 0 : 3;
  old_len = old && *old ? strlen(old) : 0;

  /* Do not extend unknown or malformed ledger versions. */
  if (old_len) {
    if (old_len < 3 || strncmp(old, "v1\n", 3))
      return -1;

    p = old + 3;
    while (*p) {
      size_t i;

      /* An entry must contain 65 characters plus newline.
       * Reject truncated records before indexed access. */
      if (strnlen(p, 66) != 66)
        return -1;

      for (i = 0; i < 32; i++)
        if (!((p[i] >= '0' && p[i] <= '9') ||
              (p[i] >= 'a' && p[i] <= 'f')))
          return -1;
      if (p[32] != ':')
        return -1;
      for (i = 33; i < 65; i++)
        if (!((p[i] >= '0' && p[i] <= '9') ||
              (p[i] >= 'a' && p[i] <= 'f')))
          return -1;
      if (p[65] != '\n')
        return -1;
      if (!strncmp(p, entry, entry_len))
        return 0;
      p += 66;
    }
  }

  if (old_len > 1048576 ||
      entry_len > 1048576 - old_len - header_len)
    return -1;

  updated = malloc(old_len + header_len + entry_len + 1);
  if (!updated)
    return -1;

  if (old_len)
    memcpy(updated, old, old_len);
  else
    memcpy(updated, "v1\n", 3);

  memcpy(updated + old_len + header_len, entry, entry_len);
  updated[old_len + header_len + entry_len] = '\0';

  im->mm_iptv_managed_tag_links = updated;
  free((char *)old);

  idnode_changed(&im->mm_id);
  return 1;
}


/*
 * G3AW-R2C16: read-only dependency evaluation.
 *
 * IMPORTANT:
 * OBSOLETE_CANDIDATE does not authorize unlinking.
 * The ownership ledger does not detect manual user overrides.
 *
 * Caller must hold the global lock.
 */
typedef enum {
  G3AW_TAG_DEPENDENCY_BLOCKED = -1,
  G3AW_TAG_DEPENDENCY_OBSOLETE_CANDIDATE = 0,
  G3AW_TAG_DEPENDENCY_REQUIRED = 1
} g3aw_tag_dependency_result_t;

static g3aw_tag_dependency_result_t __attribute__((unused))
g3aw_evaluate_channel_tag_dependency(
  iptv_mux_t *owner, channel_t *ch, channel_tag_t *ct)
{
  idnode_list_mapping_t *ilm;
  service_t *s;
  mpegts_service_t *ms;
  htsmsg_t *tags;
  htsmsg_field_t *field;
  const char *name;
  int services_seen = 0;
  int owner_service_seen = 0;
  int required = 0;
  int blocked = 0;

  lock_assert(&global_lock);

  if (!owner || !ch || !ct)
    return G3AW_TAG_DEPENDENCY_BLOCKED;

  LIST_FOREACH(ilm, &ch->ch_services, ilm_in2_link) {
    if (ilm->ilm_in2 != &ch->ch_id || !ilm->ilm_in1) {
      blocked = 1;
      continue;
    }

    s = (service_t *)ilm->ilm_in1;
    services_seen++;

    /*
     * A service whose mux/type cannot be established blocks removal.
     */
    if (s->s_type != STYPE_STD ||
        s->s_source_type != S_MPEG_TS ||
        !s->s_channel_tags) {
      blocked = 1;
      continue;
    }

    ms = (mpegts_service_t *)s;

    if (!ms->s_dvb_mux ||
        !idnode_is_instance(&ms->s_dvb_mux->mm_id,
                            &iptv_mux_class)) {
      blocked = 1;
      continue;
    }

    if (ms->s_dvb_mux == (mpegts_mux_t *)owner)
      owner_service_seen = 1;

    tags = s->s_channel_tags(s);

    /*
     * NULL may mean no groups, but can also mean failure to
     * obtain them. Fail conservatively.
     */
    if (!tags) {
      blocked = 1;
      continue;
    }

    HTSMSG_FOREACH(field, tags) {
      name = htsmsg_field_get_str(field);

      if (!name || !*name) {
        blocked = 1;
        continue;
      }

      /*
       * Lookup only. Never create a Channel Tag during evaluation.
       */
      if (channel_tag_find_by_name(name, 0) == ct)
        required = 1;
    }

    htsmsg_destroy(tags);
  }

  if (!services_seen || !owner_service_seen || blocked)
    return G3AW_TAG_DEPENDENCY_BLOCKED;

  if (required)
    return G3AW_TAG_DEPENDENCY_REQUIRED;

  return G3AW_TAG_DEPENDENCY_OBSOLETE_CANDIDATE;
}


/*
 * G3AW-R2C18: read-only lookup in the persisted ownership ledger.
 *
 * Return  1: requested association is recorded exactly once.
 * Return  0: valid ledger, requested association not recorded.
 * Return -1: invalid or ambiguous ledger.
 *
 * A positive lookup does NOT authorize unlinking.
 */

/*
 * G3AW-R2C20: compare the complete channel:tag key.
 * Record pointers refer to the validated, immutable ledger.
 */
static int
g3aw_managed_link_key_cmp(const void *a, const void *b)
{
  const char *left = *(const char * const *)a;
  const char *right = *(const char * const *)b;

  return memcmp(left, right, 65);
}

static int __attribute__((unused))
g3aw_managed_link_lookup(iptv_mux_t *im,
                         channel_t *ch, channel_tag_t *ct)
{
  const char *ledger;
  char channel_uuid[UUID_HEX_SIZE];
  char tag_uuid[UUID_HEX_SIZE];
  size_t len, pos, i, count;
  const char **entries;
  int matches = 0;

  if (!im || !ch || !ct)
    return -1;

  ledger = im->mm_iptv_managed_tag_links;

  if (!ledger || !*ledger)
    return 0;

  /*
   * Bound the scan before inspecting records.
   * All v1 entries are 66 bytes after the three-byte header.
   */
  len = strnlen(ledger, 1048577);

  if (len > 1048576 || len < 3 ||
      memcmp(ledger, "v1\n", 3) != 0 ||
      (len - 3) % 66 != 0)
    return -1;

  idnode_uuid_as_str(&ch->ch_id, channel_uuid);
  idnode_uuid_as_str(&ct->ct_id, tag_uuid);

  for (pos = 3; pos < len; pos += 66) {
    const char *p = ledger + pos;

    for (i = 0; i < 32; i++) {
      if (!((p[i] >= '0' && p[i] <= '9') ||
            (p[i] >= 'a' && p[i] <= 'f')))
        return -1;
    }

    if (p[32] != ':')
      return -1;

    for (i = 33; i < 65; i++) {
      if (!((p[i] >= '0' && p[i] <= '9') ||
            (p[i] >= 'a' && p[i] <= 'f')))
        return -1;
    }

    if (p[65] != '\n')
      return -1;

    if (memcmp(p, channel_uuid, 32) == 0 &&
        memcmp(p + 33, tag_uuid, 32) == 0) {
      if (++matches > 1)
        return -1;
    }
  }


  /*
   * Validate ALL entries for duplicates, including entries unrelated
   * to the requested association. Never trust a partially ambiguous
   * ownership ledger.
   *
   * Allocation failure must block the decision, not bypass validation.
   */
  count = (len - 3) / 66;

  if (count > 1) {
    entries = malloc(count * sizeof(*entries));
    if (!entries)
      return -1;

    for (i = 0; i < count; i++)
      entries[i] = ledger + 3 + i * 66;

    qsort(entries, count, sizeof(*entries),
          g3aw_managed_link_key_cmp);

    for (i = 1; i < count; i++) {
      if (memcmp(entries[i - 1], entries[i], 65) == 0) {
        free(entries);
        return -1;
      }
    }

    free(entries);
  }

  return matches;
}

static void
g3aw_map_existing_channel_tags(mpegts_mux_t *mm)
{
  mpegts_service_t *ms;
  service_t *s;
  idnode_list_mapping_t *ilm;
  htsmsg_t *tags;
  htsmsg_field_t *f;
  channel_tag_t *ct;
  channel_t *ch;
  const char *name;

  LIST_FOREACH(ms, &mm->mm_services, s_dvb_mux_link) {
    s = (service_t *)ms;

    if (!LIST_FIRST(&s->s_channels) || !s->s_channel_tags)
      continue;

    tags = s->s_channel_tags(s);
    if (!tags)
      continue;

    HTSMSG_FOREACH(f, tags) {
      name = htsmsg_field_get_str(f);
      if (!name || !*name)
        continue;

      ct = channel_tag_find_by_name(name, 1);
      if (!ct)
        continue;

      LIST_FOREACH(ilm, &s->s_channels, ilm_in1_link) {
        ch = (channel_t *)ilm->ilm_in2;

        if (channel_tag_map(ct, ch, ch)) {
          int recorded;

          /* Link has just been created; never adopt existing links. */
          idnode_changed(&ch->ch_id);
          recorded = g3aw_record_managed_tag_link(
            (iptv_mux_t *)mm, ch, ct);

          if (recorded < 0)
            tvhwarn(LS_IPTV,
                    "G3AW-R2C5: channel/tag association "
                    "created without ownership record");
        }
      }
    }

    htsmsg_destroy(tags);
  }
}

/*
 * G3AW-R2C26: remove obsolete, ledger-owned channel/tag links.
 *
 * Never adopt historical links. Never delete global Channel Tag
 * objects. Ambiguous ownership or service dependencies block removal.
 *
 * Global lock is held by the HTTP playlist synchronizer.
 */
static int
g3aw_no_other_ledger_owner(iptv_mux_t *owner,
                           channel_t *ch, channel_tag_t *ct)
{
  mpegts_network_t *mn;
  mpegts_mux_t *mm;
  int state;

  LIST_FOREACH(mn, &mpegts_network_all, mn_global_link) {
    LIST_FOREACH(mm, &mn->mn_muxes, mm_network_link) {
      if (mm == (mpegts_mux_t *)owner)
        continue;

      if (!idnode_is_instance(&mm->mm_id, &iptv_mux_class))
        continue;

      state = g3aw_managed_link_lookup((iptv_mux_t *)mm, ch, ct);

      /*
       * 1 = another owner, -1 = corrupt/unknown ledger.
       * Both cases prohibit removing the association.
       */
      if (state != 0)
        return 0;
    }
  }

  return 1;
}

static void
g3aw_reconcile_obsolete_owned_tags(mpegts_mux_t *mm)
{
  iptv_mux_t *im = (iptv_mux_t *)mm;
  const char *ledger = im->mm_iptv_managed_tag_links;
  char *snapshot;
  size_t length, offset;

  lock_assert(&global_lock);

  if (!ledger || !*ledger)
    return;

  length = strnlen(ledger, 1048577);

  if (length < 3 || length > 1048576 ||
      memcmp(ledger, "v1\n", 3) ||
      (length - 3) % 66)
    return;

  snapshot = strdup(ledger);
  if (!snapshot)
    return;

  for (offset = 3; offset < length; offset += 66) {
    const char *entry = snapshot + offset;
    mpegts_service_t *ms;
    idnode_list_mapping_t *service_link, *tag_link;
    channel_t *ch;
    channel_tag_t *ct;
    char channel_uuid[UUID_HEX_SIZE];
    char tag_uuid[UUID_HEX_SIZE];
    int processed = 0;

    /*
     * Identify only objects linked to services of the owning mux.
     * Never resolve by display name or create missing objects.
     */
    LIST_FOREACH(ms, &mm->mm_services, s_dvb_mux_link) {
      LIST_FOREACH(service_link, &ms->s_channels, ilm_in1_link) {
        ch = (channel_t *)service_link->ilm_in2;

        if (!ch)
          continue;

        idnode_uuid_as_str(&ch->ch_id, channel_uuid);

        if (memcmp(entry, channel_uuid, 32))
          continue;

        LIST_FOREACH(tag_link, &ch->ch_ctms, ilm_in2_link) {
          ct = (channel_tag_t *)tag_link->ilm_in1;

          if (!ct)
            continue;

          idnode_uuid_as_str(&ct->ct_id, tag_uuid);

          if (entry[32] != ':' ||
              memcmp(entry + 33, tag_uuid, 32) ||
              entry[65] != '\n')
            continue;

          /*
           * The complete owner ledger must validate, including
           * duplicate records not related to this association.
           */
          if (g3aw_managed_link_lookup(im, ch, ct) != 1)
            continue;

          if (!g3aw_no_other_ledger_owner(im, ch, ct))
            continue;

          if (g3aw_evaluate_channel_tag_dependency(im, ch, ct) !=
              G3AW_TAG_DEPENDENCY_OBSOLETE_CANDIDATE)
            continue;

          /*
           * Allocate the updated ledger BEFORE unlinking.
           * Allocation failure must not change channel relations.
           */
          {
            const char *current = im->mm_iptv_managed_tag_links;
            size_t current_len = strlen(current);
            size_t pos;
            char *updated = NULL;

            for (pos = 3; pos + 66 <= current_len; pos += 66) {
              if (memcmp(current + pos, entry, 66) == 0)
                break;
            }

            if (pos + 66 > current_len)
              continue;

            updated = malloc(current_len - 66 + 1);

            if (!updated)
              continue;

            memcpy(updated, current, pos);
            memcpy(updated + pos, current + pos + 66,
                   current_len - pos - 66);
            updated[current_len - 66] = '\0';

            if (channel_tag_unmap_exact(ct, ch)) {
              im->mm_iptv_managed_tag_links = updated;
              free((char *)current);
              idnode_changed(&im->mm_id);

              tvhinfo(LS_IPTV,
                      "G3AW-R2C26: obsolete owned tag "
                      "association removed");
            } else {
              free(updated);
            }
          }

          processed = 1;
          break;
        }

        if (processed)
          break;
      }

      if (processed)
        break;
    }
  }

  free(snapshot);
}


static int
g3an_valid_cuid(const char *s)
{
  size_t n;
  if (s == NULL || !*s) return 0;
  for (n = 0; s[n]; n++) {
    if (n >= 128 ||
        !((s[n] >= 'a' && s[n] <= 'z') ||
          (s[n] >= 'A' && s[n] <= 'Z') ||
          (s[n] >= '0' && s[n] <= '9') ||
          s[n] == '-' || s[n] == '_' || s[n] == '.'))
      return 0;
  }
  return 1;
}

static int
g3an_preflight(iptv_network_t *in, htsmsg_t *items)
{
  htsmsg_field_t *f, *g;
  htsmsg_t *item, *other;
  const char *cuid, *other_cuid, *url;
  mpegts_mux_t *mm;
  iptv_mux_t *im;
  int matches, legacy;
  HTSMSG_FOREACH(f, items) {
    item = htsmsg_field_get_map(f);
    if (!item) continue;
    cuid = htsmsg_get_str(item, "CUID");
    if (cuid) {
      if (!g3an_valid_cuid(cuid)) {
        tvherror(LS_IPTV, "G3-AN invalid CUID in playlist");
        return -1;
      }
      HTSMSG_FOREACH(g, items) {
        if (g == f) break;
        other = htsmsg_field_get_map(g);
        if (!other) continue;
        other_cuid = htsmsg_get_str(other, "CUID");
        if (other_cuid && strcmp(cuid, other_cuid) == 0) {
          tvherror(LS_IPTV, "G3-AN duplicate CUID, refusing playlist");
          return -1;
        }
        if (other_cuid &&
            (url = htsmsg_get_str(item, "m3u-url")) &&
            strcmp(url, htsmsg_get_str(other, "m3u-url") ?: "") == 0) {
          tvherror(LS_IPTV, "G3-AN duplicated URL with distinct CUID");
          return -1;
        }
      }
      matches = 0;
      legacy = 0;
      LIST_FOREACH(mm, &in->mn_muxes, mm_network_link) {
        im = (iptv_mux_t *)mm;
        if (im->mm_iptv_cuid && strcmp(im->mm_iptv_cuid, cuid) == 0)
          matches++;
        else if (im->mm_iptv_cuid &&
                 (url = htsmsg_get_str(item, "m3u-url")) &&
                 strcmp(im->mm_iptv_url_sane ?: (im->mm_iptv_url ?: ""), url) == 0) {
          tvherror(LS_IPTV, "G3-AN existing URL belongs to another CUID");
          return -1;
        } else if (!im->mm_iptv_cuid &&
                   (url = htsmsg_get_str(item, "m3u-url")) &&
                   strcmp(im->mm_iptv_url_sane ?: (im->mm_iptv_url ?: ""), url) == 0)
          legacy++;
      }
      if (matches > 1 || (!matches && legacy > 1)) {
        tvherror(LS_IPTV, "G3-AN ambiguous existing CUID/URL mapping");
        return -1;
      }
      /* G3-AO: do not reject a URL config refresh solely because a mux
       * is active. IPTV input snapshots the running stream URL separately
       * in mm_iptv_url_raw at start; do not force-stop that input. */
    } else {
      /* Losing a previously assigned CUID must not silently recreate a mux. */
      url = htsmsg_get_str(item, "m3u-url");
      if (url) LIST_FOREACH(mm, &in->mn_muxes, mm_network_link) {
        im = (iptv_mux_t *)mm;
        if (im->mm_iptv_cuid &&
            strcmp(im->mm_iptv_url_sane ?: (im->mm_iptv_url ?: ""), url) == 0) {
          tvherror(LS_IPTV, "G3-AN missing CUID for established mux");
          return -1;
        }
      }
    }
  }
  return 0;
}

/*
 * A regenerated external CUID is not a new internal mux identity.
 * Only enter migration mode on a proven exact-URL/CUID conflict.
 * Plan the complete one-to-one mapping and allocate every replacement
 * before changing any existing mux. No URL/credential logging.
 * Ambiguous changes fail closed; the ordinary stable-CUID path is intact.
 */
typedef struct {
  htsmsg_t *item;
  iptv_mux_t *mux;
  char *replacement;
  char *url;
} iptv_cuid_plan_t;

static int
iptv_auto_remove_url_args(url_t *u, const http_arg_list_t *remove_args)
{
  http_arg_list_t args;
  http_arg_t *ra1, *ra2, *ra2_next;
  if (http_args_empty(remove_args)) return 0;
  http_arg_init(&args);
  http_parse_args(&args, u->query);
  TAILQ_FOREACH(ra1, remove_args, link)
    for (ra2 = TAILQ_FIRST(&args); ra2; ra2 = ra2_next) {
      ra2_next = TAILQ_NEXT(ra2, link);
      if (!strcmp(ra1->key, ra2->key)) http_arg_remove(&args, ra2);
    }
  free(u->query);
  u->query = http_arg_get_query(&args);
  http_arg_flush(&args);
  return urlrecompose(u);
}

static char *
iptv_normalize_cuid_url(const char *url, const http_arg_list_t *remove_args)
{
  url_t u;
  char *result = NULL;
  if (!url || (strncmp(url, "http://", 7) && strncmp(url, "https://", 8)))
    return NULL;
  urlinit(&u);
  if (!urlparse(url, &u) && u.host && *u.host &&
      !iptv_auto_remove_url_args(&u, remove_args))
    result = strdup(http_args_empty(remove_args) ? url : u.raw);
  urlreset(&u);
  return result;
}

/* Reject every malformed item before any mux/channel mutation.
 * Use the same supported schemes and URL parsing rules as the importer.
 * This is a validation barrier, not a transaction for allocation failures.
 */
/* Share comparison-key normalization between validation and application. */
static int
iptv_comparison_url(url_t *u, url_t *u2,
                   const http_arg_list_t *ignore_args, int ignore_path)
{
  http_arg_list_t args;
  http_arg_t *ra1, *ra2, *ra2_next;
  char *s;
  /* remove requested arguments to ignore */
  if (!http_args_empty(ignore_args) || ignore_path > 0) {
    urlcopy(u2, u);
    if (!http_args_empty(ignore_args)) {
      http_arg_init(&args);
      http_parse_args(&args, u2->query);
      TAILQ_FOREACH(ra1, ignore_args, link)
        for (ra2 = TAILQ_FIRST(&args); ra2; ra2 = ra2_next) {
          ra2_next = TAILQ_NEXT(ra2, link);
          if (strcmp(ra1->key, ra2->key) == 0)
            http_arg_remove(&args, ra2);
        }
      free(u2->query);
      u2->query = http_arg_get_query(&args);
      http_arg_flush(&args);
    }
    if (ignore_path > 0 && u2->path) {
      for (; ignore_path > 0; ignore_path--) {
        s = strrchr(u2->path, '/');
        if (s)
          *s = '\0';
      }
    }
    if (urlrecompose(u2)) return -1;
  }

  return 0;
}

static int
iptv_validate_playlist_items(iptv_network_t *in, htsmsg_t *items,
                   const http_arg_list_t *remove_args,
                   const http_arg_list_t *ignore_args, int ignore_path)
{
  htsmsg_field_t *f;
  size_t count = 0, i = 0, j;
  char **keys = NULL;
  const char **cuids = NULL;
  int rc = -1;
  if (!items) return -1;
  HTSMSG_FOREACH(f, items) count++;
  if (!count) return -1;
  keys = calloc(count, sizeof(*keys));
  cuids = calloc(count, sizeof(*cuids));
  if (!keys || !cuids) goto done;
  HTSMSG_FOREACH(f, items) {
    htsmsg_t *item = htsmsg_field_get_map(f);
    const char *url, *cuid, *key;
    url_t u, u2;
    int bad = 0;
    mpegts_mux_t *mm;
    unsigned legacy = 0;
    if (!item) goto done;
    url = htsmsg_get_str(item, "m3u-url");
    cuid = htsmsg_get_str(item, "CUID");
    if (!url || !*url || (cuid && !g3an_valid_cuid(cuid)))
      goto done;
    cuids[i] = cuid;
    if (!strncmp(url, "pipe://", 7)) {
      if (!url[7]) goto done;
      keys[i] = strdup(url);
    } else {
      if (strncmp(url, "file://", 7) &&
          strncmp(url, "http://", 7) &&
          strncmp(url, "https://", 8) &&
          strncmp(url, "rtsp://", 7) &&
          strncmp(url, "rtsps://", 8) &&
          strncmp(url, "udp://", 6) &&
          strncmp(url, "rtp://", 6))
        goto done;
      urlinit(&u);
      urlinit(&u2);
      key = url;
      bad = urlparse(url, &u) || !u.host || !*u.host;
      if (!bad && !http_args_empty(remove_args)) {
        bad = iptv_auto_remove_url_args(&u, remove_args);
        if (!bad) key = u.raw;
      }
      if (!bad) bad = iptv_comparison_url(&u, &u2, ignore_args, ignore_path);
      if (!bad && u2.raw) key = u2.raw;
      if (!bad && key) keys[i] = strdup(key);
      if (u.raw != u2.raw) urlreset(&u2);
      urlreset(&u);
      if (bad) goto done;
    }
    if (!keys[i]) goto done;
    for (j = 0; j < i; j++) {
      if (cuid && cuids[j] && !strcmp(cuid, cuids[j])) goto done;
      /* A distinct CUID is authoritative; lossy URL comparison must
       * never cause two entries to adopt the same legacy mux. */
      if (!strcmp(keys[i], keys[j])) goto done;
    }
    LIST_FOREACH(mm, &in->mn_muxes, mm_network_link) {
      iptv_mux_t *im = (iptv_mux_t *)mm;
      if (strcmp(im->mm_iptv_url_cmpid ?: (im->mm_iptv_url ?: ""), keys[i]))
        continue;
      if (!im->mm_iptv_cuid) legacy++;
      else if (!cuid) goto done;
    }
    if (legacy > 1) goto done;
    i++;
  }
  rc = 0;
done:
  if (keys) for (j = 0; j < count; j++) free(keys[j]);
  free(keys);
  free(cuids);
  return rc;
}

static void
iptv_cuid_plan_free(iptv_cuid_plan_t *plan, size_t count)
{
  size_t i;
  for (i = 0; i < count; i++) {
    free(plan[i].replacement);
    free(plan[i].url);
  }
  free(plan);
}

static int
iptv_cuid_same_text(const char *a, const char *b)
{
  return a && *a && b && !strcmp(a, b);
}

typedef struct {
  const char *path;
  size_t len;
  iptv_mux_t *mux;
  size_t claimed;
} iptv_transport_key_t;

/* The caller explicitly vouches for TS/HLS equivalence at one origin.
 * Compare the full path, including any account scope, up to the suffix. */
static iptv_transport_key_t
iptv_transport_key(const char *url, const char *origin, size_t origin_len)
{
  iptv_transport_key_t key = {0};
  const char *leaf, *suffix, *digit;

  if (!url || strncmp(url, origin, origin_len) || url[origin_len] != '/')
    return key;
  key.path = url + origin_len;
  leaf = strrchr(key.path, '/') + 1;
  suffix = strchr(leaf, '.');
  if (strpbrk(key.path, "?#") || !suffix || suffix == leaf ||
      (strcmp(suffix, ".ts") && strcmp(suffix, ".m3u8")))
    return (iptv_transport_key_t){0};
  for (digit = leaf; digit < suffix; digit++)
    if (*digit < '0' || *digit > '9')
      return (iptv_transport_key_t){0};
  key.len = suffix - key.path;
  return key;
}

static int
iptv_transport_key_cmp(const void *va, const void *vb)
{
  const iptv_transport_key_t *a = va, *b = vb;
  int cmp = memcmp(a->path, b->path, MIN(a->len, b->len));
  return cmp ? cmp : (a->len > b->len) - (a->len < b->len);
}

static int
iptv_cuid_rejected(htsmsg_t *reject, const char *new_cuid, const iptv_mux_t *old)
{
  htsmsg_t *list = reject ? htsmsg_get_list(reject, new_cuid) : NULL;
  htsmsg_field_t *field;
  if (list && old->mm_iptv_cuid)
    HTSMSG_FOREACH(field, list)
      if (!strcmp(htsmsg_field_get_str(field), old->mm_iptv_cuid))
        return 1;
  return 0;
}

static const char *
iptv_transport_plan(iptv_network_t *in, iptv_cuid_plan_t *plan, size_t n,
                    const char *origin, htsmsg_t *reject, htsmsg_t *preview)
{
  iptv_transport_key_t *old = NULL, *incoming = NULL, key, *found;
  mpegts_mux_t *mm;
  url_t scope;
  size_t i, old_count = 0, old_keys = 0, new_keys = 0, pairs = 0, added = 0;
  size_t conflicts = 0, epg_conflicts = 0, origin_len = strlen(origin);
  const char *reason = "invalid_transport_origin";
  const char *authority;

  authority = !strncmp(origin, "https://", 8) ? origin + 8 :
              !strncmp(origin, "http://", 7) ? origin + 7 : NULL;
  if (!authority || !*authority || origin_len > 512 || strpbrk(authority, "/?#@"))
    return reason;
  urlinit(&scope);
  if (urlparse(origin, &scope) || !scope.host || !*scope.host) {
    urlreset(&scope);
    return reason;
  }
  urlreset(&scope);

  LIST_FOREACH(mm, &in->mn_muxes, mm_network_link) old_count++;
  old = calloc(old_count ?: 1, sizeof(*old));
  incoming = calloc(n, sizeof(*incoming));
  reason = "allocation_failure";
  if (!old || !incoming) goto done;

  LIST_FOREACH(mm, &in->mn_muxes, mm_network_link) {
    iptv_mux_t *im = (iptv_mux_t *)mm;
    key = iptv_transport_key(im->mm_iptv_url_sane ?: im->mm_iptv_url, origin, origin_len);
    if (!key.path) continue;
    key.mux = im;
    old[old_keys++] = key;
  }
  for (i = 0; i < n; i++) {
    key = iptv_transport_key(htsmsg_get_str(plan[i].item, "m3u-url"), origin, origin_len);
    if (key.path)
      incoming[new_keys++] = key;
  }
  qsort(old, old_keys, sizeof(*old), iptv_transport_key_cmp);
  qsort(incoming, new_keys, sizeof(*incoming), iptv_transport_key_cmp);
  reason = "duplicate_transport_key";
  for (i = 1; i < old_keys; i++)
    if (!iptv_transport_key_cmp(&old[i-1], &old[i])) goto done;
  for (i = 1; i < new_keys; i++)
    if (!iptv_transport_key_cmp(&incoming[i-1], &incoming[i])) goto done;

  for (i = 0; i < n; i++) {
    iptv_mux_t *im = plan[i].mux;
    if (!im) continue;
    key = iptv_transport_key(im->mm_iptv_url_sane ?: im->mm_iptv_url, origin, origin_len);
    if (!key.path) continue;
    found = bsearch(&key, old, old_keys, sizeof(*old), iptv_transport_key_cmp);
    if (found) found->claimed = i + 1;
  }
  for (i = 0; i < n; i++) {
    const char *epg;
    int identity_conflict, epg_conflict;
    key = iptv_transport_key(htsmsg_get_str(plan[i].item, "m3u-url"), origin, origin_len);
    if (!key.path) continue;
    found = bsearch(&key, old, old_keys, sizeof(*old), iptv_transport_key_cmp);
    if (!found || iptv_cuid_rejected(reject,
                                    htsmsg_get_str(plan[i].item, "CUID"),
                                    found->mux)) continue;
    pairs++;
    identity_conflict = (plan[i].mux && plan[i].mux != found->mux) ||
                        (found->claimed && found->claimed != i + 1);
    epg = htsmsg_get_str(plan[i].item, "tvg-id");
    epg_conflict = epg && *epg && found->mux->mm_iptv_epgid &&
                   *found->mux->mm_iptv_epgid && strcmp(epg, found->mux->mm_iptv_epgid);
    conflicts += identity_conflict;
    epg_conflicts += epg_conflict;
    if (identity_conflict || epg_conflict) continue;
    if (!plan[i].mux && g3an_valid_cuid(found->mux->mm_iptv_cuid)) {
      plan[i].mux = found->mux;
      added++;
    }
  }
  htsmsg_add_u32(preview, "transport_pairs", pairs);
  htsmsg_add_u32(preview, "transport_only_matches", added);
  htsmsg_add_u32(preview, "transport_identity_conflicts", conflicts);
  htsmsg_add_u32(preview, "transport_epg_conflicts", epg_conflicts);
  htsmsg_add_u32(preview, "transport_unmatched_old", old_keys - pairs);
  htsmsg_add_u32(preview, "transport_unmatched_new", new_keys - pairs);
  reason = conflicts || epg_conflicts ? "conflicting_transport_evidence" : NULL;

done:
  free(old);
  free(incoming);
  return reason;
}

static int
iptv_reconcile_cuids(iptv_network_t *in, htsmsg_t *items,
                    const http_arg_list_t *remove_args,
                    const http_arg_list_t *ignore_args, int ignore_path,
                    iptv_cuid_plan_t **out_plan, size_t *out_count, htsmsg_t *preview,
                    const char *transport_origin, htsmsg_t *reject)
{
  htsmsg_field_t *f;
  htsmsg_t *item;
  mpegts_mux_t *mm;
  iptv_mux_t *im;
  const char *url, *cuid, *name, *epgid, *oldurl;
  iptv_cuid_plan_t *plan = NULL;
  size_t n = 0, i, j, matched = 0, old_count = 0, changed = 0;
  size_t ambiguous = 0, unresolved = 0, reused = 0;
  size_t active_removals = 0, pending_removals = 0;
  int conflict = 0, rc = -1;
  const char *reason = "invalid_or_duplicate_entry";
  char *normalized;

  HTSMSG_FOREACH(f, items) {
    item = htsmsg_field_get_map(f);
    if (!item) continue;
    n++;
    if (preview) continue;
    url = htsmsg_get_str(item, "m3u-url");
    cuid = htsmsg_get_str(item, "CUID");
    if (!url || !cuid) continue;
    normalized = iptv_normalize_cuid_url(url, remove_args);
    if (!normalized) continue;
    LIST_FOREACH(mm, &in->mn_muxes, mm_network_link) {
      im = (iptv_mux_t *)mm;
      oldurl = im->mm_iptv_url_sane ?: (im->mm_iptv_url ?: "");
      if (im->mm_iptv_cuid && strcmp(im->mm_iptv_cuid, cuid) &&
          !strcmp(oldurl, normalized))
        conflict = 1;
    }
    free(normalized);
  }
  if (!conflict && !preview)
    return 0;
  if (preview && n > 2048) { reason = "too_many_entries"; goto done; }

  /* Do not mix exact URL evidence with lossy URL comparison rules. */
  if (ignore_path || !http_args_empty(ignore_args) || !n) {
    reason = "lossy_comparison_settings";
    goto done;
  }

  plan = calloc(n, sizeof(*plan));
  if (!plan) { reason = "allocation_failure"; goto done; }

  i = 0;
  HTSMSG_FOREACH(f, items) {
    item = htsmsg_field_get_map(f);
    if (!item) continue;
    url = htsmsg_get_str(item, "m3u-url");
    cuid = htsmsg_get_str(item, "CUID");
    if (!g3an_valid_cuid(cuid)) { reason = "invalid_cuid"; goto done; }
    plan[i].url = iptv_normalize_cuid_url(url, remove_args);
    if (!plan[i].url) { reason = "invalid_url_or_allocation"; goto done; }
    url = plan[i].url;
    for (j = 0; j < i; j++) {
      if (!strcmp(cuid, htsmsg_get_str(plan[j].item, "CUID"))) {
        reason = "duplicate_cuid"; goto done;
      }
      if (!strcmp(url, plan[j].url)) {
        reason = "duplicate_normalized_url"; goto done;
      }
    }

    plan[i].item = item;
    name = htsmsg_get_str(item, "m3u-name");
    epgid = htsmsg_get_str(item, "tvg-id");
    LIST_FOREACH(mm, &in->mn_muxes, mm_network_link) {
      im = (iptv_mux_t *)mm;
      oldurl = im->mm_iptv_url_sane ?: (im->mm_iptv_url ?: "");
      if (strcmp(url, oldurl) || iptv_cuid_rejected(reject, cuid, im)) continue;
      if (plan[i].mux || !im->mm_iptv_cuid) {
        reason = "ambiguous_existing_mux"; goto done;
      }
      /* Corroborate URL ownership, including unchanged CUIDs in this
       * migration, with a matching nonempty name or EPG identifier. */
      if (!(preview && !strcmp(im->mm_iptv_cuid, cuid)) &&
          !(name && *name && im->mm_iptv_svcname &&
            !strcmp(name, im->mm_iptv_svcname)) &&
          !(epgid && *epgid && im->mm_iptv_epgid &&
            !strcmp(epgid, im->mm_iptv_epgid)))
        continue;
      plan[i].mux = im;
    }
    i++;
  }

  /* Second pass: a URL may change along with its CUID. Require a
   * unique, exact, nonempty name AND EPG identifier on both sides.
   * Do not use order, a reused CUID, or a name-only heuristic. */
  for (i = 0; i < n; i++) {
    size_t new_matches = 0, old_matches = 0;
    iptv_mux_t *candidate = NULL;
    if (plan[i].mux && !preview) continue;
    name = htsmsg_get_str(plan[i].item, "m3u-name");
    epgid = htsmsg_get_str(plan[i].item, "tvg-id");
    if (!name || !*name || !epgid || !*epgid) continue;
    cuid = htsmsg_get_str(plan[i].item, "CUID");
    LIST_FOREACH(mm, &in->mn_muxes, mm_network_link) {
      im = (iptv_mux_t *)mm;
      if (im->mm_iptv_svcname && im->mm_iptv_epgid &&
          !strcmp(im->mm_iptv_svcname, name) &&
          !strcmp(im->mm_iptv_epgid, epgid) &&
          !iptv_cuid_rejected(reject, cuid, im)) {
        candidate = im;
        old_matches++;
      }
    }
    if (!old_matches) continue;
    if (old_matches == 1) {
      for (j = 0; j < n; j++) {
        const char *nn = htsmsg_get_str(plan[j].item, "m3u-name");
        const char *ee = htsmsg_get_str(plan[j].item, "tvg-id");
        if (nn && ee && !strcmp(nn, name) && !strcmp(ee, epgid) &&
            !iptv_cuid_rejected(reject, htsmsg_get_str(plan[j].item, "CUID"), candidate))
          new_matches++;
      }
    }
    if (old_matches != 1 || new_matches != 1 || !candidate->mm_iptv_cuid) {
      if (preview && !plan[i].mux) ambiguous++;
      continue;
    }
    for (j = 0; j < n; j++)
      if (plan[j].mux == candidate) break;
    if (preview && ((j != n && j != i) ||
                    (plan[i].mux && plan[i].mux != candidate))) {
      reason = "conflicting_identity_evidence"; goto done;
    }
    if (j == n)
      plan[i].mux = candidate;
  }

  if (transport_origin) {
    reason = iptv_transport_plan(in, plan, n, transport_origin, reject, preview);
    if (reason) goto done;
  }

  /* Resolve stable CUIDs only after the stronger, global matches have
   * claimed their muxes. A stable CUID with a unique EPG can be renamed. */
  if (preview) {
    for (i = 0; i < n; i++) {
      size_t old_epg_matches = 0, new_epg_matches = 0;
      iptv_mux_t *owner = NULL;
      cuid = htsmsg_get_str(plan[i].item, "CUID");
      epgid = htsmsg_get_str(plan[i].item, "tvg-id");
      LIST_FOREACH(mm, &in->mn_muxes, mm_network_link) {
        im = (iptv_mux_t *)mm;
        if (iptv_cuid_same_text(epgid, im->mm_iptv_epgid))
          old_epg_matches++;
        if (iptv_cuid_same_text(cuid, im->mm_iptv_cuid)) {
          if (owner) { reason = "duplicate_existing_cuid"; goto done; }
          owner = im;
        }
      }
      if (!owner || plan[i].mux == owner || iptv_cuid_rejected(reject, cuid, owner)) continue;
      for (j = 0; j < n && plan[j].mux != owner; j++);
      if (j != n || plan[i].mux) {
        reused++;
        continue;
      }
      for (j = 0; j < n; j++)
        if (iptv_cuid_same_text(epgid, htsmsg_get_str(plan[j].item, "tvg-id")))
          new_epg_matches++;
      if (old_epg_matches == 1 && new_epg_matches == 1 &&
          iptv_cuid_same_text(epgid, owner->mm_iptv_epgid))
        plan[i].mux = owner;
      else
        unresolved++;
    }
  }

  for (i = 0; i < n; i++) {
    if (!plan[i].mux) continue;
    matched++;
    cuid = htsmsg_get_str(plan[i].item, "CUID");
    if (strcmp(plan[i].mux->mm_iptv_cuid, cuid)) {
      changed++;
      if (!preview) {
        plan[i].replacement = strdup(cuid);
        if (!plan[i].replacement) { reason = "allocation_failure"; goto done; }
      }
    }
  }

  /* Unmatched entries are replacements/additions, not guessed identities.
   * Keep old muxes until the import has accepted every new entry.
   * Explicit per-item pointers prevent accidental CUID/URL adoption. */
  LIST_FOREACH(mm, &in->mn_muxes, mm_network_link) {
    old_count++;
    if (!mm->mm_active && !iptv_auto_mux_has_pending_dvr(mm)) continue;
    for (i = 0; i < n; i++)
      if (plan[i].mux == (iptv_mux_t *)mm) break;
    if (i == n) {
      if (!preview) {
        reason = mm->mm_active ? "obsolete_mux_active" : "obsolete_mux_pending_dvr";
        goto done;
      }
      active_removals += mm->mm_active != NULL;
      pending_removals += iptv_auto_mux_has_pending_dvr(mm) != 0;
    }
  }
  if (preview) {
    htsmsg_add_u32(preview, "matched", matched);
    htsmsg_add_u32(preview, "changed_cuid", changed);
    htsmsg_add_u32(preview, "reused_cuid", reused);
    htsmsg_add_u32(preview, "unresolved_cuid", unresolved);
    htsmsg_add_u32(preview, "ambiguous", ambiguous);
    htsmsg_add_u32(preview, "unmatched_new", n - matched);
    htsmsg_add_u32(preview, "unmatched_old", old_count - matched);
    htsmsg_add_u32(preview, "active_removals", active_removals);
    htsmsg_add_u32(preview, "pending_dvr_removals", pending_removals);
    if (out_plan) {
      *out_plan = plan;
      *out_count = n;
      plan = NULL;
    }
    rc = 1;
    goto done;
  }
  *out_plan = plan;
  *out_count = n;
  plan = NULL;
  tvhinfo(LS_IPTV, "CUID migration: matched %zu, changed %zu, new %zu, obsolete %zu",
          matched, changed, n - matched, old_count - matched);
  rc = 1;

done:
  if (plan)
    iptv_cuid_plan_free(plan, n);
  if (rc < 0) {
    if (preview)
      htsmsg_add_str(preview, "reason", reason);
    else
      tvherror(LS_IPTV, "CUID migration rejected: %s; playlist preserved", reason);
  }
  return rc;
}

static void
iptv_auto_network_process_m3u_item(iptv_network_t *in,
                                   const char *last_url,
                                   const http_arg_list_t *remove_args,
                                   const http_arg_list_t *ignore_args,
                                   int ignore_path,
                                   int64_t chnum, htsmsg_t *item,
                                   int *total, int *count,
                                   int migration, iptv_mux_t *planned)
{
  htsmsg_t *conf;
  htsmsg_field_t *f;
  mpegts_mux_t *mm;
  iptv_mux_t *im;
  url_t u, u2;
  int change, epgcfg, muxprio, smuxprio, name_changed, can_notify, tags_changed;
  iptv_auto_channel_snapshot_t *name_snapshots = NULL;
  size_t name_snapshots_count = 0;
  size_t k;
  size_t l;
  int64_t chnum2, vlcprog;
  const char *url, *url2, *name, *logo, *epgid, *tags, *cuid;
  iptv_mux_t *by_cuid = NULL;
  char custom[512], name2[128], buf[32], *moduleid, *n;

  url = htsmsg_get_str(item, "m3u-url");
  cuid = htsmsg_get_str(item, "CUID");

  if (url == NULL ||
      (strncmp(url, "file://", 7) &&
       strncmp(url, "pipe://", 7) &&
       strncmp(url, "http://", 7) &&
       strncmp(url, "https://", 8) &&
       strncmp(url, "rtsp://", 7) &&
       strncmp(url, "rtsps://", 8) &&
       strncmp(url, "udp://", 6) &&
       strncmp(url, "rtp://", 6)))
    return;

  epgid = htsmsg_get_str(item, "tvh-chnum");
  if (!epgid) epgid = htsmsg_get_str(item, "tvg-chno");
  if (!epgid) epgid = htsmsg_get_str(item, "channel-number");
  chnum2 = epgid ? channel_get_number_from_str(epgid) : 0;

  muxprio = htsmsg_get_s32_or_default(item, "tvh-prio", -1);
  smuxprio = htsmsg_get_s32_or_default(item, "tvh-sprio", -1);

  if (chnum2 > 0) {
    chnum += chnum2;
  } else if (chnum) {
    if (chnum % CHANNEL_SPLIT)
      chnum += *total;
    else
      chnum += (int64_t)*total * CHANNEL_SPLIT;
  }

  name = htsmsg_get_str(item, "m3u-name");
  if (name == NULL)
    name = "";

  logo = htsmsg_get_str(item, "tvg-logo");
  if (logo == NULL)
    logo = htsmsg_get_str(item, "logo");

  epgid = htsmsg_get_str(item, "tvg-id");
  moduleid = alloca(64);
  epgcfg = _epgcfg_from_str(htsmsg_get_str(item, "tvh-epg"), moduleid, 64);
  tags = htsmsg_get_str(item, "tvh-tags");
  if (!tags) tags = htsmsg_get_str(item, "group-title");
  if (tags) {
    tags = n = tvh_strdupa(tags);
    while (*n) {
      if (*n == '|')
        *n = '\n';
      n++;
    }
  }

  urlinit(&u);
  urlinit(&u2);
  url2 = url;
  custom[0] = '\0';

  if (strncmp(url, "pipe://", 7) == 0)
    goto skip_url;

  if (strncmp(url, "http://", 7) == 0 ||
      strncmp(url, "https://", 8) == 0) {
    conf = htsmsg_get_list(item, "m3u-http-headers");
    if (conf) {
      l = 0;
      HTSMSG_FOREACH(f, conf)
        if ((n = (char *)htsmsg_field_get_str(f)) != NULL)
          tvh_strlcatf(custom, sizeof(custom), l, "%s\n", n);
    }
  }

  if (urlparse(url, &u))
    goto end;
  if (u.host == NULL || u.host[0] == '\0')
    goto end;

  /* Share the effective URL normalization with playlist validation. */
  if (!http_args_empty(remove_args) && !iptv_auto_remove_url_args(&u, remove_args))
    url = url2 = u.raw;

  if (iptv_comparison_url(&u, &u2, ignore_args, ignore_path))
    goto end;
  if (u2.raw) url2 = u2.raw;

skip_url:
  if (last_url) {
    if (name[0])
      snprintf(n = name2, sizeof(name2), "%s - %s", last_url, name);
    else
      n = (char *)last_url;
  } else {
    n = (char *)name;
  }

  /* CUID takes precedence. URL matching only adopts a legacy mux with
   * no CUID, never a mux already belonging to another stable identity. */
  if (migration) {
    by_cuid = planned;
  } else if (cuid) {
    LIST_FOREACH(mm, &in->mn_muxes, mm_network_link) {
      im = (iptv_mux_t *)mm;
      if (im->mm_iptv_cuid && strcmp(im->mm_iptv_cuid, cuid) == 0) {
        by_cuid = im;
        break;
      }
    }
  }
  LIST_FOREACH(mm, &in->mn_muxes, mm_network_link) {
    im = (iptv_mux_t *)mm;
    if ((by_cuid && im == by_cuid) ||
        (!migration && !by_cuid && !im->mm_iptv_cuid &&
         strcmp(im->mm_iptv_url_cmpid ?: (im->mm_iptv_url ?: ""), url2) == 0)) {
      if (cuid && !im->mm_iptv_cuid) {
        im->mm_iptv_cuid = strdup(cuid);
        idnode_changed(&im->mm_id);
      }
      if (by_cuid && strcmp(im->mm_iptv_url_cmpid ?: "", url2) != 0) {
        /* G3-AO: update config URL; current stream uses its own URL snapshot.
         * Next mux start will use the newly configured URL. */
        iptv_url_set(&im->mm_iptv_url, &im->mm_iptv_url_sane,
                     url, 1, 1);
        free(im->mm_iptv_url_cmpid);
        im->mm_iptv_url_cmpid = strdup(url2);
        idnode_changed(&im->mm_id);
      }
      im->im_delete_flag = 0;
      change = 0;
      tags_changed = 0;
      name_changed = strcmp(im->mm_iptv_svcname ?: "", name) != 0;
      /* The HTTP download callback holds global_lock; file/pipe not audited. */
      can_notify = name_changed &&
                   (!strncmp(in->in_url ?: "", "http://", 7) ||
                    !strncmp(in->in_url ?: "", "https://", 8));
      if (can_notify &&
          iptv_auto_channel_snapshots_take(mm, &name_snapshots,
                                           &name_snapshots_count))
        can_notify = 0;
      if (name_changed) {
        free(im->mm_iptv_svcname);
        im->mm_iptv_svcname = strdup(name);
        change = 1;
      }
      if (im->mm_iptv_chnum != chnum) {
        mpegts_network_bouquet_trigger((mpegts_network_t *)in, 0); /* propagate LCN change */
        im->mm_iptv_chnum = chnum;
        change = 1;
      }
      if ((im->mm_iptv_muxname == NULL || im->mm_iptv_muxname[0] == '\0') && n && *n) {
        free(im->mm_iptv_muxname);
        im->mm_iptv_muxname = strdup(n);
        change = 1;
      }
      if (strcmp(im->mm_iptv_icon ?: "", logo ?: "")) {
        /*
         * G3BB: refresh playlist-owned channel icons conservatively.
         * Only absolute HTTP(S) URLs, one mapped service per channel,
         * and preserve icons that differ from the old playlist URL.
         */
        const char *old_logo = im->mm_iptv_icon;
        int refresh_icons =
          old_logo && logo &&
          ((!strncmp(old_logo, "http://", 7) ||
            !strncmp(old_logo, "https://", 8)) &&
           (!strncmp(logo, "http://", 7) ||
            !strncmp(logo, "https://", 8))) &&
          (!strncmp(in->in_url ?: "", "http://", 7) ||
           !strncmp(in->in_url ?: "", "https://", 8));

        if (refresh_icons) {
          mpegts_service_t *ms;
          idnode_list_mapping_t *ilm;

          LIST_FOREACH(ms, &mm->mm_services, s_dvb_mux_link) {
            LIST_FOREACH(ilm, &ms->s_channels, ilm_in1_link) {
              channel_t *ch = (channel_t *)ilm->ilm_in2;
              idnode_list_mapping_t *link;
              int links = 0;

              LIST_FOREACH(link, &ch->ch_services, ilm_in2_link)
                links++;

              if (links != 1 || !ch->ch_icon ||
                  strcmp(ch->ch_icon, old_logo))
                continue;

              if (channel_set_icon(ch, logo))
                idnode_changed(&ch->ch_id);
            }
          }
        }

        free(im->mm_iptv_icon);
        im->mm_iptv_icon = logo ? strdup(logo) : NULL;
        change = 1;
      }
      if (strcmp(im->mm_iptv_epgid ?: "", epgid ?: "")) {
        free(im->mm_iptv_epgid);
        im->mm_iptv_epgid = epgid ? strdup(epgid) : NULL;
        change = 1;
      }
      if (strcmp(im->mm_iptv_hdr ?: "", custom)) {
        free(im->mm_iptv_hdr);
        im->mm_iptv_hdr = strdup(custom);
        change = 1;
      }
      if (strcmp(im->mm_iptv_tags ?: "", tags ?: "")) {
        free(im->mm_iptv_tags);
        im->mm_iptv_tags = tags ? strdup(tags) : NULL;
        tags_changed = 1;
        change = 1;
      }
      if (epgcfg >= 0 && im->mm_epg != epgcfg) {
        im->mm_epg = epgcfg;
        change = 1;
      }
      if (moduleid[0] && strcmp(im->mm_epg_module_id ?: "", moduleid)) {
        free(im->mm_epg_module_id);
        im->mm_epg_module_id = strdup(moduleid);
        change = 1;
      }
      if (muxprio >= 0 && im->mm_iptv_priority != muxprio) {
        im->mm_iptv_priority = muxprio;
        change = 1;
      }
      if (smuxprio >= 0 && im->mm_iptv_streaming_priority != smuxprio) {
        im->mm_iptv_streaming_priority = smuxprio;
        change = 1;
      }
      if (change)
        idnode_notify_changed(&im->mm_id);

      if (tags_changed &&
          (!strncmp(in->in_url ?: "", "http://", 7) ||
           !strncmp(in->in_url ?: "", "https://", 8))) {
        g3aw_map_existing_channel_tags(mm);
        g3aw_reconcile_obsolete_owned_tags(mm);
      }

      if (can_notify) {
        for (k = 0; k < name_snapshots_count; k++) {
          channel_t *ch = name_snapshots[k].channel;
          const char *new_name = channel_get_name(ch, NULL);
          if (strcmp(name_snapshots[k].old_name, new_name ?: ""))
            htsp_channel_update(ch);
        }
      }
      iptv_auto_channel_snapshots_free(name_snapshots,
                                       name_snapshots_count);
      (*total)++;
      goto end;
    }
  }


  conf = htsmsg_create_map();
  htsmsg_add_str(conf, "iptv_url", url);
  htsmsg_add_str(conf, "iptv_url_cmpid", url2);
  if (cuid) htsmsg_add_str(conf, "iptv_cuid", cuid);
  if (n)
    htsmsg_add_str(conf, "iptv_muxname", n);
  if (name)
    htsmsg_add_str(conf, "iptv_sname", name);
  if (chnum) {
    snprintf(buf, sizeof(buf), "%ld.%ld",
             (long)(chnum / CHANNEL_SPLIT), (long)(chnum % CHANNEL_SPLIT));
    htsmsg_add_str(conf, "channel_number", buf);
  }
  if (logo)
    htsmsg_add_str(conf, "iptv_icon", logo);
  if (epgid)
    htsmsg_add_str(conf, "iptv_epgid", epgid);
  if (tags)
    htsmsg_add_str(conf, "iptv_tags", tags);
  if (!in->in_scan_create && !(in->mn_skipinitscan && in->in_service_id))
    htsmsg_add_s32(conf, "scan_result", MM_SCAN_OK);
  if (custom[0])
    htsmsg_add_str(conf, "iptv_hdr", custom);
  if (epgcfg >= 0)
    htsmsg_add_s32(conf, "epg", epgcfg);
  if (moduleid[0])
    htsmsg_add_str(conf, "epg_module_id", moduleid);
  if (in->in_tsid_accept_zero_value)
    htsmsg_add_s32(conf, "tsid_zero", 1);
  if (!htsmsg_get_s64(item, "vlc-program", &vlcprog) &&
      vlcprog > 1 && vlcprog < 8191)
    htsmsg_add_s32(conf, "sid_filter", vlcprog);
  if (muxprio >= 0)
    htsmsg_add_s32(conf, "priority", muxprio);
  if (smuxprio >= 0)
    htsmsg_add_s32(conf, "spriority", smuxprio);

  im = iptv_mux_create0(in, NULL, conf);
  if (im)
    iptv_mux_post_create(im);
  htsmsg_destroy(conf);

  if (im) {
    idnode_changed(&im->mm_id);
    (*total)++;
    (*count)++;
  }

end:
  if (u.raw != u2.raw)
    urlreset(&u2);
  urlreset(&u);
}

/*
 *
 */
static int
iptv_auto_network_process_m3u(iptv_network_t *in, char *data,
                              const char *last_url,
                              const char *host_url,
                              http_arg_list_t *remove_args,
                              http_arg_list_t *ignore_args,
                              int ignore_path,
                              int64_t chnum)
{
  int total = 0, count = 0;
  htsmsg_t *m, *items, *item;
  htsmsg_field_t *f;
  int ret = 0, migration = 0;
  iptv_cuid_plan_t *plan = NULL;
  size_t nplan = 0, i = 0;

  m = parse_m3u(data, in->in_ctx_charset, host_url);
  items = m ? htsmsg_get_list(m, "items") : NULL;
  if ((m && htsmsg_get_bool_or_default(m, "incomplete-extinf", 0)) ||
      iptv_validate_playlist_items(in, items, remove_args, ignore_args, ignore_path)) {
    if (m) htsmsg_destroy(m);
    tvherror(LS_IPTV, "Invalid playlist item; no mux changes applied");
    return -1;
  }
  if (items)
    migration = iptv_reconcile_cuids(in, items, remove_args, ignore_args,
                                    ignore_path, &plan, &nplan, NULL, NULL, NULL);
  if (items && (migration < 0 || (!migration && g3an_preflight(in, items)))) {
    htsmsg_destroy(m);
    return -1;
  }
  if (items) {
    HTSMSG_FOREACH(f, items) {
      if ((item = htsmsg_field_get_map(f)) == NULL) continue;
      iptv_auto_network_process_m3u_item(in, last_url,
                                         remove_args, ignore_args, ignore_path,
                                         chnum, item, &total, &count,
                                         migration, migration ? plan[i].mux : NULL);
      i++;
    }
  }
  if ((size_t)total != i) {
    tvherror(LS_IPTV, "Incomplete playlist import; obsolete mux removal inhibited");
    ret = -1;
  }
  if (migration > 0) {
    if ((size_t)total == nplan) {
      for (i = 0; i < nplan; i++) {
        if (!plan[i].replacement) continue;
        free(plan[i].mux->mm_iptv_cuid);
        plan[i].mux->mm_iptv_cuid = plan[i].replacement;
        plan[i].replacement = NULL;
        idnode_changed(&plan[i].mux->mm_id);
      }
    } else {
      tvherror(LS_IPTV, "Incomplete CUID import; obsolete mux removal inhibited");
      ret = -1;
    }
    for (i = 0; i < nplan; i++) {
      free(plan[i].replacement);
      free(plan[i].url);
    }
    free(plan);
  }
  htsmsg_destroy(m);
  if (total == 0)
    ret = -1;
  else
    tvhinfo(LS_IPTV, "m3u parse: %d new mux(es) in network '%s' (total %d)",
            count, in->mn_network_name, total);
  return ret;
}

/*
 *
 */
static void
iptv_auto_url_args(iptv_network_t *in, http_arg_list_t *remove_args,
                   http_arg_list_t *ignore_args)
{
  int n, i;
  char *argv[32], *removes, *ignores;

  http_arg_init(remove_args);
  if (in->in_remove_args) {
    removes = tvh_strdupa(in->in_remove_args);
    n = http_tokenize(removes, argv, ARRAY_SIZE(argv), -1);
    for (i = 0; i < n; i++)
      http_arg_set(remove_args, argv[i], NULL);
  }

  http_arg_init(ignore_args);
  if (in->in_ignore_args) {
    ignores = tvh_strdupa(in->in_ignore_args);
    n = http_tokenize(ignores, argv, ARRAY_SIZE(argv), -1);
    for (i = 0; i < n; i++)
      http_arg_set(ignore_args, argv[i], NULL);
  }
}

#define IPTV_NETWORK_SETTINGS "input/iptv/networks/%s"
#define IPTV_TRANSITION_NAME ".playlist-transition"
#define IPTV_TRANSITION_MARKER IPTV_NETWORK_SETTINGS "/" IPTV_TRANSITION_NAME
#define IPTV_MUX_SETTINGS IPTV_NETWORK_SETTINGS "/muxes"

#define IPTV_PLAYLIST_LIMIT (1024 * 1024)

static int
iptv_transition_playlist_directory(const char *url)
{
  char *path, *base;
  int fd = -1;

  if (!url || strncmp(url, "file:///", 8))
    return -1;
  path = strdup(url + 7);
  if (!path) return -1;
  base = strrchr(path, '/');
  if (base && base != path && !strcmp(base + 1, "playlist.m3u") &&
      !strpbrk(path, "?#%")) {
    *base = 0;
    fd = tvh_open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW, 0);
  }
  free(path);
  return fd;
}

static char *
iptv_transition_playlist_hash(int dir)
{
  int fd;
  struct stat st;
  char *text, *hash = NULL;
  size_t used = 0;
  ssize_t len;

  fd = openat(dir, "playlist.m3u", O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) return NULL;
  if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
      st.st_size > IPTV_PLAYLIST_LIMIT)
    goto done;
  text = malloc(st.st_size + 1);
  if (!text) goto done;
  while (used < st.st_size) {
    len = read(fd, text + used, st.st_size - used);
    if (len < 0 && errno == EINTR) continue;
    if (len <= 0) break;
    used += len;
  }
  if (used == st.st_size && !memchr(text, 0, used)) {
    char extra;
    if (read(fd, &extra, 1) == 0) {
      text[used] = 0;
      hash = sha256sum(text, 1);
    }
  }
  free(text);

done:
  close(fd);
  return hash;
}

static int
iptv_transition_replace_playlist(int dir, const char *text)
{
  const char *temporary = ".playlist-transition.m3u";
  int fd, rc;

  /* A previous attempt can leave this file. Remove the directory entry
   * before opening a fresh private inode. Do not follow symlinks. */
  if (unlinkat(dir, temporary, 0) && errno != ENOENT)
    return -1;
  fd = openat(dir, temporary, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  if (fd < 0) return -1;
  rc = tvh_write(fd, text, strlen(text)) || fsync(fd);
  if (close(fd)) rc = -1;
  if (rc) return -1;
  if (renameat(dir, temporary, dir, "playlist.m3u")) return -1;
  return fsync(dir);
}

static int
iptv_transition_uuid(const char *uuid)
{
  return uuid && strlen(uuid) == 32 &&
         strspn(uuid, "0123456789abcdef") == 32;
}

static int
iptv_transition_settings(htsmsg_t *record, htsmsg_t *row)
{
  htsmsg_t *conf = record ? htsmsg_get_map(record, "config") : NULL;
  const char *old_cuid = htsmsg_get_str(row, "old_cuid");
  const char *old_url = htsmsg_get_str(row, "old_url");
  const char *old_cmp = htsmsg_get_str(row, "old_cmp");
  const char *new_cuid = htsmsg_get_str(row, "cuid");
  const char *new_url = htsmsg_get_str(row, "url");
  const char *cuid, *url, *cmp;

  if (!conf || !old_url || !old_cmp || !new_url ||
      !g3an_valid_cuid(old_cuid) || !g3an_valid_cuid(new_cuid))
    return -1;
  cuid = htsmsg_get_str(conf, "iptv_cuid");
  url = htsmsg_get_str(conf, "iptv_url");
  cmp = htsmsg_get_str(conf, "iptv_url_cmpid") ?: "";
  if (!cuid || !url)
    return -1;
  if ((strcmp(cuid, new_cuid) || strcmp(url, new_url) || strcmp(cmp, new_url)) &&
      (strcmp(cuid, old_cuid) || strcmp(url, old_url) || strcmp(cmp, old_cmp)))
    return -1;
  if (htsmsg_set_str2(conf, "iptv_cuid", new_cuid) ||
      htsmsg_set_str2(conf, "iptv_url", new_url) ||
      htsmsg_set_str2(conf, "iptv_url_cmpid", new_url))
    return -1;
  htsmsg_t *metadata = htsmsg_get_map(row, "metadata");
  htsmsg_field_t *field;
  if (metadata) HTSMSG_FOREACH(field, metadata) {
    const char *name = htsmsg_field_name(field);
    const char *value = htsmsg_field_get_str(field);
    htsmsg_field_t *stored = htsmsg_field_find(conf, name);
    if (!value) return -1;
    if (stored) {
      if (htsmsg_field_set_str_force(stored, value)) return -1;
    } else {
      htsmsg_add_str(conf, name, value);
    }
  }
  return 0;
}

static char *
iptv_transition_record_hash(htsmsg_t *record)
{
  char *data = htsmsg_json_serialize_to_str(record, 0);
  char *hash = data ? sha256sum(data, 1) : NULL;

  free(data);
  return hash;
}

static int
iptv_transition_record_matches(htsmsg_t *record, const char *expected)
{
  char *hash = iptv_transition_record_hash(record);
  int same = hash && iptv_cuid_same_text(hash, expected);

  free(hash);
  return same;
}

static bouquet_t *
iptv_transition_bouquet(iptv_network_t *in)
{
  mpegts_network_t *mn = (mpegts_network_t *)in;
  char source[128];

  if (!mn->mn_bouquet || mn->mn_bouquet_source(mn, source, sizeof(source)))
    return NULL;
  return bouquet_find_by_source(NULL, source, 0);
}

/* Replay the durable decision before creating any of the affected idnodes. */
int
iptv_auto_recover_playlist(iptv_network_t *in)
{
  char ubuf[UUID_HEX_SIZE], directory[PATH_MAX];
  const char *uuid = idnode_uuid_as_str(&in->mn_id, ubuf);
  htsmsg_t *journal, *rows, *muxes, *records, *retired, *channels, *tags;
  htsmsg_field_t *field;
  const char *playlist = NULL, *bouquet_id = NULL;
  bouquet_t *bouquet = NULL;
  htsmsg_t *bouquet_next = NULL;
  char *old_hash = NULL, *new_hash = NULL;
  int fd, playlist_dir = -1, replace = 0, rc = -1;
  int enabled = in->mn_enabled, version;
  size_t accounted = 0, expected = 0;
  int64_t started, write_started = 0;

  if (!hts_settings_exists(IPTV_TRANSITION_MARKER, uuid))
    return 0;
  started = getmonoclock();
  in->mn_enabled = 0;
  journal = hts_settings_load(IPTV_TRANSITION_MARKER, uuid);
  rows = journal ? htsmsg_get_map(journal, "muxes") : NULL;
  channels = journal ? htsmsg_get_map(journal, "channels") : NULL;
  tags = journal ? htsmsg_get_map(journal, "tags") : NULL;
  muxes = hts_settings_load_r(1, IPTV_MUX_SETTINGS, uuid);
  records = htsmsg_create_map();
  retired = htsmsg_create_map();
  version = journal ? htsmsg_get_u32_or_default(journal, "version", 0) : 0;
  if (!rows || !muxes || (version < 1 || version > 4))
    goto done;
  if (version >= 2) {
    const char *current_url = htsmsg_get_str(journal, "playlist_url");
    const char *prior_hash = htsmsg_get_str(journal, "playlist_old");
    playlist = htsmsg_get_str(journal, "playlist");
    if (!iptv_cuid_same_text(current_url, in->in_url) || !prior_hash || !playlist ||
        strnlen(playlist, IPTV_PLAYLIST_LIMIT + 1) > IPTV_PLAYLIST_LIMIT)
      goto done;
    playlist_dir = iptv_transition_playlist_directory(current_url);
    if (playlist_dir < 0) goto done;
    old_hash = iptv_transition_playlist_hash(playlist_dir);
    new_hash = sha256sum(playlist, 1);
    if (!old_hash || !new_hash)
      goto done;
    replace = strcmp(old_hash, new_hash) != 0;
    if (replace && strcmp(old_hash, prior_hash))
      goto done;
    if (enabled != htsmsg_get_bool_or_default(journal, "enabled", 0))
      goto done;
  }
  if (version == 4) {
    htsmsg_t *row = htsmsg_get_map(journal, "bouquet"), *existing;
    bouquet_id = row ? htsmsg_get_str(row, "uuid") : NULL;
    bouquet_next = row ? htsmsg_get_map(row, "next") : NULL;
    bouquet = iptv_transition_bouquet(in);
    if (!bouquet || !iptv_transition_uuid(bouquet_id) ||
        bouquet != bouquet_find_by_uuid(bouquet_id) || !bouquet_next ||
        !htsmsg_get_map(bouquet_next, "services"))
      goto done;
    existing = hts_settings_load("bouquet/%s", bouquet_id);
    int valid = existing &&
        (iptv_transition_record_matches(existing, htsmsg_get_str(row, "before")) ||
         iptv_transition_record_matches(existing, htsmsg_get_str(row, "after")));
    if (existing) htsmsg_destroy(existing);
    if (!valid) goto done;
  }
  /* A crash can leave settings' temporary file next to a committed mux. */
  HTSMSG_FOREACH(field, muxes)
    if (iptv_transition_uuid(htsmsg_field_name(field))) expected++;
  HTSMSG_FOREACH(field, rows) {
    const char *id = htsmsg_field_name(field);
    htsmsg_t *row = htsmsg_field_get_map(field);
    htsmsg_t *record;
    htsmsg_t *added;
    const char *retire_hash;

    if (!row || !iptv_transition_uuid(id) ||
        htsmsg_get_map(records, id) || htsmsg_field_find(retired, id))
      goto done;
    record = htsmsg_get_map(muxes, id);
    if (record) accounted++;
    added = version >= 3 ? htsmsg_get_map(row, "create") : NULL;
    retire_hash = version >= 3 ? htsmsg_get_str(row, "retire_hash") : NULL;
    if (retire_hash) {
      if (added || (record && !iptv_transition_record_matches(record, retire_hash)))
        goto done;
      htsmsg_add_u32(retired, id, 1);
      continue;
    }
    if (added) {
      if (record && !iptv_transition_record_matches(record, htsmsg_get_str(row, "create_hash")))
        goto done;
      record = added;
    } else if (!record || iptv_transition_settings(record, row)) {
      goto done;
    }
    htsmsg_add_msg(records, id, htsmsg_copy(record));
  }
  if (htsmsg_is_empty(records) || accounted != expected)
    goto done;
  if (channels) HTSMSG_FOREACH(field, channels) {
    const char *id = htsmsg_field_name(field);
    htsmsg_t *row = htsmsg_field_get_map(field);
    htsmsg_t *existing;
    int valid;
    if (!iptv_transition_uuid(id) || !row || !htsmsg_get_map(row, "next"))
      goto done;
    existing = hts_settings_load("channel/config/%s", id);
    valid = existing ?
        (iptv_transition_record_matches(existing, htsmsg_get_str(row, "before")) ||
         iptv_transition_record_matches(existing, htsmsg_get_str(row, "after"))) :
        !htsmsg_get_str(row, "before");
    if (existing) htsmsg_destroy(existing);
    if (!valid) goto done;
  }
  if (tags) HTSMSG_FOREACH(field, tags) {
    const char *id = htsmsg_field_name(field);
    htsmsg_t *row = htsmsg_field_get_map(field), *existing;
    const char *verify;
    if (!iptv_transition_uuid(id) || !row)
      goto done;
    verify = htsmsg_get_str(row, "verify");
    if (!verify && !htsmsg_get_map(row, "next"))
      goto done;
    existing = hts_settings_load("channel/tag/%s", id);
    if (existing) {
      int valid = iptv_transition_record_matches(existing, verify ?: htsmsg_get_str(row, "after"));
      htsmsg_destroy(existing);
      if (!valid) goto done;
    } else if (verify) {
      goto done;
    }
  }
  write_started = getmonoclock();
  HTSMSG_FOREACH(field, records)
    if (hts_settings_save_durable(htsmsg_field_get_map(field), IPTV_MUX_SETTINGS "/%s",
                                  uuid, htsmsg_field_name(field)))
      goto done;
  if (!htsmsg_is_empty(retired)) {
    if (snprintf(directory, sizeof(directory), "%s/" IPTV_MUX_SETTINGS,
                 hts_settings_get_root(), uuid) >= sizeof(directory))
      goto done;
    fd = tvh_open(directory, O_RDONLY | O_DIRECTORY | O_NOFOLLOW, 0);
    if (fd < 0) goto done;
    HTSMSG_FOREACH(field, retired) {
      if (unlinkat(fd, htsmsg_field_name(field), 0) && errno != ENOENT) {
        close(fd);
        goto done;
      }
    }
    if (fsync(fd)) {
      close(fd);
      goto done;
    }
    close(fd);
  }
  if (version >= 2) {
    char *current_hash = iptv_transition_playlist_hash(playlist_dir);
    int unchanged = current_hash && !strcmp(current_hash, old_hash);
    free(current_hash);
    if (!unchanged || (replace ? iptv_transition_replace_playlist(playlist_dir, playlist) :
                       fsync(playlist_dir)))
      goto done;
  }
  if (tags) HTSMSG_FOREACH(field, tags) {
    htsmsg_t *row = htsmsg_field_get_map(field);
    htsmsg_t *next = htsmsg_get_map(row, "next");
    if (next && hts_settings_save_durable(next, "channel/tag/%s", htsmsg_field_name(field)))
      goto done;
  }
  if (channels) HTSMSG_FOREACH(field, channels) {
    htsmsg_t *row = htsmsg_field_get_map(field);
    if (hts_settings_save_durable(htsmsg_get_map(row, "next"), "channel/config/%s",
                                  htsmsg_field_name(field)))
      goto done;
  }
  if (bouquet_next && hts_settings_save_durable(bouquet_next, "bouquet/%s", bouquet_id))
    goto done;
  if (snprintf(directory, sizeof(directory), "%s/" IPTV_NETWORK_SETTINGS,
               hts_settings_get_root(), uuid) >= sizeof(directory))
    goto done;
  fd = tvh_open(directory, O_RDONLY | O_DIRECTORY | O_NOFOLLOW, 0);
  if (fd < 0) goto done;
  if (!unlinkat(fd, IPTV_TRANSITION_NAME, 0) && !fsync(fd))
    rc = 0;
  close(fd);

done:
  free(old_hash);
  free(new_hash);
  if (playlist_dir >= 0) close(playlist_dir);
  if (!rc && version >= 2) {
    if (bouquet_next) {
      /* bouquet_init() has already loaded the old service list. */
      if (bouquet->bq_services_waiting) htsmsg_destroy(bouquet->bq_services_waiting);
      bouquet->bq_services_waiting = htsmsg_copy(htsmsg_get_map(bouquet_next, "services"));
      bouquet->bq_services_seen = htsmsg_get_u32_or_default(bouquet_next, "services_seen", 0);
    }
    in->mn_enabled = enabled;
  }
  if (rc && channels) HTSMSG_FOREACH(field, channels) {
    const char *id = htsmsg_field_name(field);
    if (iptv_transition_uuid(id)) channel_block_at_startup(id);
  }
  if (rc && (bouquet = iptv_transition_bouquet(in))) {
    char bbuf[UUID_HEX_SIZE];
    const char *id = idnode_uuid_as_str(&bouquet->bq_id, bbuf);
    htsmsg_t *configs = hts_settings_load("channel/config");
    if (configs) {
      HTSMSG_FOREACH(field, configs) {
        htsmsg_t *conf = htsmsg_field_get_map(field);
        if (conf && iptv_transition_uuid(htsmsg_field_name(field)) &&
            iptv_cuid_same_text(htsmsg_get_str(conf, "bouquet"), id))
          channel_block_at_startup(htsmsg_field_name(field));
      }
      htsmsg_destroy(configs);
    }
  }
  if (rc && tags) HTSMSG_FOREACH(field, tags) {
    const char *id = htsmsg_field_name(field);
    htsmsg_t *row = htsmsg_field_get_map(field);
    if (iptv_transition_uuid(id) && row && htsmsg_get_map(row, "next"))
      channel_block_at_startup(id);
  }
  if (journal) htsmsg_destroy(journal);
  if (muxes) htsmsg_destroy(muxes);
  htsmsg_destroy(records);
  htsmsg_destroy(retired);
  if (rc)
    tvherror(LS_IPTV, "IPTV transition recovery blocked for network %s", uuid);
  else
    tvhinfo(LS_IPTV, "IPTV transition recovered for network %s in %"PRId64
            " us, persistence %"PRId64" us", uuid, getmonoclock() - started,
            getmonoclock() - write_started);
  return rc;
}

static int
iptv_transition_metadata(iptv_network_t *in, htsmsg_t *row, htsmsg_t *item,
                         size_t position, iptv_mux_t *im)
{
  const char *name = htsmsg_get_str(item, "m3u-name") ?: "";
  const char *epg = htsmsg_get_str(item, "tvg-id") ?: "";
  const char *logo = htsmsg_get_str(item, "tvg-logo");
  const char *number = htsmsg_get_str(item, "tvh-chnum");
  int64_t chnum;
  char str[64];
  htsmsg_t *metadata = htsmsg_add_msg(row, "metadata", htsmsg_create_map());

  if (!logo) logo = htsmsg_get_str(item, "logo") ?: "";
  if (!number) number = htsmsg_get_str(item, "tvg-chno");
  if (!number) number = htsmsg_get_str(item, "channel-number");
  chnum = number ? channel_get_number_from_str(number) : 0;
  if (chnum > 0) {
    chnum += in->in_channel_number;
  } else {
    chnum = in->in_channel_number;
    if (chnum)
      chnum += chnum % CHANNEL_SPLIT ? position : position * CHANNEL_SPLIT;
  }
  snprintf(str, sizeof(str), "%ld.%ld",
           (long)(chnum / CHANNEL_SPLIT), (long)(chnum % CHANNEL_SPLIT));
  htsmsg_add_str(metadata, "iptv_sname", name);
  htsmsg_add_str(metadata, "iptv_epgid", epg);
  htsmsg_add_str(metadata, "iptv_icon", logo);
  htsmsg_add_str(metadata, "channel_number", str);
  return !im || strcmp(im->mm_iptv_svcname ?: "", name) ||
         strcmp(im->mm_iptv_epgid ?: "", epg) ||
         strcmp(im->mm_iptv_icon ?: "", logo) ||
         im->mm_iptv_chnum != chnum;
}

static int
iptv_transition_mux_busy(mpegts_mux_t *mm)
{
  mpegts_service_t *ms;
  idnode_list_mapping_t *ilm;

  if (mm->mm_active || iptv_auto_mux_has_pending_dvr(mm))
    return 1;
  LIST_FOREACH(ms, &mm->mm_services, s_dvb_mux_link) {
    LIST_FOREACH(ilm, &ms->s_channels, ilm_in1_link) {
      channel_t *ch = (channel_t *)ilm->ilm_in2;
      if (!LIST_EMPTY(&ch->ch_subscriptions))
        return 1;
    }
  }
  return 0;
}

static int
iptv_transition_attested(htsmsg_t *list, const char *value)
{
  htsmsg_field_t *field;
  int matches = 0;

  if (list) HTSMSG_FOREACH(field, list)
    if (iptv_cuid_same_text(htsmsg_field_get_str(field), value))
      matches++;
  return matches == 1;
}

static size_t
iptv_transition_list_count(htsmsg_t *list)
{
  htsmsg_field_t *field;
  size_t count = 0;

  if (list) HTSMSG_FOREACH(field, list) count++;
  return count;
}

static char *
iptv_transition_group_text(htsmsg_t *item)
{
  const char *value = htsmsg_get_str(item, "tvh-tags");
  char *result, *p;

  if (!value) value = htsmsg_get_str(item, "group-title");
  result = strdup(value ?: "");
  if (result)
    for (p = result; *p; p++)
      if (*p == '|') *p = '\n';
  return result;
}

static int
iptv_transition_channel_record(htsmsg_t *channels, const char *id,
                               htsmsg_t *next, const char *before)
{
  char *after = iptv_transition_record_hash(next);
  htsmsg_t *row;

  if (!after) {
    htsmsg_destroy(next);
    return -1;
  }
  row = htsmsg_add_msg(channels, id, htsmsg_create_map());
  htsmsg_add_msg(row, "next", next);
  if (before) htsmsg_add_str(row, "before", before);
  htsmsg_add_str(row, "after", after);
  free(after);
  return 0;
}

/* Prepare the same ownership decisions as G3AW without linking any live
 * objects. The journal materializes the channel and mux records together. */
static const char *
iptv_transition_tag(htsmsg_t *tags, const char *name, char id[UUID_HEX_SIZE])
{
  channel_tag_t *tag = channel_tag_find_by_name(name, 0);
  htsmsg_field_t *field;
  tvh_uuid_t uuid;
  htsmsg_t *conf;

  if (tag) {
    idnode_uuid_as_str(&tag->ct_id, id);
    if (!htsmsg_field_find(tags, id)) {
      conf = hts_settings_load("channel/tag/%s", id);
      if (!conf) return NULL;
      char *hash = iptv_transition_record_hash(conf);
      htsmsg_destroy(conf);
      if (!hash) return NULL;
      htsmsg_t *row = htsmsg_add_msg(tags, id, htsmsg_create_map());
      htsmsg_add_str(row, "verify", hash);
      free(hash);
    }
    return id;
  }
  HTSMSG_FOREACH(field, tags) {
    htsmsg_t *row = htsmsg_field_get_map(field);
    conf = htsmsg_get_map(row, "next");
    if (conf && !strcasecmp(name, htsmsg_get_str(conf, "name") ?: ""))
      return htsmsg_field_name(field);
  }
  if (uuid_set(&uuid, NULL)) return NULL;
  uuid_get_hex(&uuid, id);
  if (idnode_find(id, NULL, NULL) || htsmsg_field_find(tags, id))
    return NULL;
  conf = htsmsg_create_map();
  htsmsg_add_str(conf, "name", name);
  htsmsg_add_bool(conf, "enabled", 1);
  return iptv_transition_channel_record(tags, id, conf, NULL) ? NULL : id;
}

static int
iptv_transition_owned_link(char **ledger, const char *channel, const char *tag,
                           int add)
{
  char line[67], *p, *next;
  size_t len = strlen(*ledger);
  snprintf(line, sizeof(line), "%s:%s\n", channel, tag);
  if (add) {
    if (len > 1048576 - 66) return -1;
    next = realloc(*ledger, len + sizeof(line));
    if (!next) return -1;
    memcpy(next + len, line, sizeof(line));
    *ledger = next;
  } else {
    for (p = *ledger + 3; *p; p += 66) {
      if (!memcmp(p, line, 66)) {
        memmove(p, p + 66, strlen(p + 66) + 1);
        return 0;
      }
    }
    return -1;
  }
  return 0;
}

static int
iptv_transition_channel_tags(htsmsg_t *tags, htsmsg_t *conf, channel_t *ch,
                             const char *id, iptv_mux_t *im, const char *text,
                             htsmsg_t *desired, char **ledger)
{
  htsmsg_t *previous = htsmsg_get_list(conf, "tags");
  htsmsg_t *next = htsmsg_create_list();
  htsmsg_field_t *field;
  int rc = -1;

  if (previous) HTSMSG_FOREACH(field, previous) {
    const char *tag_id = htsmsg_field_get_str(field);
    channel_tag_t *tag = tag_id ? channel_tag_find_by_uuid(tag_id) : NULL;
    int remove = 0;
    if (!tag_id) goto done;
    if (tag && im && ch) {
      int owned = g3aw_managed_link_lookup(im, ch, tag);
      if (owned < 0) goto done;
      if (owned && g3aw_no_other_ledger_owner(im, ch, tag)) {
        char *old = im->mm_iptv_tags;
        im->mm_iptv_tags = (char *)text;
        remove = g3aw_evaluate_channel_tag_dependency(im, ch, tag) ==
                 G3AW_TAG_DEPENDENCY_OBSOLETE_CANDIDATE;
        im->mm_iptv_tags = old;
      }
    }
    if (remove) {
      if (iptv_transition_owned_link(ledger, id, tag_id, 0)) goto done;
    } else {
      htsmsg_add_str(next, NULL, tag_id);
    }
  }

  HTSMSG_FOREACH(field, desired) {
    char ubuf[UUID_HEX_SIZE];
    const char *name = htsmsg_field_get_str(field);
    const char *tag_id = name ? iptv_transition_tag(tags, name, ubuf) : NULL;
    if (!tag_id) goto done;
    if (iptv_transition_attested(next, tag_id)) continue;
    if (iptv_transition_owned_link(ledger, id, tag_id, 1)) goto done;
    htsmsg_add_str(next, NULL, tag_id);
  }
  htsmsg_delete_field(conf, "tags");
  htsmsg_add_msg(conf, "tags", next);
  next = NULL;
  rc = 0;
done:
  if (next) htsmsg_destroy(next);
  return rc;
}

static int
iptv_transition_groups(htsmsg_t *tags, htsmsg_t *channels, htsmsg_t *row,
                       iptv_cuid_plan_t *entry)
{
  iptv_mux_t *im = entry->mux;
  char *text = iptv_transition_group_text(entry->item);
  char *ledger = NULL;
  htsmsg_t *desired = NULL, *metadata;
  mpegts_service_t *ms;
  int rc = -1;

  if (!text) goto done;
  if (!strcmp(text, im->mm_iptv_tags ?: "")) { rc = 0; goto done; }
  ledger = strdup(tvh_str_default(im->mm_iptv_managed_tag_links, "v1\n"));
  desired = iptv_channel_tags(text);
  if (!ledger || !desired || strncmp(ledger, "v1\n", 3) ||
      (strlen(ledger) - 3) % 66)
    goto done;

  LIST_FOREACH(ms, &im->mm_services, s_dvb_mux_link) {
    idnode_list_mapping_t *link;
    LIST_FOREACH(link, &ms->s_channels, ilm_in1_link) {
      channel_t *ch = (channel_t *)link->ilm_in2;
      char ubuf[UUID_HEX_SIZE], *before;
      const char *id = idnode_uuid_as_str(&ch->ch_id, ubuf);
      htsmsg_t *conf;
      idnode_list_mapping_t *other;
      LIST_FOREACH(other, &ch->ch_services, ilm_in2_link)
        if (other->ilm_in1 != &ms->s_id) goto done;
      if (htsmsg_field_find(channels, id)) goto done;
      conf = hts_settings_load("channel/config/%s", id);
      if (!conf) goto done;
      before = iptv_transition_record_hash(conf);
      if (!before || iptv_transition_channel_tags(tags, conf, ch, id, im, text, desired, &ledger)) {
        free(before);
        htsmsg_destroy(conf);
        goto done;
      }
      int err = iptv_transition_channel_record(channels, id, conf, before);
      free(before);
      if (err) goto done;
    }
  }

  metadata = htsmsg_get_map(row, "metadata");
  htsmsg_add_str(metadata, "iptv_tags", text);
  htsmsg_add_str(metadata, "iptv_managed_tag_links", strlen(ledger) > 3 ? ledger : "");
  rc = 1;

done:
  free(text);
  free(ledger);
  if (desired) htsmsg_destroy(desired);
  return rc;
}

static int
iptv_transition_retire_channel(htsmsg_t *channels, channel_t *ch,
                               mpegts_mux_t *mm, htsmsg_t *attested, bouquet_t *bouquet)
{
  char ubuf[UUID_HEX_SIZE];
  const char *id = idnode_uuid_as_str(&ch->ch_id, ubuf);
  idnode_list_mapping_t *link;
  htsmsg_t *conf;
  char *before;
  int rc;

  if (!iptv_transition_attested(attested, id) ||
      (ch->ch_bouquet && ch->ch_bouquet != bouquet) ||
      !LIST_EMPTY(&ch->ch_subscriptions) || !LIST_EMPTY(&ch->ch_autorecs) ||
      !LIST_EMPTY(&ch->ch_timerecs))
    return -1;

  LIST_FOREACH(link, &ch->ch_services, ilm_in2_link) {
    service_t *service = (service_t *)link->ilm_in1;
    if (!idnode_is_instance(&service->s_id, &mpegts_service_class) ||
        ((mpegts_service_t *)service)->s_dvb_mux != mm)
      return -1;
  }
  if (htsmsg_get_map(channels, id)) return 0;
  conf = hts_settings_load("channel/config/%s", id);
  if (!conf) return -1;
  before = iptv_transition_record_hash(conf);
  if (!before) {
    htsmsg_destroy(conf);
    return -1;
  }

  iptv_mux_t *owner = (iptv_mux_t *)mm;
  if (owner->mm_iptv_managed_tag_links && *owner->mm_iptv_managed_tag_links) {
    char *ledger = strdup(owner->mm_iptv_managed_tag_links);
    htsmsg_t *none = htsmsg_create_list();
    int err = !ledger || strncmp(ledger, "v1\n", 3) || (strlen(ledger) - 3) % 66 ||
              iptv_transition_channel_tags(NULL, conf, ch, id, owner, "", none, &ledger) ||
              strstr(ledger, id);
    htsmsg_destroy(none);
    free(ledger);
    if (err) {
      free(before);
      htsmsg_destroy(conf);
      return -1;
    }
  }

  if (ch->ch_bouquet) htsmsg_delete_field(conf, "bouquet");

  /* Keep the channel UUID for historical DVR and EPG references. A
   * retired channel has no service and is hidden from normal PVR. */
  htsmsg_delete_field(conf, "enabled");
  htsmsg_add_bool(conf, "enabled", 0);
  htsmsg_delete_field(conf, "services");
  htsmsg_add_msg(conf, "services", htsmsg_create_list());
  rc = iptv_transition_channel_record(channels, id, conf, before);
  free(before);
  return rc;
}

static int
iptv_transition_mux_referenced(mpegts_mux_t *mm, const char *id,
                               htsmsg_t *channels, htsmsg_t *attested,
                               bouquet_t *bouquet, htsmsg_t *members)
{
  mpegts_service_t *ms;
  mpegts_mux_sched_t *schedule;

  LIST_FOREACH(schedule, &mpegts_mux_sched_all, mms_link)
    if (iptv_cuid_same_text(schedule->mms_mux, id))
      return 1;
  LIST_FOREACH(ms, &mm->mm_services, s_dvb_mux_link) {
    idnode_list_mapping_t *link;
    service_lcn_t *lcn;
    char ubuf[UUID_HEX_SIZE];
    if (!LIST_EMPTY(&ms->s_subscriptions) ||
        ms->s_masters.is_count || ms->s_slaves.is_count)
      return 1;
    LIST_FOREACH(lcn, &ms->s_lcns, sl_link)
      if (!bouquet || lcn->sl_bouquet != bouquet)
        return 1;
    if (members)
      htsmsg_delete_field(members, idnode_uuid_as_str(&ms->s_id, ubuf));
    LIST_FOREACH(link, &ms->s_channels, ilm_in1_link)
      if (!attested || iptv_transition_retire_channel(channels,
                (channel_t *)link->ilm_in2, mm, attested, bouquet))
        return 1;
  }
  return 0;
}

static int
iptv_transition_bouquet_lcn(htsmsg_t *members, const char *service,
                            htsmsg_t *metadata, int64_t fallback)
{
  htsmsg_t *entry = htsmsg_get_map(members, service);
  const char *number = htsmsg_get_str(metadata, "channel_number");
  int64_t lcn = number ? channel_get_number_from_str(number) : 0;

  if (lcn <= 0) lcn = fallback;
  if (lcn <= 0) return -1;
  if (entry && htsmsg_get_s64_or_default(entry, "lcn", 0) == lcn)
    return 0;
  if (!entry) entry = htsmsg_add_msg(members, service, htsmsg_create_map());
  htsmsg_delete_field(entry, "lcn");
  htsmsg_add_s64(entry, "lcn", lcn);
  return 0;
}

static int
iptv_transition_new_mux(iptv_network_t *in, htsmsg_t *rows,
                        iptv_cuid_plan_t *entry, size_t position, htsmsg_t *channels,
                        htsmsg_t *tags, htsmsg_t *members, const char *bouquet_id)
{
  tvh_uuid_t mux_uuid, service_uuid;
  char mux_id[UUID_HEX_SIZE], service_id[UUID_HEX_SIZE];
  htsmsg_t *row, *record, *conf, *service, *metadata;
  htsmsg_field_t *field;
  char *hash;

  if (!in->in_service_id || uuid_set(&mux_uuid, NULL) || uuid_set(&service_uuid, NULL))
    return -1;
  uuid_get_hex(&mux_uuid, mux_id);
  uuid_get_hex(&service_uuid, service_id);
  if (idnode_find(mux_id, NULL, NULL) || idnode_find(service_id, NULL, NULL) ||
      htsmsg_field_find(rows, mux_id))
    return -1;
  row = htsmsg_add_msg(rows, mux_id, htsmsg_create_map());
  record = htsmsg_add_msg(row, "create", htsmsg_create_map());
  conf = htsmsg_add_msg(record, "config", htsmsg_create_map());
  htsmsg_add_str(conf, "iptv_cuid", htsmsg_get_str(entry->item, "CUID"));
  htsmsg_add_str(conf, "iptv_url", entry->url);
  htsmsg_add_str(conf, "iptv_url_cmpid", entry->url);
  htsmsg_add_str(conf, "iptv_muxname", htsmsg_get_str(entry->item, "m3u-name") ?: "");
  iptv_transition_metadata(in, row, entry->item, position, NULL);
  metadata = htsmsg_get_map(row, "metadata");
  HTSMSG_FOREACH(field, metadata)
    htsmsg_copy_field(conf, htsmsg_field_name(field), metadata, htsmsg_field_name(field));
  service = htsmsg_add_msg(htsmsg_add_msg(conf, "services", htsmsg_create_map()),
                           service_id, htsmsg_create_map());
  htsmsg_add_u32(service, "sid", in->in_service_id);
  htsmsg_add_u32(service, "pmt", SERVICE_PMT_AUTO);
  htsmsg_add_u32(service, "dvb_servicetype", 1);
  char *text = iptv_transition_group_text(entry->item);
  if (!text) return -1;
  htsmsg_t *desired = iptv_channel_tags(text);
  htsmsg_add_str(conf, "iptv_tags", text);
  free(text);
  if (!desired) return -1;
  if (members && iptv_transition_bouquet_lcn(members, service_id, metadata, 0)) {
    htsmsg_destroy(desired);
    return -1;
  }
  if (channels) {
    tvh_uuid_t channel_uuid;
    char channel_id[UUID_HEX_SIZE];
    if (uuid_set(&channel_uuid, NULL)) {
      htsmsg_destroy(desired);
      return -1;
    }
    uuid_get_hex(&channel_uuid, channel_id);
    if (idnode_find(channel_id, NULL, NULL) || htsmsg_field_find(channels, channel_id)) {
      htsmsg_destroy(desired);
      return -1;
    }
    htsmsg_t *channel_config = htsmsg_create_map();
    char *ledger = strdup("v1\n");
    if (!ledger || iptv_transition_channel_tags(tags, channel_config, NULL,
                                                channel_id, NULL, "", desired, &ledger)) {
      free(ledger);
      htsmsg_destroy(channel_config);
      htsmsg_destroy(desired);
      return -1;
    }
    htsmsg_add_str(conf, "iptv_managed_tag_links", strlen(ledger) > 3 ? ledger : "");
    free(ledger);
    htsmsg_add_bool(channel_config, "enabled", 1);
    htsmsg_add_bool(channel_config, "autoname", 1);
    if (bouquet_id) htsmsg_add_str(channel_config, "bouquet", bouquet_id);
    htsmsg_add_str(htsmsg_add_msg(channel_config, "services", htsmsg_create_list()), NULL, service_id);
    if (iptv_transition_channel_record(channels, channel_id, channel_config, NULL)) {
      htsmsg_destroy(desired);
      return -1;
    }
  }
  htsmsg_destroy(desired);
  hash = iptv_transition_record_hash(record);
  if (!hash) return -1;
  htsmsg_add_str(row, "create_hash", hash);
  free(hash);
  return 0;
}

static const char *
iptv_auto_stage_playlist(iptv_network_t *in, iptv_cuid_plan_t *plan, size_t count,
                         const char *playlist, const char *expected_old,
                         htsmsg_t *attested, htsmsg_t *result)
{

  char ubuf[UUID_HEX_SIZE];
  const char *uuid = idnode_uuid_as_str(&in->mn_id, ubuf);
  const char *reason = "invalid_mux_settings";
  htsmsg_t *journal, *rows, *channels, *tags;
  char *prior_hash, *new_hash;
  char bouquet_ubuf[UUID_HEX_SIZE], *bouquet_before = NULL;
  const char *bouquet_id = NULL;
  bouquet_t *bouquet = NULL;
  htsmsg_t *bouquet_next = NULL, *members = NULL;
  size_t i;
  int dir, changes = 0;

  if (in->in_transition_pending)
    return "transition_already_pending";
  mpegts_network_t *network;
  LIST_FOREACH(network, &mpegts_network_all, mn_global_link)
    if (network != (mpegts_network_t *)in &&
        idnode_is_instance(&network->mn_id, &iptv_auto_network_class) &&
        ((iptv_network_t *)network)->in_transition_pending)
      return "other_playlist_transition_pending";
  htsmsg_t *add = attested ? htsmsg_get_list(attested, "add") : NULL;
  htsmsg_t *remove = attested ? htsmsg_get_list(attested, "remove") : NULL;
  mpegts_mux_t *mm;
  htsmsg_t *channel_add = attested ? htsmsg_get_list(attested, "add_channels") : NULL;
  htsmsg_t *channel_remove = attested ? htsmsg_get_list(attested, "retire_channels") : NULL;
  size_t removed = 0, added_channels = 0;

  if (htsmsg_get_u32_or_default(result, "unmatched_old", 1) != iptv_transition_list_count(remove) ||
      htsmsg_get_u32_or_default(result, "unmatched_new", 1) != iptv_transition_list_count(add))
    return "complete_identity_mapping_required";
  if (htsmsg_get_u32_or_default(result, "ambiguous", 0) ||
      htsmsg_get_u32_or_default(result, "unresolved_cuid", 0))
    return "unresolved_identity";
  for (i = 0; i < count; i++) {
    if (!plan[i].mux && !iptv_transition_attested(add, htsmsg_get_str(plan[i].item, "CUID")))
      return "addition_not_attested";
  }
  LIST_FOREACH(mm, &in->mn_muxes, mm_network_link) {
    char mbuf[UUID_HEX_SIZE];
    const char *id;
    if (iptv_transition_mux_busy(mm))
      return "network_has_active_or_pending_dvr";
    for (i = 0; i < count && plan[i].mux != (iptv_mux_t *)mm; i++);
    if (i != count) continue;
    id = idnode_uuid_as_str(&mm->mm_id, mbuf);
    if (!iptv_transition_attested(remove, id))
      return "removal_not_attested";
    removed++;
  }
  th_subscription_t *subscription;
  dvr_entry_t *recording;
  LIST_FOREACH(subscription, &subscriptions, ths_global_link)
    if (!subscription->ths_terminal && subscription->ths_weight >= SUBSCRIPTION_PRIO_MIN)
      return "restart_has_active_subscriptions";
  LIST_FOREACH(recording, &dvrentries, de_global_link)
    if (recording->de_sched_state == DVR_RECORDING)
      return "restart_has_active_recordings";
  dir = iptv_transition_playlist_directory(in->in_url);
  if (dir < 0) return "local_playlist_required";
  prior_hash = iptv_transition_playlist_hash(dir);
  close(dir);
  new_hash = sha256sum(playlist, 1);
  if (!prior_hash || !new_hash) {
    free(prior_hash);
    free(new_hash);
    return "playlist_snapshot_failed";
  }
  if (expected_old && strcmp(prior_hash, expected_old)) {
    free(prior_hash);
    free(new_hash);
    return "stale_playlist";
  }
  journal = htsmsg_create_map();

  htsmsg_add_u32(journal, "enabled", in->mn_enabled != 0);
  htsmsg_add_str(journal, "playlist_url", in->in_url);
  htsmsg_add_str(journal, "playlist_old", prior_hash);
  htsmsg_add_str(journal, "playlist", playlist);
  changes = strcmp(prior_hash, new_hash) != 0;
  free(prior_hash);
  free(new_hash);
  rows = htsmsg_add_msg(journal, "muxes", htsmsg_create_map());
  channels = htsmsg_add_msg(journal, "channels", htsmsg_create_map());
  tags = htsmsg_add_msg(journal, "tags", htsmsg_create_map());
  bouquet = iptv_transition_bouquet(in);
  if (bouquet && bouquet->bq_enabled && bouquet->bq_maptoch) {
    reason = "bouquet_mapping_not_safe";
    bouquet_id = idnode_uuid_as_str(&bouquet->bq_id, bouquet_ubuf);
    bouquet_next = hts_settings_load("bouquet/%s", bouquet_id);
    members = bouquet_next ? htsmsg_get_map(bouquet_next, "services") : NULL;
    if (!members || !(bouquet_before = iptv_transition_record_hash(bouquet_next)))
      goto done;
  }
  if (!members) {
    bouquet = NULL;
    if (in->mn_bouquet && iptv_transition_list_count(channel_add)) {
      reason = "bouquet_mapping_not_safe";
      goto done;
    }
  }
  htsmsg_add_u32(journal, "version", members ? 4 : 3);
  reason = "invalid_mux_settings";
  LIST_FOREACH(mm, &in->mn_muxes, mm_network_link) {
    char mbuf[UUID_HEX_SIZE];
    const char *id = idnode_uuid_as_str(&mm->mm_id, mbuf);
    if (iptv_transition_attested(remove, id) &&
        iptv_transition_mux_referenced(mm, id, channels, channel_remove, bouquet, members)) {
      reason = "removal_has_references";
      goto done;
    }
  }
  if (iptv_transition_list_count(channels) != iptv_transition_list_count(channel_remove)) {
    reason = "invalid_channel_retirement";
    goto done;
  }
  for (i = 0; i < count; i++) {
    iptv_mux_t *im = plan[i].mux;
    char mbuf[UUID_HEX_SIZE];
    const char *id, *cuid;
    htsmsg_t *row, *record;
    if (!im) {
      int add_channel = iptv_transition_attested(channel_add, htsmsg_get_str(plan[i].item, "CUID"));
      if (members && !add_channel) {
        reason = "bouquet_channel_addition_not_attested";
        goto done;
      }
      if (iptv_transition_new_mux(in, rows, &plan[i], i,
                                  add_channel ? channels : NULL, tags, members, bouquet_id))
        goto done;
      added_channels += add_channel;
      changes = 1;
      continue;
    }
    if (!im->mm_iptv_url || !im->mm_iptv_cuid)
      goto done;
    id = idnode_uuid_as_str(&im->mm_id, mbuf);
    cuid = htsmsg_get_str(plan[i].item, "CUID");
    row = htsmsg_add_msg(rows, id, htsmsg_create_map());
    htsmsg_add_str(row, "old_cuid", im->mm_iptv_cuid);
    htsmsg_add_str(row, "old_url", im->mm_iptv_url);
    htsmsg_add_str(row, "old_cmp", im->mm_iptv_url_cmpid ?: "");
    htsmsg_add_str(row, "cuid", cuid);
    htsmsg_add_str(row, "url", plan[i].url);
    changes |= iptv_transition_metadata(in, row, plan[i].item, i, im);
    if (members) {
      mpegts_service_t *ms;
      LIST_FOREACH(ms, &im->mm_services, s_dvb_mux_link) {
        char sbuf[UUID_HEX_SIZE];
        const char *service_id = idnode_uuid_as_str(&ms->s_id, sbuf);
        if (!htsmsg_get_map(members, service_id)) {
          reason = "bouquet_mapping_not_safe";
          goto done;
        }
        if (iptv_transition_bouquet_lcn(members, service_id, htsmsg_get_map(row, "metadata"),
                                        mpegts_service_channel_number((service_t *)ms)))
          goto done;
      }
    }
    int group_changes = iptv_transition_groups(tags, channels, row, &plan[i]);
    if (group_changes < 0) {
      reason = "group_mapping_not_safe";
      goto done;
    }
    changes |= group_changes;
    record = hts_settings_load(IPTV_MUX_SETTINGS "/%s", uuid, id);
    if (!record)
      goto done;
    if (iptv_transition_settings(record, row)) {
      htsmsg_destroy(record);
      goto done;
    }
    htsmsg_destroy(record);
    changes |= strcmp(cuid, im->mm_iptv_cuid) != 0 ||
               strcmp(plan[i].url, im->mm_iptv_url_cmpid ?: "") != 0;
  }
  if (added_channels != iptv_transition_list_count(channel_add)) {
    reason = "invalid_channel_addition";
    goto done;
  }
  if (removed) {
    htsmsg_field_t *field;
    HTSMSG_FOREACH(field, remove) {
      const char *id = htsmsg_field_get_str(field);
      htsmsg_t *record, *row;
      char *hash;
      if (!iptv_transition_uuid(id) || htsmsg_field_find(rows, id))
        goto done;
      record = hts_settings_load(IPTV_MUX_SETTINGS "/%s", uuid, id);
      if (!record) goto done;
      hash = iptv_transition_record_hash(record);
      htsmsg_destroy(record);
      if (!hash) goto done;
      row = htsmsg_add_msg(rows, id, htsmsg_create_map());
      htsmsg_add_str(row, "retire_hash", hash);
      free(hash);
    }
    changes = 1;
  }
  if (bouquet_next) {
    char *hash;
    size_t seen = iptv_transition_list_count(members);
    if (htsmsg_get_u32_or_default(bouquet_next, "services_seen", 0) != seen) {
      htsmsg_delete_field(bouquet_next, "services_seen");
      htsmsg_add_u32(bouquet_next, "services_seen", seen);
    }
    hash = iptv_transition_record_hash(bouquet_next);
    if (!hash) goto done;
    htsmsg_t *record = htsmsg_add_msg(journal, "bouquet", htsmsg_create_map());
    htsmsg_add_str(record, "uuid", bouquet_id);
    htsmsg_add_str(record, "before", bouquet_before);
    htsmsg_add_str(record, "after", hash);
    changes |= strcmp(hash, bouquet_before) != 0;
    free(hash);
    htsmsg_add_msg(record, "next", bouquet_next);
    bouquet_next = NULL;
  }
  if (!changes) {
    htsmsg_add_str(result, "status", "unchanged");
  } else {
    reason = "journal_write_failed";
    if (hts_settings_exists(IPTV_TRANSITION_MARKER, uuid))
      goto done;
    int64_t started = getmonoclock();
    if (hts_settings_save_durable(journal, IPTV_TRANSITION_MARKER, uuid)) {
      if (hts_settings_exists(IPTV_TRANSITION_MARKER, uuid))
        in->in_transition_pending = 1;
      goto done;
    }
    in->in_transition_pending = 1;
    htsmsg_add_str(result, "status", "restart_required");
    htsmsg_add_s64(result, "journal_us", getmonoclock() - started);
  }
  reason = NULL;

done:
  free(bouquet_before);
  if (bouquet_next) htsmsg_destroy(bouquet_next);
  htsmsg_destroy(journal);
  return reason;
}

static char *
iptv_auto_playlist_revision(iptv_network_t *in, const char *playlist,
                            const char *origin, const char *rejections)
{
  htsmsg_t *snapshot = htsmsg_create_map();
  htsmsg_t *muxes;
  mpegts_mux_t *mm;
  char *serialized, *revision = NULL;

  htsmsg_add_str(snapshot, "playlist", playlist);
  htsmsg_add_str(snapshot, "origin", origin ?: "");
  if (rejections) htsmsg_add_str(snapshot, "reject_matches", rejections);
  htsmsg_add_msg(snapshot, "network", in->mn_config_save((mpegts_network_t *)in, NULL, 0));
  bouquet_t *bouquet = iptv_transition_bouquet(in);
  if (bouquet) {
    char ubuf[UUID_HEX_SIZE];
    htsmsg_t *properties = htsmsg_create_map();
    idnode_save(&bouquet->bq_id, properties);
    htsmsg_add_str(snapshot, "bouquet_uuid", idnode_uuid_as_str(&bouquet->bq_id, ubuf));
    htsmsg_add_msg(snapshot, "bouquet", properties);
  }
  muxes = htsmsg_add_msg(snapshot, "muxes", htsmsg_create_map());
  LIST_FOREACH(mm, &in->mn_muxes, mm_network_link) {
    char ubuf[UUID_HEX_SIZE];
    htsmsg_t *properties = htsmsg_create_map();
    idnode_save(&mm->mm_id, properties);
    htsmsg_add_msg(muxes, idnode_uuid_as_str(&mm->mm_id, ubuf), properties);
  }
  serialized = htsmsg_json_serialize_to_str(snapshot, 0);
  if (serialized) revision = sha256sum(serialized, 1);
  free(serialized);
  htsmsg_destroy(snapshot);
  return revision;
}

static int
iptv_auto_valid_rejections(iptv_network_t *in, htsmsg_t *items, htsmsg_t *pairs)
{
  htsmsg_field_t *entry, *target, *source;
  size_t count = 0;
  if (!pairs) return 0;
  HTSMSG_FOREACH(entry, pairs) {
    const char *cuid = htsmsg_field_name(entry);
    htsmsg_t *list = htsmsg_get_list(pairs, cuid);
    if (!list || htsmsg_field_find(pairs, cuid) != entry ||
        TAILQ_EMPTY(&list->hm_fields))
      return 0;
    HTSMSG_FOREACH(target, items)
      if (iptv_cuid_same_text(cuid, htsmsg_get_str(htsmsg_field_get_map(target), "CUID")))
        break;
    if (!target) return 0;
    HTSMSG_FOREACH(source, list) {
      const char *old = htsmsg_field_get_str(source);
      mpegts_mux_t *mux;
      size_t matches = 0;
      htsmsg_field_t *previous;
      if (source->hmf_type != HMF_STR || !g3an_valid_cuid(old) || ++count > 2048)
        return 0;
      HTSMSG_FOREACH(previous, list) {
        if (previous == source) break;
        if (!strcmp(old, htsmsg_field_get_str(previous))) return 0;
      }
      LIST_FOREACH(mux, &in->mn_muxes, mm_network_link)
        if (iptv_cuid_same_text(old, ((iptv_mux_t *)mux)->mm_iptv_cuid))
          matches++;
      if (matches != 1) return 0;
    }
  }
  return count != 0;
}

int
iptv_auto_preview_playlist(iptv_network_t *in, const char *playlist,
                           const char *transport_origin, const char *expected_revision,
                           const char *identity_changes, const char *rejections, htsmsg_t *result)
{
  http_arg_list_t remove_args, ignore_args;
  htsmsg_t *parsed, *items;
  size_t count = 0;
  htsmsg_field_t *field;
  char *data;

  lock_assert(&global_lock);
  if (!playlist || strnlen(playlist, 1024 * 1024 + 1) > 1024 * 1024 ||
      strncmp(playlist, "#EXTM3U", 7))
    return EINVAL;
  data = strdup(playlist);
  if (!data) return ENOMEM;
  parsed = parse_m3u(data, in->in_ctx_charset, NULL);
  free(data);
  items = parsed ? htsmsg_get_list(parsed, "items") : NULL;
  if (items) HTSMSG_FOREACH(field, items) count++;

  iptv_auto_url_args(in, &remove_args, &ignore_args);
  if (!count || count > 2048 ||
      htsmsg_get_bool_or_default(parsed, "incomplete-extinf", 0) ||
      iptv_validate_playlist_items(in, items, &remove_args, &ignore_args,
                                   in->in_ignore_path)) {
    htsmsg_add_str(result, "reason", "invalid_playlist");
  } else {
    iptv_cuid_plan_t *plan = NULL;
    size_t plan_count = 0;
    htsmsg_t *approved = NULL, *pairs = NULL;
    const char *expected_old = NULL, *reason = NULL;
    char *revision = NULL;

    if (rejections) {
      if (strnlen(rejections, 300001) <= 300000)
        approved = htsmsg_json_deserialize(rejections);
      if (approved) {
        expected_old = htsmsg_get_str(approved, "old_sha256");
        const char *expected_new = htsmsg_get_str(approved, "new_sha256");
        pairs = htsmsg_get_map(approved, "pairs");
        int dir = iptv_transition_playlist_directory(in->in_url);
        char *old = dir >= 0 ? iptv_transition_playlist_hash(dir) : NULL;
        char *next = sha256sum(playlist, 1);
        if (dir >= 0) close(dir);
        if (!iptv_cuid_same_text(old, expected_old) ||
            !iptv_cuid_same_text(next, expected_new))
          reason = "stale_playlist";
        else if (!iptv_auto_valid_rejections(in, items, pairs))
          reason = "invalid_match_rejections";
        free(old);
        free(next);
      } else {
        reason = "invalid_match_rejections";
      }
    }
    if (!reason)
      revision = iptv_auto_playlist_revision(in, playlist, transport_origin, rejections);

    if (!reason && !revision)
      reason = "allocation_failure";
    if (!reason && expected_revision && strcmp(expected_revision, revision))
      reason = "stale_plan";
    if (!reason) {
      htsmsg_add_str(result, "revision", revision);
      if (iptv_reconcile_cuids(in, items, &remove_args, &ignore_args,
                              in->in_ignore_path, expected_revision ? &plan : NULL,
                              &plan_count, result, transport_origin, pairs) > 0 &&
          expected_revision) {
        htsmsg_t *attested = NULL;
        if (identity_changes && (strnlen(identity_changes, 300001) > 300000 ||
            !(attested = htsmsg_json_deserialize(identity_changes)))) {
          reason = "invalid_identity_attestation";
        } else {
          reason = iptv_auto_stage_playlist(in, plan, plan_count, playlist, expected_old, attested, result);
        }
        if (attested) htsmsg_destroy(attested);
      }
    }
    if (reason) htsmsg_add_str(result, "reason", reason);
    if (plan) iptv_cuid_plan_free(plan, plan_count);
    if (approved) htsmsg_destroy(approved);
    free(revision);
  }
  http_arg_flush(&remove_args);
  http_arg_flush(&ignore_args);
  if (parsed) htsmsg_destroy(parsed);
  return 0;
}

static int
iptv_auto_network_process(void *aux, const char *last_url,
                          const char *host_url, char *data, size_t len)
{
  auto_private_t *ap = aux;
  iptv_network_t *in = ap->in_network;
  mpegts_mux_t *mm, *mm2;
  int r = -1, count;
  http_arg_list_t remove_args, ignore_args;

  /* note that we know that data are terminated with '\0' */

  if (in->in_transition_pending || data == NULL || len == 0)
    return -1;

  iptv_auto_url_args(in, &remove_args, &ignore_args);

  LIST_FOREACH(mm, &in->mn_muxes, mm_network_link)
    ((iptv_mux_t *)mm)->im_delete_flag = 1;

  while (*data && *data <= ' ') data++;

  if (!strncmp(data, "#EXTM3U", 7))
    r = iptv_auto_network_process_m3u(in, data, last_url, host_url,
                                      &remove_args, &ignore_args,
                                      in->in_ignore_path,
                                      in->in_channel_number);

  http_arg_flush(&remove_args);
  http_arg_flush(&ignore_args);

  if (r == 0) {
    count = 0;
    for (mm = LIST_FIRST(&in->mn_muxes); mm; mm = mm2) {
      mm2 = LIST_NEXT(mm, mm_network_link);
      if (((iptv_mux_t *)mm)->im_delete_flag) {
        if (mm->mm_active) {
          ((iptv_mux_t *)mm)->im_delete_flag = 0;
          tvhinfo(LS_IPTV, "Obsolete active mux retained until next refresh");
          continue;
        }
        if (iptv_auto_mux_has_pending_dvr(mm)) {
          ((iptv_mux_t *)mm)->im_delete_flag = 0;
          tvhinfo(LS_IPTV, "Obsolete mux with pending DVR retained until next refresh");
          continue;
        }
        mm->mm_delete(mm, 1);
        count++;
      }
    }
    if (count > 0)
      tvhinfo(LS_IPTV, "removed %d mux(es) from network '%s'", count, in->mn_network_name);
  } else {
    LIST_FOREACH(mm, &in->mn_muxes, mm_network_link)
      ((iptv_mux_t *)mm)->im_delete_flag = 0;
    tvherror(LS_IPTV, "playlist rejected or incomplete for network '%s'", in->mn_network_name);
  }

  return -1;
}

/*
 *
 */
static void
iptv_auto_network_stop( void *aux )
{
  auto_private_t *ap = aux;
  mtimer_disarm(&ap->in_auto_timer);
}

/*
 *
 */
static void
iptv_auto_network_trigger0(void *aux)
{
  auto_private_t *ap = aux;
  iptv_network_t *in = ap->in_network;

  if (in->mn_enabled && !in->in_transition_pending)
    download_start(&ap->in_download, in->in_url, ap);
  mtimer_arm_rel(&ap->in_auto_timer, iptv_auto_network_trigger0, ap,
                 sec2mono(MAX(1, in->in_refetch_period) * 60));
}

/*
 *
 */
void
iptv_auto_network_trigger( iptv_network_t *in )
{
  auto_private_t *ap = in->in_auto;
  if (ap) {
    ap->in_download.ssl_peer_verify = in->in_ssl_peer_verify;
    iptv_auto_network_trigger0(ap);
  }
}

/*
 *
 */
void
iptv_auto_network_init( iptv_network_t *in )
{
  auto_private_t *ap = calloc(1, sizeof(auto_private_t));
  ap->in_network = in;
  in->in_auto = ap;
  download_init(&ap->in_download, LS_IPTV);
  ap->in_download.process = iptv_auto_network_process;
  ap->in_download.stop = iptv_auto_network_stop;
  iptv_auto_network_trigger(in);
}

/*
 *
 */
void
iptv_auto_network_done( iptv_network_t *in )
{
  auto_private_t *ap = in->in_auto;
  in->in_auto = NULL;
  mtimer_disarm(&ap->in_auto_timer);
  download_done(&ap->in_download);
  free(ap);
}

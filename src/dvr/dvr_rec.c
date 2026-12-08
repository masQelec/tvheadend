/*
 *  Digital Video Recorder
 *  Copyright (C) 2008 Andreas Öman
 *  Copyright (C) 2014,2015 Jaroslav Kysela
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

#include <sys/stat.h>
#include <errno.h>
#include <unistd.h>
#include <string.h>
#include <ctype.h>

#include "tvheadend.h"
#include "streaming.h"
#include "tcp.h"
#include "dvr.h"
#include "dvr_usb_storage.h"
#include "dvr_usb_secure_open.h"
#include "spawn.h"
#include "service.h"
#include "htsp_server.h"
#include "atomic.h"
#include "intlconv.h"
#include "notify.h"
#include "string_list.h"

#include "muxer.h"

/**
 *
 */
static void *dvr_thread(void *aux);
static void dvr_thread_epilog(dvr_entry_t *de, const char *dvr_postproc);


static const int prio2weight[6] = {
  [DVR_PRIO_IMPORTANT]   = 500,
  [DVR_PRIO_HIGH]        = 400,
  [DVR_PRIO_NORMAL]      = 300,
  [DVR_PRIO_LOW]         = 200,
  [DVR_PRIO_UNIMPORTANT] = 100,
  [DVR_PRIO_NOTSET]      = 300, /* DVR_PRIO_NORMAL */
};

static int
dvr_rec_prepare_usb_storage(const char *storage, mode_t mode)
{
  static const char prefix[] = "/var/media/";
  const char *name = storage + sizeof(prefix) - 1;
  const char *slash = strchr(name, '/');
  char mountpoint[PATH_MAX], token[33];
  unsigned long mount_id, current_id;
  size_t len = slash ? (size_t)(slash - storage) : strlen(storage);
  int rootfd, rc = -1, saved_errno;

  if (!name[0] || name == slash || len >= sizeof(mountpoint)) {
    errno = EINVAL;
    return -1;
  }
  memcpy(mountpoint, storage, len);
  mountpoint[len] = '\0';
  if (dvr_usb_storage_check_mount_identity(mountpoint, &mount_id) != 1) {
    errno = ENODEV;
    return -1;
  }
  rootfd = dvr_usb_secure_open_root(mountpoint);
  if (rootfd < 0) return -1;
  if (!dvr_usb_secure_root_matches_id(rootfd, mount_id) ||
      !dvr_usb_secure_root_is_current(rootfd, mountpoint)) {
    errno = ESTALE;
    goto done;
  }
  if (dvr_usb_secure_volume_token(rootfd, token))
    goto done;
  if (dvr_usb_secure_ensure_directory_at(rootfd,
          slash ? slash + 1 : "", mode))
    goto done;
  if (dvr_usb_storage_check_mount_identity(mountpoint, &current_id) != 1 ||
      current_id != mount_id ||
      !dvr_usb_secure_root_matches_id(rootfd, mount_id) ||
      !dvr_usb_secure_root_is_current(rootfd, mountpoint)) {
    errno = ESTALE;
    goto done;
  }
  rc = 0;
done:
  saved_errno = errno;
  close(rootfd);
  errno = saved_errno;
  return rc;
}

/// Spawn a fetch of artwork for the entry.
void
dvr_spawn_fetch_artwork(dvr_entry_t *de)
{
  /* Don't want to use _SC_ARG_MAX since it will be a large number */
  char buf[1024];
  char ubuf[UUID_HEX_SIZE];

  if (!dvr_entry_allow_fanart_lookup(de))
    return;

  snprintf(buf, sizeof buf, "tvhmeta --uuid %s %s",
           idnode_uuid_as_str(&de->de_id, ubuf),
           de->de_config->dvr_fetch_artwork_options);
  dvr_spawn_cmd(de, buf, NULL, 1);
}

/**
 *
 */
int
dvr_rec_subscribe(dvr_entry_t *de)
{
  const char *title;
  char *buf;
  size_t buflen;
  int weight;
  profile_t *pro;
  profile_chain_t *prch = NULL;
  struct sockaddr_storage sa;
  access_t *aa = NULL;
  uint32_t rec_count, net_count;
  int ret = 0, pri, c1, c2;
  struct stat st;
  int stat_ret;

  assert(de->de_s == NULL);
  assert(de->de_chain == NULL);

  pri = de->de_pri;
  if(pri == DVR_PRIO_NOTSET || pri == DVR_PRIO_DEFAULT)
    pri = de->de_config->dvr_pri;
  if(pri < 0 || pri >= ARRAY_SIZE(prio2weight))
    pri = DVR_PRIO_NORMAL;
  weight = prio2weight[pri];

  /* Size the buffer to the actual title so long multibyte titles
   * (CJK, emoji) aren't truncated mid-UTF-8 — a partial codepoint
   * would otherwise break the comet/ws JSON feed. */
  title = lang_str_get(de->de_title, NULL);
  if (title == NULL) title = "";
  buflen = strlen(title) + sizeof("DVR: ");
  buf = alloca(buflen);
  snprintf(buf, buflen, "DVR: %s", title);

  if (de->de_owner && de->de_owner[0] != '\0') {
    aa = access_get_by_username(de->de_owner);
  } else if (de->de_creator && de->de_creator[0] != '\0' &&
           tcp_get_ip_from_str(de->de_creator, &sa) != NULL) {
    aa = access_get_by_addr(&sa);
  } else {
    tvherror(LS_DVR, "unable to find access (owner '%s', creator '%s')",
             de->de_owner, de->de_creator);
    ret = -EPERM;
    goto _return;
  }

  if (aa->aa_conn_limit || aa->aa_conn_limit_dvr) {
    rec_count = dvr_usage_count(aa) - 1; /* substract self */
    net_count = aa->aa_conn_limit ? tcp_connection_count(aa) : 0;
    assert(rec_count >= 0);
    /* the rule is: allow if one condition is OK */
    c1 = aa->aa_conn_limit ? rec_count + net_count >= aa->aa_conn_limit : -1;
    c2 = aa->aa_conn_limit_dvr ? rec_count >= aa->aa_conn_limit_dvr : -1;
    if (c1 && c2) {
      tvherror(LS_DVR, "multiple connections are not allowed for user '%s' from '%s' "
                      "(limit %u, dvr limit %u, active DVR %u, streaming %u)",
               aa->aa_username ?: "", aa->aa_representative ?: "",
               aa->aa_conn_limit, aa->aa_conn_limit_dvr, rec_count, net_count);
      ret = -EOVERFLOW;
      goto _return;
    }
  }

  if (strncmp(de->de_config->dvr_storage, "/var/media/", 11) == 0 &&
      dvr_rec_prepare_usb_storage(de->de_config->dvr_storage,
              de->de_config->dvr_muxcnf.m_directory_permissions)) {
    tvherror(LS_DVR, "USB recording directory '%s' unavailable: %s",
             de->de_config->dvr_storage, strerror(errno));
    ret = -EIO;
    goto _return;
  }
  stat_ret = stat(de->de_config->dvr_storage, &st);

  //If the stat() failed, show the error message.
  if(stat_ret != 0) {
    tvherror(LS_DVR, "Directory '%s' not accessible: %s", de->de_config->dvr_storage, strerror(errno));
    ret = -EIO;
    goto _return;
  }

  //If the stat() worked, but the path is not a directory.
  if(!S_ISDIR(st.st_mode) && stat_ret == 0) {
    tvherror(LS_DVR, "'%s' is not a directory.", de->de_config->dvr_storage);
    ret = -EIO;
    goto _return;
  }

  pro = de->de_config->dvr_profile;
  prch = malloc(sizeof(*prch));
  profile_chain_init(prch, pro, de->de_channel, 1);
  if (profile_chain_open(prch, &de->de_config->dvr_muxcnf, NULL, 0, 0)) {
    profile_chain_close(prch);
    tvherror(LS_DVR, "unable to create new channel streaming chain '%s' for '%s', using default",
             profile_get_name(pro), channel_get_name(de->de_channel, channel_blank_name));
    pro = profile_find_by_name(NULL, NULL);
    profile_chain_init(prch, pro, de->de_channel, 1);
    if (profile_chain_open(prch, &de->de_config->dvr_muxcnf, NULL, 0, 0)) {
      tvherror(LS_DVR, "unable to create channel streaming default chain '%s' for '%s'",
               profile_get_name(pro), channel_get_name(de->de_channel, channel_blank_name));
      ret = -EINVAL;
      goto _return;
    }
  }

  de->de_s = subscription_create_from_channel(prch, NULL, weight,
					      buf, prch->prch_flags,
					      NULL, aa->aa_username ?: "", NULL, NULL);
  if (de->de_s == NULL) {
    tvherror(LS_DVR, "unable to create new channel subcription for '%s' profile '%s'",
             channel_get_name(de->de_channel, channel_blank_name), profile_get_name(pro));
    ret = -EINVAL;
    goto _return;
  }

  de->de_chain = prch;

  atomic_set(&de->de_thread_shutdown, 0);
  tvh_thread_create(&de->de_thread, NULL, dvr_thread, de, "dvr");

  if (de->de_config->dvr_preproc)
    dvr_spawn_cmd(de, de->de_config->dvr_preproc, NULL, 1);
  if (de->de_config->dvr_fetch_artwork)
    dvr_spawn_fetch_artwork(de);

  access_destroy(aa);
  return ret;

_return:
  profile_chain_close(prch);
  free(prch);
  access_destroy(aa);
  return ret;
}

/**
 *
 */
void
dvr_rec_unsubscribe(dvr_entry_t *de)
{
  profile_chain_t *prch = de->de_chain;
  char *postproc = NULL;

  assert(de->de_s != NULL);
  assert(prch != NULL);

  de->de_in_unsubscribe = 1;

  streaming_target_deliver(prch->prch_st, streaming_msg_create(SMT_EXIT));

  atomic_add(&de->de_thread_shutdown, 1);

  pthread_join(de->de_thread, (void **)&postproc);

  if (prch->prch_muxer)
    dvr_thread_epilog(de, postproc);

  free(postproc);

  subscription_unsubscribe(de->de_s, UNSUBSCRIBE_FINAL);
  de->de_s = NULL;

  de->de_chain = NULL;
  profile_chain_close(prch);
  free(prch);

  dvr_vfs_refresh_entry(de);

  de->de_in_unsubscribe = 0;
}

/**
 *
 */
void
dvr_rec_migrate(dvr_entry_t *de_old, dvr_entry_t *de_new)
{
  lock_assert(&global_lock);

  de_new->de_s = de_old->de_s;
  de_new->de_chain = de_old->de_chain;
  de_new->de_thread = de_old->de_thread;
  de_old->de_s = NULL;
  de_old->de_chain = NULL;
  de_old->de_thread = 0;
}

/**
 * Replace various chars with a dash
 * - dosubs specifies if user demanded substitutions are performed
 */
static char *
cleanup_filename(dvr_config_t *cfg, char *s, int dosubs)
{
  int len = strlen(s);
  char *s1, *p;

  s1 = intlconv_utf8safestr(cfg->dvr_charset_id, s, (len * 2) + 1);
  if (s1 == NULL) {
    tvherror(LS_DVR, "Unsupported charset %s using ASCII", cfg->dvr_charset);
    s1 = intlconv_utf8safestr(intlconv_charset_id("ASCII", 1, 1),
                             s, len * 2);
    if (s1 == NULL)
      return NULL;
  }

  /* Do not create hidden files */
  if (s1[0] == '.')
    s1[0] = '_';
  if (s1[0] == '\\' && s1[1] == '.')
    s1[1] = '_';

  for (s = s1 ; *s; s++) {

    if (*s == '\\') {
      s++;
      if (*s == '\0')
        break;
    }

    if (*s == '/')
      *s = '-';

    else if (cfg->dvr_whitespace_in_title &&
             (*s == ' ' || *s == '\t') &&
             dosubs)
      *s = '-';

    else if (cfg->dvr_clean_title &&
             ((*s < 32) || (*s > 122) ||
             (strchr("/:\\<>|*?\"", *s) != NULL)) &&
             dosubs)
      *s = '_';

    else if (cfg->dvr_windows_compatible_filenames &&
             (strchr("/:\\<>|*?\"", *s) != NULL) &&
             dosubs)
      *s = '_';
  }

  if (cfg->dvr_windows_compatible_filenames) {
    /* trim trailing spaces and dots */
    for (s = p = s1; *s; s++) {
      if (*s == '\\')
        s++;
      if (*s != ' ' && *s != '.')
        p = s + 1;
    }
    *p = '\0';
  }

  return s1;
}

/**
 *
 */
static char *
dvr_clean_directory_separator(char *s, char *tmp, size_t tmplen)
{
  char *p, *end;

  if (s != tmp) {
    end = tmp + tmplen - 1;
    /* replace directory separator */
    for (p = tmp; *s && p != end; s++, p++)
      if (*s == '/')
        *p = '-';
      else if (*s == '"')
        *p = '\'';
      else
        *p = *s;
    *p = '\0';
    return tmp;
  } else  {
    for (; *s; s++)
      if (*s == '/')
        *s = '-';
      else if (*s == '"')
        *s = '\'';
    return tmp;
  }
}

static const char *
dvr_do_prefix(const char *id, const char *fmt, const char *s, char *tmp, size_t tmplen)
{
  if (id[0] == '?') {
    id++;
    if (fmt && *fmt >= '0' && *fmt <= '9') {
      long l = strtol(fmt, NULL, 10);
      if (l && tmplen > l)
        tmplen = l;
    }
  }
  if (s == NULL) {
    tmp[0] = '\0';
  } else if (s[0] && !isalpha(id[0])) {
    snprintf(tmp, tmplen, "%c%s", id[0], s);
    utf8_validate_inplace(tmp);
  } else {
    strlcpy(tmp, s, tmplen);
    utf8_validate_inplace(tmp);
  }
  return dvr_clean_directory_separator(tmp, tmp, tmplen);
}


static const char *
dvr_sub_title(const char *id, const char *fmt, const void *aux, char *tmp, size_t tmplen)
{
  return dvr_do_prefix(id, fmt, lang_str_get(((dvr_entry_t *)aux)->de_title, NULL), tmp, tmplen);
}

static const char *
dvr_sub_subtitle_or_summary(const char *id, const char *fmt, const void *aux, char *tmp, size_t tmplen)
{
  const dvr_entry_t *de = aux;
  const char *s = lang_str_get(de->de_subtitle, NULL);
  if (s == NULL) s = lang_str_get(de->de_summary, NULL);
  return dvr_do_prefix(id, fmt, s, tmp, tmplen);
}

static const char *
dvr_sub_subtitle(const char *id, const char *fmt, const void *aux, char *tmp, size_t tmplen)
{
  return dvr_do_prefix(id, fmt, lang_str_get(((dvr_entry_t *)aux)->de_subtitle, NULL), tmp, tmplen);
}

static const char *
dvr_sub_summary(const char *id, const char *fmt, const void *aux, char *tmp, size_t tmplen)
{
  return dvr_do_prefix(id, fmt, lang_str_get(((dvr_entry_t *)aux)->de_summary, NULL), tmp, tmplen);
}

static const char *
dvr_sub_description(const char *id, const char *fmt, const void *aux, char *tmp, size_t tmplen)
{
  return dvr_do_prefix(id, fmt, lang_str_get(((dvr_entry_t *)aux)->de_desc, NULL), tmp, tmplen);
}

static const char *
dvr_sub_uuid(const char *id, const char *fmt, const void *aux, char *tmp, size_t tmplen)
{
  const dvr_entry_t *de = aux;
  char ubuf[UUID_HEX_SIZE];
  idnode_uuid_as_str(&de->de_id, ubuf);
  strlcpy(tmp, ubuf, tmplen);
  return tmp;
}

static const char *
dvr_sub_episode_numeral(const char *id, const char *fmt, const void *aux, char *tmp, size_t tmplen)
{
// *id contains the current field format string
// *fmt contains the whole format string

  enum return_numeral_type { 
    RETURN_SERIES, RETURN_EPISODE
  };
  
  const dvr_entry_t *de = aux;
  size_t id_len = 0;
  int return_type = RETURN_SERIES;
  signed char output_len = -1;
  epg_episode_num_t ep_num;
  int print_val = 0;

  if (de->de_bcast == NULL)
    return "";

  id_len = strlen(id);
  if (id[id_len-1] == 'B'){
    return_type = RETURN_EPISODE;
  }

  if (id_len != 1){
    output_len = atoi(id);
  }

  epg_broadcast_get_epnum(de->de_bcast, &ep_num);

  print_val = ep_num.s_num;
  if(return_type == RETURN_EPISODE){
    print_val = ep_num.e_num;
  }

  if(print_val == 0){
    snprintf(tmp, tmplen, "%s", _("Unknown"));
  }
  else
  {
    if(output_len < 1){
      snprintf(tmp, tmplen, "%d", print_val);
    } else {
      snprintf(tmp, tmplen, "%0*d", output_len, print_val);
    }
  }

  return tmp;

}

static const char *
dvr_sub_episode(const char *id, const char *fmt, const void *aux, char *tmp, size_t tmplen)
{
  const dvr_entry_t *de = aux;
  char buf[64];

  if (de->de_bcast == NULL)
    return "";
  epg_broadcast_epnumber_format(de->de_bcast,
                                buf, sizeof(buf),
                                NULL, "S%02d", NULL, "E%02d", NULL);
  return dvr_do_prefix(id, fmt, buf, tmp, tmplen);
}

static const char *
_dvr_get_tvmovies_subdir(const dvr_entry_t *de)
{
  dvr_config_t *config = de->de_config;
  if (config && !strempty(config->dvr_format_tvmovies_subdir))
    return config->dvr_format_tvmovies_subdir;
  return "tvmovies";
}

static const char *
_dvr_get_tvshows_subdir(const dvr_entry_t *de)
{
  dvr_config_t *config = de->de_config;
  if (config && !strempty(config->dvr_format_tvshows_subdir))
    return config->dvr_format_tvshows_subdir;
  return "tvshows";
}

/// Scraper friendly sub-type options bitmask.
typedef enum {
  DVR_SF_WITHOUT_SUBDIR         = 0x0, /*< X.ts and Y.ts - movies and tvshows not in subdir */
  DVR_SF_WITH_GENRE_SUBDIR      = 0x1, /*< tvmovies and tvshows */
  DVR_SF_WITH_PER_SEASON_SUBDIR = 0x2, /*< X/Season S/Y.ts - separate dir per-season */
  DVR_SF_WITH_PER_MOVIE_SUBDIR  = 0x4  /*< X/X.ts - separate dir per-movie */
} dvr_sf_t;

static const char *
_dvr_sub_scraper_friendly(const char *id, const char *fmt, const void *aux, char *tmp, size_t tmplen, dvr_sf_t subdir_type)
{
  /* Directory to use for no season/special season when using
   * per-season directories. Kodi "naming tv shows/Special Episodes".
   */
  static const char special_season_dir[] = "Season 0"; /* Deliberately not localized. */
  const dvr_entry_t *de = aux;
  epg_broadcast_t *ebc = de->de_bcast;

  *tmp = 0;
  const char *title    = lang_str_get(de->de_title, NULL);
  const char *subtitle = lang_str_get(de->de_subtitle, NULL);
  const char *summary  = lang_str_get(de->de_summary, NULL);
  const char *desc     = lang_str_get(de->de_desc, NULL);

  /* Pick summary as subtitle if appropriate */
  if (summary) {
    if (subtitle == NULL) {
      subtitle = summary;
    } else if (strlen(subtitle) < strlen(summary)) {
      if (strlen(subtitle) < 10)
        subtitle = summary;
    }
  }

  if (subtitle && desc && strcmp(subtitle, desc) == 0) {
    /* Subtitle and description are identical so assume they are from
     * bad OTA EIT.  Some OTA EIT often has a (long) summary which is
     * put in to both subtitle and description. So we really don't
     * want this to be used as the subtitle field.
     */
    subtitle = NULL;
  }

  const size_t title_buf_size = title ? strlen(title) + 1 : 0;
  char *title_buf = title ? alloca(title_buf_size) : NULL;
  const size_t subtitle_buf_size = subtitle ? strlen(subtitle) + 1 : 0;
  char *subtitle_buf = subtitle ? alloca(subtitle_buf_size) : NULL;
  /* Copy a cleaned version in to our buffers.
   * Since dvr_clean_directory_separator _can_ modify source if source!=dest
   * it means we have to remove our const when we call it.
   */
  if (title)
    dvr_clean_directory_separator((char*)title,    title_buf,    title_buf_size);
  if (subtitle)
    dvr_clean_directory_separator((char*)subtitle, subtitle_buf, subtitle_buf_size);

  int is_movie = 0;
  /* Override options on the format tag. This is useful because my OTA
   * for the film channel doesn't have a genre.
   */
  if (fmt && *fmt == '1')            /* Force to be a movie */
    is_movie = 1;
  else if (fmt && *fmt == '2')       /* Force to be a series (not a movie) */
    is_movie = 0;
  else {
    if (ebc && ebc->category) {
      /* We've parsed categories from xmltv. So check if it has the movie category. */
      is_movie =
        string_list_contains_string(ebc->category, "movie") ||
        string_list_contains_string(ebc->category, "film");
    } else {
      /* No xmltv categories parsed. So have to use less-accurate genre instead. */

      /* Magic number from epg.c / EN 300 468 for movie/drama category from OTA */
      is_movie = (de->de_content_type == 1);
      if (is_movie) {
        /* If here, it is a movie or a drama (not sports, etc).  But
         * OTA doesn't differentiate movie and episode, so if it has a
         * series/episode number then assume must be an episode,
         * otherwise we default to movie.
         */
        if (ebc && (ebc->epnum.s_num || ebc->epnum.e_num))
            is_movie = 0;
      }
    }
  }

  tvhdebug(LS_DVR, "fmt = %s is_movie = %d content_type = %d", fmt ?: "<none>", is_movie, de->de_content_type);

  char *date_buf = NULL, *episode_buf = NULL, *season_dir = NULL;

  if (is_movie) {
    /* Include the year if available. This helps scraper differentiate
     * between numerous remakes of the same film.
     */
    if (ebc) {
      if (ebc->copyright_year) {
        date_buf = alloca(12);
        sprintf(date_buf, "%04d", ebc->copyright_year);
      } else {
        /* Some providers use first_aired as really the copyright date. */
        const time_t first_aired = ebc->first_aired;
        if (first_aired) {
          /* Get just the year part */
          struct tm tm;
          if (localtime_r(&first_aired, &tm)) {
            date_buf = alloca(12);
            sprintf(date_buf, "%04d", tm.tm_year + 1900);
          }
        }
      }
    }
  } else {
    /* Not a movie */
    if (ebc) {
      /* Get episode information */
      episode_buf = alloca(512);
      epg_broadcast_epnumber_format(ebc, episode_buf, 512,
                                    NULL, "S%02d", NULL, "E%02d", NULL);

      const time_t first_aired = ebc->first_aired;
      if (first_aired) {
        /* Get as yyyy-mm-dd since programme could be one episode a day/week,
         * unlike films which only needs the year.
         */
        struct tm tm;
        if (localtime_r(&first_aired, &tm)) {
          date_buf = alloca(32);
          strftime(date_buf, 32, "%F", &tm);
        }
      }
    }
  }

  /* Now we have all our data in place so combine it.
   * This is based on examples in:
   * http://kodi.wiki/view/Naming_video_files/Movies
   * http://kodi.wiki/view/TV_Shows_(Video_Library)
   */

  size_t offset = 0;

  if (is_movie) {
    /* TV movies are probably best saved in one folder rather than
     * multiple folders since video players such as Kodi can download
     * artwork and information for them anyway and it makes deleting
     * and moving them easier since they get tracked by inotify on
     * just the one directory.
     *
     * However, we allow the user to select variants to use multiple
     * directories for people who so desire.
     *
     * Example format below:
     *   "tvmovies/title (yyyy)"              (with genre_subdir)
     *   "tvmovies/title (yyyy)/title (yyyy)" (with genre_subdir + per movie subdir)
     *   "title (yyyy)"                       (without genre_subdir)
     *   "title"                              (without genre_subdir, no airdate)
     */
    if ((subdir_type & DVR_SF_WITH_GENRE_SUBDIR) == DVR_SF_WITH_GENRE_SUBDIR)
      tvh_strlcatf(tmp, tmplen, offset, "%s/", _dvr_get_tvmovies_subdir(de));

    /* For 'per movie subdir' we want "title (YYYY)/" or "title/" if no year but don't want "(YYYY)" (no title) */
    if ((subdir_type & DVR_SF_WITH_PER_MOVIE_SUBDIR) == DVR_SF_WITH_PER_MOVIE_SUBDIR && !strempty(title_buf)) {
      tvh_strlcatf(tmp, tmplen, offset, "%s", title_buf);
      if (!strempty(date_buf))
        tvh_strlcatf(tmp, tmplen, offset, " (%s)", date_buf);
      /* Then add trailing directory slash */
      tvh_strlcatf(tmp, tmplen, offset, "%s", "/");
    }

    if (!strempty(title_buf))
      tvh_strlcatf(tmp, tmplen, offset, "%s", title_buf);
    /* Movies don't have anything relevant in sub-titles field so
     * anything there should be ignored. I think some channels store a
     * translated movie name there (title=original movie name,
     * subtitle=local language name for movie), but only use title
     * since scrapers only handle one title.
     */
    // if (!strempty(subtitle_buf))
    //   tvh_strlcatf(tmp, tmplen, offset, " - %s", subtitle_buf);
    if (!strempty(date_buf))
      tvh_strlcatf(tmp, tmplen, offset, " (%s)", date_buf);
  } else {
    /* TV shows have to go in separate directories based on their title in
     * order to be scraped properly.
     * We put the episode number before the subtitle to make it easier
     * to see if we are missing episodes when you do ls.
     *
     * User can optionally choose to have episodes in per-season directories.
     *
     * Example formats below:
     *   "tvshows/title/title - S01E02 - subtitle" (with genre_subdir)
     *   "tvshows/title/Season 1/title - S01E02 - subtitle" (with genre and per season subdir)
     *   "title - S01E02 - subtitle"               (without genre_subdir)
     *   "title - subtitle_2001-05-04"             (without genre_subdir, long running show)
     *   "title - subtitle"                        (without genre_subdir, no epg info on show)
     */
    if ((subdir_type & DVR_SF_WITH_GENRE_SUBDIR) == DVR_SF_WITH_GENRE_SUBDIR)
      tvh_strlcatf(tmp, tmplen, offset, "%s/", _dvr_get_tvshows_subdir(de));

    if ((subdir_type & DVR_SF_WITH_PER_SEASON_SUBDIR) == DVR_SF_WITH_PER_SEASON_SUBDIR &&
        !strempty(title_buf)) {
      season_dir = alloca(256);
      /* Note we do _not_ localize the word "Season" so we are consistent
       * with what appears to be de facto directory naming conventions.
       * For example the program Plex states: "Be sure to use the English word
       * "Season" as noted above, even if your content is in another language."
       * There seems to be disagreement between tools on whether it should be
       * "Season 1" (Emby, Kodi) or "Season 01" (Plex).
       */
      epg_broadcast_epnumber_format(ebc, season_dir, 256,
                                    NULL, "Season %d", NULL, NULL, NULL);
      /* E.g., "Simpsons/Season 1/Simpsons", to which we'll later add " - S01E02"
       * Or "Simpsons/Season 0/Simpsons" for a tv special.
       */
      tvh_strlcatf(tmp, tmplen, offset, "%s/%s/%s", title_buf, strempty(season_dir) ? special_season_dir : season_dir, title_buf);
    } else if (!strempty(title_buf))
      tvh_strlcatf(tmp, tmplen, offset, "%s/%s", title_buf, title_buf);
    if (!strempty(episode_buf))
      tvh_strlcatf(tmp, tmplen, offset, " - %s", episode_buf);
    if (!strempty(subtitle_buf))
      tvh_strlcatf(tmp, tmplen, offset, " - %s", subtitle_buf);
    /* Only include date if we don't have an explicit episode number. */
    if (strempty(episode_buf) && !strempty(date_buf))
      tvh_strlcatf(tmp, tmplen, offset, "_%s", date_buf);
  }
  return tmp;
}

static const char *
dvr_sub_scraper_friendly_with_genre_subdir(const char *id, const char *fmt, const void *aux, char *tmp, size_t tmplen)
{
  return _dvr_sub_scraper_friendly(id, fmt, aux, tmp, tmplen, DVR_SF_WITH_GENRE_SUBDIR);
}

static const char *
dvr_sub_scraper_friendly_with_genre_subdir_full(const char *id, const char *fmt, const void *aux, char *tmp, size_t tmplen)
{
  return _dvr_sub_scraper_friendly(id, fmt, aux, tmp, tmplen, DVR_SF_WITH_GENRE_SUBDIR | DVR_SF_WITH_PER_SEASON_SUBDIR | DVR_SF_WITH_PER_MOVIE_SUBDIR);
}

static const char *
dvr_sub_scraper_friendly_without_genre_subdir(const char *id, const char *fmt, const void *aux, char *tmp, size_t tmplen)
{
  return _dvr_sub_scraper_friendly(id, fmt, aux, tmp, tmplen, DVR_SF_WITHOUT_SUBDIR);
}

static const char *
dvr_sub_scraper_friendly_without_genre_subdir_full(const char *id, const char *fmt, const void *aux, char *tmp, size_t tmplen)
{
  return _dvr_sub_scraper_friendly(id, fmt, aux, tmp, tmplen, DVR_SF_WITHOUT_SUBDIR | DVR_SF_WITH_PER_SEASON_SUBDIR | DVR_SF_WITH_PER_MOVIE_SUBDIR);
}

static const char *
dvr_sub_channel(const char *id, const char *fmt, const void *aux, char *tmp, size_t tmplen)
{
  return dvr_do_prefix(id, fmt, DVR_CH_NAME((dvr_entry_t *)aux), tmp, tmplen);
}

static const char *
dvr_sub_genre(const char *id, const char *fmt, const void *aux, char *tmp, size_t tmplen)
{
  const dvr_entry_t *de = aux;
  epg_genre_t *genre;
  char buf[64];

  if (de->de_bcast == NULL)
    return "";
  genre = LIST_FIRST(&de->de_bcast->genre);
  if (!genre || !genre->code)
    return "";
  epg_genre_get_str(genre, 0, 1, buf, sizeof(buf), "en");
  return dvr_do_prefix(id, fmt, buf, tmp, tmplen);
}

static const char *
dvr_sub_owner(const char *id, const char *fmt, const void *aux, char *tmp, size_t tmplen)
{
  return dvr_do_prefix(id, fmt, ((dvr_entry_t *)aux)->de_owner, tmp, tmplen);
}

static const char *
dvr_sub_creator(const char *id, const char *fmt, const void *aux, char *tmp, size_t tmplen)
{
  return dvr_do_prefix(id, fmt, ((dvr_entry_t *)aux)->de_creator, tmp, tmplen);
}

static const char *
dvr_sub_last_error(const char *id, const char *fmt, const void *aux, char *tmp, size_t tmplen)
{
  return dvr_do_prefix(id, fmt, streaming_code2txt(((dvr_entry_t *)aux)->de_last_error), tmp, tmplen);
}

static const char *
dvr_sub_start(const char *id, const char *fmt, const void *aux, char *tmp, size_t tmplen)
{
  char buf[16];
  snprintf(buf, sizeof(buf), "%"PRItime_t, (time_t)dvr_entry_get_start_time((dvr_entry_t *)aux, 0));
  return dvr_do_prefix(id, fmt, buf, tmp, tmplen);
}

static const char *
dvr_sub_errors(const char *id, const char *fmt, const void *aux, char *tmp, size_t tmplen)
{
  char buf[16];
  snprintf(buf, sizeof(buf), "%"PRIu32, (uint32_t)((dvr_entry_t *)aux)->de_errors);
  return dvr_do_prefix(id, fmt, buf, tmp, tmplen);
}

static const char *
dvr_sub_data_errors(const char *id, const char *fmt, const void *aux, char *tmp, size_t tmplen)
{
  char buf[16];
  snprintf(buf, sizeof(buf), "%"PRIu32, (uint32_t)((dvr_entry_t *)aux)->de_data_errors);
  return dvr_do_prefix(id, fmt, buf, tmp, tmplen);
}

static const char *
dvr_sub_stop(const char *id, const char *fmt, const void *aux, char *tmp, size_t tmplen)
{
  char buf[16];
  snprintf(buf, sizeof(buf), "%"PRItime_t, (time_t)dvr_entry_get_stop_time((dvr_entry_t *)aux));
  return dvr_do_prefix(id, fmt, buf, tmp, tmplen);
}

static const char *
dvr_sub_comment(const char *id, const char *fmt, const void *aux, char *tmp, size_t tmplen)
{
  return dvr_do_prefix(id, fmt, ((dvr_entry_t *)aux)->de_comment, tmp, tmplen);
}

static htsstr_substitute_t dvr_subs_entry[] = {
  { .id = "?t",  .getval = dvr_sub_title },
  { .id = "? t", .getval = dvr_sub_title },
  { .id = "?-t", .getval = dvr_sub_title },
  { .id = "?_t", .getval = dvr_sub_title },
  { .id = "?.t", .getval = dvr_sub_title },
  { .id = "?,t", .getval = dvr_sub_title },
  { .id = "?;t", .getval = dvr_sub_title },
  { .id = "?s",  .getval = dvr_sub_subtitle_or_summary },
  { .id = "? s", .getval = dvr_sub_subtitle_or_summary },
  { .id = "?-s", .getval = dvr_sub_subtitle_or_summary },
  { .id = "?_s", .getval = dvr_sub_subtitle_or_summary },
  { .id = "?.s", .getval = dvr_sub_subtitle_or_summary },
  { .id = "?,s", .getval = dvr_sub_subtitle_or_summary },
  { .id = "?;s", .getval = dvr_sub_subtitle_or_summary },
  { .id = "?u",  .getval = dvr_sub_subtitle },
  { .id = "? u", .getval = dvr_sub_subtitle },
  { .id = "?-u", .getval = dvr_sub_subtitle },
  { .id = "?_u", .getval = dvr_sub_subtitle },
  { .id = "?.u", .getval = dvr_sub_subtitle },
  { .id = "?,u", .getval = dvr_sub_subtitle },
  { .id = "?;u", .getval = dvr_sub_subtitle },
  { .id = "?m",  .getval = dvr_sub_summary },
  { .id = "? m", .getval = dvr_sub_summary },
  { .id = "?-m", .getval = dvr_sub_summary },
  { .id = "?_m", .getval = dvr_sub_summary },
  { .id = "?.m", .getval = dvr_sub_summary },
  { .id = "?,m", .getval = dvr_sub_summary },
  { .id = "?;m", .getval = dvr_sub_summary },
  { .id = "e",   .getval = dvr_sub_episode },
  { .id = " e",  .getval = dvr_sub_episode },
  { .id = "-e",  .getval = dvr_sub_episode },
  { .id = "_e",  .getval = dvr_sub_episode },
  { .id = ".e",  .getval = dvr_sub_episode },
  { .id = ",e",  .getval = dvr_sub_episode },
  { .id = ";e",  .getval = dvr_sub_episode },
  { .id = "B",   .getval = dvr_sub_episode_numeral },
  { .id = "1B",  .getval = dvr_sub_episode_numeral },
  { .id = "2B",  .getval = dvr_sub_episode_numeral },
  { .id = "3B",  .getval = dvr_sub_episode_numeral },
  { .id = "4B",  .getval = dvr_sub_episode_numeral },
  { .id = "5B",  .getval = dvr_sub_episode_numeral },
  { .id = "6B",  .getval = dvr_sub_episode_numeral },
  { .id = "7B",  .getval = dvr_sub_episode_numeral },
  { .id = "8B",  .getval = dvr_sub_episode_numeral },
  { .id = "9B",  .getval = dvr_sub_episode_numeral },
  { .id = "A",   .getval = dvr_sub_episode_numeral },
  { .id = "1A",  .getval = dvr_sub_episode_numeral },
  { .id = "2A",  .getval = dvr_sub_episode_numeral },
  { .id = "3A",  .getval = dvr_sub_episode_numeral },
  { .id = "4A",  .getval = dvr_sub_episode_numeral },
  { .id = "5A",  .getval = dvr_sub_episode_numeral },
  { .id = "6A",  .getval = dvr_sub_episode_numeral },
  { .id = "7A",  .getval = dvr_sub_episode_numeral },
  { .id = "8A",  .getval = dvr_sub_episode_numeral },
  { .id = "9A",  .getval = dvr_sub_episode_numeral },
  { .id = "c",   .getval = dvr_sub_channel },
  { .id = " c",  .getval = dvr_sub_channel },
  { .id = "-c",  .getval = dvr_sub_channel },
  { .id = "_c",  .getval = dvr_sub_channel },
  { .id = ".c",  .getval = dvr_sub_channel },
  { .id = ",c",  .getval = dvr_sub_channel },
  { .id = ";c",  .getval = dvr_sub_channel },
  { .id = "g",   .getval = dvr_sub_genre },
  { .id = " g",  .getval = dvr_sub_genre },
  { .id = "-g",  .getval = dvr_sub_genre },
  { .id = "_g",  .getval = dvr_sub_genre },
  { .id = ".g",  .getval = dvr_sub_genre },
  { .id = ",g",  .getval = dvr_sub_genre },
  { .id = ";g",  .getval = dvr_sub_genre },
  { .id = "q",   .getval = dvr_sub_scraper_friendly_with_genre_subdir },
  { .id = "1q",  .getval = dvr_sub_scraper_friendly_with_genre_subdir },
  { .id = "2q",  .getval = dvr_sub_scraper_friendly_with_genre_subdir },
  { .id = "3q",  .getval = dvr_sub_scraper_friendly_with_genre_subdir_full },
  { .id = "Q",   .getval = dvr_sub_scraper_friendly_without_genre_subdir },
  { .id = "1Q",  .getval = dvr_sub_scraper_friendly_without_genre_subdir },
  { .id = "2Q",  .getval = dvr_sub_scraper_friendly_without_genre_subdir },
  { .id = "3Q",  .getval = dvr_sub_scraper_friendly_without_genre_subdir_full },
  { .id = NULL,  .getval = NULL }
};

static const char *
dvr_sub_strftime(const char *id, const char *fmt, const void *aux, char *tmp, size_t tmplen)
{
  char fid[8], *p;
  snprintf(fid, sizeof(fid), "%%%s", id);
  strftime(tmp, tmplen, fid, (struct tm *)aux);
  for (p = tmp; *p; p++)
    if (*p == ':')
      *p = '-';
  return dvr_clean_directory_separator(tmp, tmp, tmplen);
}

static htsstr_substitute_t dvr_subs_time[] = {
  { .id = "a", .getval = dvr_sub_strftime }, /* The abbreviated name of the day of the week */
  { .id = "A", .getval = dvr_sub_strftime }, /* The full name of the day of the week */
  { .id = "b", .getval = dvr_sub_strftime }, /* The abbreviated month name */
  { .id = "B", .getval = dvr_sub_strftime }, /* The full month name */
  { .id = "c", .getval = dvr_sub_strftime }, /* The preferred date and time representation */
  { .id = "C", .getval = dvr_sub_strftime }, /* The century number (year/100) as a 2-digit integer */
  { .id = "d", .getval = dvr_sub_strftime }, /* The day of the month as a decimal number (range 01 to 31) */
  { .id = "D", .getval = dvr_sub_strftime }, /* Equivalent to %m/%d/%y */
  { .id = "e", .getval = dvr_sub_strftime }, /* The day of the month as a decimal number (range 01 to 31) */

  { .id = "Ec", .getval = dvr_sub_strftime }, /* alternatives */
  { .id = "EC", .getval = dvr_sub_strftime },
  { .id = "Ex", .getval = dvr_sub_strftime },
  { .id = "EX", .getval = dvr_sub_strftime },
  { .id = "Ey", .getval = dvr_sub_strftime },
  { .id = "EY", .getval = dvr_sub_strftime },

  { .id = "F", .getval = dvr_sub_strftime }, /* Equivalent to %m/%d/%y */
  { .id = "G", .getval = dvr_sub_strftime }, /* The ISO 8601 week-based year with century */
  { .id = "g", .getval = dvr_sub_strftime }, /* Like %G, but without century */
  { .id = "h", .getval = dvr_sub_strftime }, /* Equivalent to %b */
  { .id = "H", .getval = dvr_sub_strftime }, /* The hour (range 00 to 23) */
  { .id = "j", .getval = dvr_sub_strftime }, /* The day of the year (range 000 to 366) */
  { .id = "k", .getval = dvr_sub_strftime }, /* The hour (range 0 to 23) - with space */
  { .id = "l", .getval = dvr_sub_strftime }, /* The hour (range 1 to 12) - with space */
  { .id = "m", .getval = dvr_sub_strftime }, /* The month (range 01 to 12) */
  { .id = "M", .getval = dvr_sub_strftime }, /* The minute (range 00 to 59) */

  { .id = "Od", .getval = dvr_sub_strftime }, /* alternatives */
  { .id = "Oe", .getval = dvr_sub_strftime },
  { .id = "OH", .getval = dvr_sub_strftime },
  { .id = "OI", .getval = dvr_sub_strftime },
  { .id = "Om", .getval = dvr_sub_strftime },
  { .id = "OM", .getval = dvr_sub_strftime },
  { .id = "OS", .getval = dvr_sub_strftime },
  { .id = "Ou", .getval = dvr_sub_strftime },
  { .id = "OU", .getval = dvr_sub_strftime },
  { .id = "OV", .getval = dvr_sub_strftime },
  { .id = "Ow", .getval = dvr_sub_strftime },
  { .id = "OW", .getval = dvr_sub_strftime },
  { .id = "Oy", .getval = dvr_sub_strftime },

  { .id = "p", .getval = dvr_sub_strftime }, /* AM/PM */
  { .id = "P", .getval = dvr_sub_strftime }, /* am/pm */
  { .id = "r", .getval = dvr_sub_strftime }, /* a.m./p.m. */
  { .id = "R", .getval = dvr_sub_strftime }, /* %H:%M */
  { .id = "s", .getval = dvr_sub_strftime }, /* The number of seconds since the Epoch */
  { .id = "S", .getval = dvr_sub_strftime }, /* The seconds (range 00 to 60) */
  { .id = "T", .getval = dvr_sub_strftime }, /* %H:%M:%S */
  { .id = "u", .getval = dvr_sub_strftime }, /* The day of the week as a decimal, range 1 to 7, Monday being 1 */
  { .id = "U", .getval = dvr_sub_strftime }, /* The week number of the current year as a decimal number, range 00 to 53 (Sunday) */
  { .id = "V", .getval = dvr_sub_strftime }, /* The  ISO 8601  week  number (range 01 to 53) */
  { .id = "w", .getval = dvr_sub_strftime }, /* The day of the week as a decimal, range 0 to 6, Sunday being 0 */
  { .id = "W", .getval = dvr_sub_strftime }, /* The week number of the current year as a decimal number, range 00 to 53 (Monday) */
  { .id = "x", .getval = dvr_sub_strftime }, /* The preferred date representation */
  { .id = "X", .getval = dvr_sub_strftime }, /* The preferred time representation */
  { .id = "y", .getval = dvr_sub_strftime }, /* The year as a decimal number without a century (range 00 to 99) */
  { .id = "Y", .getval = dvr_sub_strftime }, /* The year as a decimal number including the century */
  { .id = "z", .getval = dvr_sub_strftime }, /* The +hhmm or -hhmm numeric timezone */
  { .id = "Z", .getval = dvr_sub_strftime }, /* The timezone name or abbreviation */

  { .id = NULL, .getval = NULL }
};

static const char *
dvr_sub_str(const char *id, const char *fmt, const void *aux, char *tmp, size_t tmplen)
{
  return (const char *)aux;
}

static const char *
dvr_sub_str_separator(const char *id, const char *fmt, const void *aux, char *tmp, size_t tmplen)
{
  strlcpy(tmp, (const char *)aux, tmplen);
  return dvr_clean_directory_separator(tmp, tmp, tmplen);
}

static htsstr_substitute_t dvr_subs_extension[] = {
  { .id = "x", .getval = dvr_sub_str_separator },
  { .id = NULL, .getval = NULL }
};

static htsstr_substitute_t dvr_subs_tally[] = {
  { .id = "n", .getval = dvr_sub_str_separator },
  { .id = NULL, .getval = NULL }
};

static htsstr_substitute_t dvr_subs_postproc_entry[] = {
  { .id = "t",  .getval = dvr_sub_title },
  { .id = "s",  .getval = dvr_sub_subtitle_or_summary },
  { .id = "u",  .getval = dvr_sub_subtitle },
  { .id = "U",  .getval = dvr_sub_uuid },
  { .id = "m",  .getval = dvr_sub_summary },
  { .id = "p",  .getval = dvr_sub_episode },
  { .id = "d",  .getval = dvr_sub_description },
  { .id = "g",  .getval = dvr_sub_genre },
  { .id = "c",  .getval = dvr_sub_channel },
  { .id = "e",  .getval = dvr_sub_last_error },
  { .id = "C",  .getval = dvr_sub_creator },
  { .id = "O",  .getval = dvr_sub_owner },
  { .id = "S",  .getval = dvr_sub_start },
  { .id = "E",  .getval = dvr_sub_stop },
  { .id = "r",  .getval = dvr_sub_errors },
  { .id = "R",  .getval = dvr_sub_data_errors },
  { .id = "Z",  .getval = dvr_sub_comment },
  { .id = "B",  .getval = dvr_sub_episode_numeral },
  { .id = "A",  .getval = dvr_sub_episode_numeral },
  { .id = NULL, .getval = NULL }
};

static const char *
dvr_sub_basename(const char *id, const char *fmt, const void *aux, char *tmp, size_t tmplen)
{
  strlcpy(tmp, (const char *)aux, tmplen);
  return basename(tmp);
}

static htsstr_substitute_t dvr_subs_postproc_filename[] = {
  { .id = "f",  .getval = dvr_sub_str },
  { .id = "b",  .getval = dvr_sub_basename },
  { .id = NULL, .getval = NULL }
};

static const char *
dvr_sub_basic_info(const char *id, const char *fmt, const void *aux, char *tmp, size_t tmplen)
{
  htsmsg_t *info = (htsmsg_t *)aux, *e;
  htsmsg_field_t *f;
  const char *s;
  size_t l = 0;

  if (info)
    info = htsmsg_get_list(info, "info");
  if (!info)
    return "";

  tmp[0] = '\0';
  HTSMSG_FOREACH(f, info) {
    if (!(e = htsmsg_field_get_map(f))) continue;
    if ((s = htsmsg_get_str(e, "type")) != NULL)
      tvh_strlcatf(tmp, tmplen, l, "%s%s", l > 0 ? "," : "", s);
  }
  return tmp;
}

static htsstr_substitute_t dvr_subs_postproc_info[] = {
  { .id = "i",  .getval = dvr_sub_basic_info },
  { .id = NULL, .getval = NULL }
};

static char *dvr_find_last_path_component(char *path)
{
  char *res, *p;
  for (p = path, res = NULL; *p; p++) {
    if (*p == '\\') {
      p++;
    } else {
      if (*p == '/')
        res = p;
    }
  }
  return res;
}

static char *dvr_find_next_path_component(char *path)
{
  char *res, *p;
  for (p = res = path; *p; p++) {
    if (*p == '\\') {
      p++;
    } else {
      if (*p == '/')
        return p + 1;
    }
  }
  return NULL;
}

/**
 * Filename generator
 *
 * - convert from utf8
 * - avoid duplicate filenames
 *
 */
/*
 * G3BD-P73: recording-file registration separated from
 * pathname generation. The existing call order is preserved.
 */
static void
dvr_rec_register_filename(dvr_entry_t *de, const char *filename)
{
  htsmsg_t *m;

  if (de->de_files == NULL)
    de->de_files = htsmsg_create_list();

  m = htsmsg_create_map();
  htsmsg_add_str(m, "filename", filename);
  /* Explicit lifecycle marker: old entries without it are not inferred
   * to have been interrupted. */
  htsmsg_add_u32(m, "g3bd_file_open", 1);
  htsmsg_add_msg(de->de_files, NULL, m);
}

static int
pvr_generate_filename(dvr_entry_t *de, const streaming_start_t *ss,
                      const char *storage, int create_dirs,
                      char *result, size_t result_size)
{
  char filename[PATH_MAX];
  char path[PATH_MAX + 1];
  char ptmp[PATH_MAX];
  char number[16];
  char tmp[MAX(PATH_MAX, 512)];
  char *lastpath = NULL;
  int tally = 0;
  struct stat st;
  char *s, *x, *fmtstr, *dirsep;
  struct tm tm;
  dvr_config_t *cfg;
  size_t l, j, k;
  long max;
  int dir_dosubs;

  if (de == NULL)
    return -1;

  cfg = de->de_config;
  if (tvh_str_default(storage, NULL) == NULL)
    return -1;

  dir_dosubs = de->de_directory == NULL ||
              (de->de_directory[0] == '$' &&
               de->de_directory[1] == '$');

  localtime_r(&de->de_start, &tm);

  strlcpy(path, storage, sizeof(path));
  l = strlen(path);
  if (l + 1 >= sizeof(path)) {
    tvherror(LS_DVR, "wrong storage path");
    return -1;
  }

  /* Remove trailing slash */
  while (l > 0 && path[l-1] == '/')
    path[--l] = '\0';
  if (l + 1 >= sizeof(path))
    l--;
  path[l++] = '/';
  path[l] = '\0';

  fmtstr = cfg->dvr_pathname;
  while (*fmtstr == '/')
    fmtstr++;

  /* Substitute DVR entry formatters */
  htsstr_substitute(fmtstr, path + l, sizeof(path) - l, '$', dvr_subs_entry, de, tmp, sizeof(tmp));

  /* Own directory? */
  if (de->de_directory) {
    dirsep = dvr_find_last_path_component(path + l);
    if (dirsep)
      strcpy(filename, dirsep + 1);
    else
      strcpy(filename, path + l);
    if (dir_dosubs) {
      htsstr_substitute(de->de_directory+2, ptmp, sizeof(ptmp), '$', dvr_subs_entry, de, tmp, sizeof(tmp));
    } else {
      strlcpy(ptmp, de->de_directory, sizeof(ptmp));
    }
    s = ptmp;
    while (*s == '/')
      s++;
    j = strlen(s);
    while (j > 0 && s[j-1] == '/')
      j--;
    s[j] = '\0';
    snprintf(path + l, sizeof(path) - l, "%s", s);
    snprintf(path + l + j, sizeof(path) - (l + j), "/%s", filename);
  }

  /* Substitute time formatters */
  htsstr_substitute(path + l, filename, sizeof(filename), '%', dvr_subs_time, &tm, tmp, sizeof(tmp));

  /* Substitute extension */
  htsstr_substitute(filename, path + l, sizeof(path) - l, '$', dvr_subs_extension,
                    muxer_suffix(de->de_chain->prch_muxer, ss) ?: "", tmp, sizeof(tmp));

  /* Cleanup all directory names */
  x = path + l;
  filename[j = 0] = '\0';
  while (1) {
    dirsep = dvr_find_next_path_component(x);
    if (tvh_str_default(dirsep, NULL) == NULL)
      break;
    *(dirsep - 1) = '\0';
    if (*x) {
      s = cleanup_filename(cfg, x, dir_dosubs);
      if (s == NULL)
        return -1;
      tvh_strlcatf(filename, sizeof(filename), j, "%s/", s);
      free(s);
    }
    x = dirsep;
  }
  tvh_strlcatf(filename, sizeof(filename), j, "%s", x);
  snprintf(path + l, sizeof(path) - l, "%s", filename);

  /* Deescape directory path and create directory tree */
  dirsep = dvr_find_last_path_component(path + l);
  if (dirsep) {
    *dirsep = '\0';
    dirsep++;
  } else {
    if (l > 0) {
      assert(path[l-1] == '/');
      path[l-1] = '\0';
    }
    dirsep = path + l;
  }
  htsstr_unescape_to(path, filename, sizeof(filename));
  /* G3BD-P64: USB directories created through dirfd. */
  if (create_dirs &&
      makedirs(LS_DVR, filename,
               cfg->dvr_muxcnf.m_directory_permissions, 0, -1, -1) != 0)
    return -1;
  /* G3BD-P65: directories may not exist in secure USB mode. */
  if (create_dirs)
    max = pathconf(filename, _PC_NAME_MAX);
  else
    max = MIN(NAME_MAX, 255);

  if (max < 8)
    max = NAME_MAX;
  if (max > 255 && cfg->dvr_windows_compatible_filenames)
    max = 255;
  max -= 2;
  j = strlen(filename);
  snprintf(filename + j, sizeof(filename) - j, "/%s", dirsep);
  if (filename[j] == '/')
    j++;

  /* Unique filename loop */
  while (1) {

    /* Prepare the name portion */
    if (tally > 0) {
      snprintf(number, sizeof(number), "-%d", tally);
    } else {
      number[0] = '\0';
    }
    /* Check the maximum filename length */
    l = strlen(number);
    k = strlen(filename + j);
    if (l + k > max) {
      s = (char *)htsstr_substitute_find(filename + j, '$');
      if (s == NULL || s - (filename + j) < (l + k) - max) {
cut1:
        l = j + (max - l);
        if (filename[l - 1] == '$') /* not optimal */
          filename[l + 1] = '\0';
        else
          filename[l] = '\0';
      } else {
        x = (char *)htsstr_escape_find(filename + j, s - (filename + j) - ((l + k) - max));
        if (x == NULL)
          goto cut1;
        k = strlen(s);
        memmove(x, s, k);
        x[k] = '\0';
      }
    }

    htsstr_substitute(filename + j, ptmp, sizeof(ptmp), '$', dvr_subs_tally, number, tmp, sizeof(tmp));
    s = cleanup_filename(cfg, ptmp, 1);
    if (s == NULL) {
      free(lastpath);
      return -1;
    }

    /* Construct the final filename */
    memcpy(path, filename, j);
    path[j] = '\0';
    htsstr_unescape_to(s, path + j, sizeof(path) - j);
    free(s);

    if (lastpath) {
      if (strcmp(path, lastpath) == 0) {
        free(lastpath);
        tvherror(LS_DVR, "unable to create unique name (missing $n in format string?)");
        return -1;
      }
    }

    /* G3BD-P76: only ENOENT identifies a free candidate. */
    if (stat(path, &st) == -1) {
      if (errno != ENOENT) {
        tvherror(LS_DVR,
                 "Unable to check recording path '%s': %s",
                 path, strerror(errno));
        free(lastpath);
        return -1;
      }
      tvhdebug(LS_DVR, "Recording filename available: %s", path);
      break;
    }

    tvhdebug(LS_DVR, "Overwrite protection, file \"%s\" exists", path);

    free(lastpath);
    lastpath = strdup(path);
    tally++;
  }

  free(lastpath);
  /* G3BD-P74: return candidate without registering it. */
  if (!result || strlcpy(result, path, result_size) >= result_size)
    return -1;

  return 0;
}

/**
 *
 */
static void
dvr_rec_fatal_error(dvr_entry_t *de, const char *fmt, ...)
{
  char msgbuf[256];

  va_list ap;
  va_start(ap, fmt);

  vsnprintf(msgbuf, sizeof(msgbuf), fmt, ap);
  va_end(ap);

  tvherror(LS_DVR, "Recording error: \"%s\": %s",
	   dvr_get_filename(de) ?: lang_str_get(de->de_title, NULL), msgbuf);
}

/**
 *
 */
static void
dvr_notify(dvr_entry_t *de)
{
  if (de->de_last_notify + sec2mono(5) < mclk()) {
    idnode_notify_changed(&de->de_id);
    de->de_last_notify = mclk();
    htsp_dvr_entry_update_stats(de);
  }
}

/**
 *
 */
static void
dvr_rec_set_state(dvr_entry_t *de, dvr_rs_state_t newstate, int error)
{
  if (de->de_last_error != error && error)
    de->de_errors++;
  dvr_entry_set_state(de, de->de_sched_state, newstate, error);
}

/*
 * G3BD: automatic USB recording selection.
 * Prefer an eligible USB volume at recording start.
 * Preserve configured-storage fallback when USB is unavailable or full.
 * Secure-open failures remain fatal; never redirect mid-recording.
 *
 * Returns 1 when muxer adopts an opened USB FD, 0 when USB is unavailable
 * or fails the non-destructive space check, -1 on an attempted USB open error.
 */
static int
dvr_rec_usb_open_experimental(dvr_entry_t *de, const streaming_start_t *ss,
                              muxer_t *muxer, char *filename, size_t size,
                              char volume_token[33])
{
  char mountpoint[PATH_MAX];
  const char *relative;
  int detection, rootfd, fd, n, err;
  unsigned long expected_mount_id = 0;
  unsigned long current_mount_id = 0;
  size_t mlen;
  dvr_config_t *cfg = de->de_config;

  htsmsg_field_t *last = htsmsg_field_last(de->de_files);
  htsmsg_t *previous = last ? htsmsg_field_get_map(last) : NULL;
  const char *prior_path = previous ? htsmsg_get_str(previous, "filename") : NULL;
  const char *prior_token = previous ? htsmsg_get_str(previous, "g3bd_usb_volume_id") : NULL;

  if (prior_token || (prior_path && !strncmp(prior_path, "/var/media/", 11))) {
    const char *end = prior_path && !strncmp(prior_path, "/var/media/", 11)
      ? strchr(prior_path + 11, '/') : NULL;
    if (!prior_token || !end || (size_t)(end - prior_path) >= sizeof(mountpoint))
      return -EAGAIN;
    memcpy(mountpoint, prior_path, end - prior_path);
    mountpoint[end - prior_path] = 0;
    if (dvr_usb_storage_check_mount_identity(mountpoint, &expected_mount_id) != 1)
      return -EAGAIN;
  } else {
    detection = dvr_usb_storage_detect_identity(mountpoint, sizeof(mountpoint),
                                                &expected_mount_id);
    if (detection <= 0) {
      if (detection < 0)
        tvhwarn(LS_DVR, "G3BD USB: detection failed; use configured storage");
      return 0;
    }
  }

  if (!dvr_vfs_rec_start_check_path(cfg, mountpoint)) {
    tvhwarn(LS_DVR, "G3BD USB: space check failed at %s", mountpoint);
    return prior_token ? -EAGAIN : 0;
  }

  rootfd = dvr_usb_secure_open_root(mountpoint);
  if (rootfd < 0) {
    tvherror(LS_DVR, "G3BD USB: mount changed before secure open: %s", mountpoint);
    return prior_token ? -EAGAIN : -1;
  }

  if (!(dvr_usb_storage_check_mount_identity(
          mountpoint, &current_mount_id) == 1 &&
        current_mount_id == expected_mount_id &&
        dvr_usb_secure_root_matches_id(rootfd, expected_mount_id) &&
        dvr_usb_secure_root_is_current(rootfd, mountpoint))) {
    tvherror(LS_DVR, "G3BD USB: selected mount is no longer current");
    close(rootfd);
    return prior_token ? -EAGAIN : -1;
  }

  /* Marker is created on the USB only after verifying the mounted root. */
  if ((prior_token
       ? dvr_usb_secure_volume_token_read(rootfd, volume_token) ||
         strcmp(prior_token, volume_token)
       : dvr_usb_secure_volume_token(rootfd, volume_token)) ||
      !(dvr_usb_storage_check_mount_identity(
          mountpoint, &current_mount_id) == 1 &&
        current_mount_id == expected_mount_id &&
        dvr_usb_secure_root_matches_id(rootfd, expected_mount_id) &&
        dvr_usb_secure_root_is_current(rootfd, mountpoint))) {
    tvherror(LS_DVR, "G3BD USB: unable to verify persistent volume token");
    close(rootfd);
    return prior_token ? -EAGAIN : -1;
  }

  mlen = strlen(mountpoint);
  for (n = 0; n < 32; n++) {
    if (pvr_generate_filename(de, ss, mountpoint, 0, filename, size)) {
      tvherror(LS_DVR, "G3BD USB: filename generation failed");
      close(rootfd);
      return prior_token ? -EAGAIN : -1;
    }
    if (strncmp(filename, mountpoint, mlen) || filename[mlen] != '/' ||
        filename[mlen + 1] == '\0') {
      tvherror(LS_DVR, "G3BD USB: generated path outside mount");
      close(rootfd);
      return prior_token ? -EAGAIN : -1;
    }
    relative = filename + mlen + 1;
    fd = dvr_usb_secure_open_at(rootfd, relative,
             cfg->dvr_muxcnf.m_directory_permissions,
             cfg->dvr_muxcnf.m_file_permissions);
    if (fd >= 0) {
      /* Recheck after create: a replaced mount must not be accepted. */
      if (!(dvr_usb_storage_check_mount_identity(
          mountpoint, &current_mount_id) == 1 &&
        current_mount_id == expected_mount_id &&
        dvr_usb_secure_root_matches_id(rootfd, expected_mount_id) &&
        dvr_usb_secure_root_is_current(rootfd, mountpoint))) {
        tvherror(LS_DVR, "G3BD USB: mount changed during file creation");
        err = ESTALE;
      } else if (muxer_open_fd(muxer, fd, filename) == 0) {
        close(rootfd);
        tvhinfo(LS_DVR, "G3BD USB: recording opened on %s", mountpoint);
        return 1;
      } else {
        err = errno ? errno : EIO;
      }
      /*
       * G3BD-P152D12: fail closed without path-based rollback.
       * A pathname can be replaced between inode verification and unlink.
       * On failed adoption the caller still owns fd. Close it, but never
       * unlink a potentially replaced pathname.
       *
       * An unadopted file may remain on the selected USB filesystem.
       * Its pathname is diagnostic only and may subsequently change.
       */
      tvhwarn(LS_DVR,
              "G3BD USB: file not adopted; no unlink attempted: %s",
              filename);
      close(fd);
      close(rootfd);
      errno = err;
      tvherror(LS_DVR, "G3BD USB: opened file not adopted by muxer");
      return prior_token ? -EAGAIN : -1;
    }
    if (errno != EEXIST) {
      err = errno;
      close(rootfd);
      errno = err;
      tvherror(LS_DVR, "G3BD USB: secure open failed: %s", strerror(err));
      return prior_token ? -EAGAIN : -1;
    }
    /* The name now exists; generate a different candidate next time. */
  }
  close(rootfd);
  tvherror(LS_DVR, "G3BD USB: exhausted unique recording names");
  return prior_token ? -EAGAIN : -1;
}

/**
 *
 */
static int
dvr_rec_start(dvr_entry_t *de, const streaming_start_t *ss)
{
  const source_info_t *si = &ss->ss_si;
  streaming_start_t *ss_copy;
  const streaming_start_component_t *ssc;
  char res[14], asp[14], sr[6], ch[7];
  dvr_config_t *cfg = de->de_config;
  profile_chain_t *prch = de->de_chain;
  htsmsg_t *info, *e;
  htsmsg_field_t *f;
  muxer_t *muxer;
  struct stat st;
  int i;
  char generated_filename[PATH_MAX];
  char usb_volume_token[33] = {0};


  if (!cfg) {
    dvr_rec_fatal_error(de, "Unable to determine config profile");
    return -1;
  }

  if (!prch) {
    dvr_rec_fatal_error(de, "Unable to determine stream profile");
    return -1;
  }

  if (!(muxer = prch->prch_muxer)) {
    if (profile_chain_reopen(prch, &cfg->dvr_muxcnf, NULL, 0)) {
      dvr_rec_fatal_error(de, "Unable to reopen muxer");
      return -1;
    }
    muxer = prch->prch_muxer;
  }

  if(!muxer) {
    dvr_rec_fatal_error(de, "Unable to create muxer");
    return -1;
  }

  /* USB is experimental and opt-in; the normal internal path is unchanged. */
  i = dvr_rec_usb_open_experimental(de, ss, muxer,
                                    generated_filename,
                                    sizeof(generated_filename),
                                    usb_volume_token);
  if (i == -EAGAIN)
    return i;
  if (i < 0) {
    dvr_rec_fatal_error(de, "Unable to open experimental USB recording");
    return -1;
  }
  if (i == 0 && strncmp(cfg->dvr_storage, "/var/media/", 11) == 0) {
    dvr_rec_fatal_error(de, "Configured USB volume is unavailable");
    return -1;
  }
  if (i == 0) {
    if (stat(cfg->dvr_storage, &st) || !S_ISDIR(st.st_mode)) {
      dvr_rec_fatal_error(de, "Unable to create file in directory '%s'", cfg->dvr_storage);
      return -1;
    }
    if (!dvr_vfs_rec_start_check(cfg)) {
      dvr_rec_fatal_error(de, "Not enough free disk space");
      return SM_CODE_NO_SPACE;
    }
    if (pvr_generate_filename(de, ss, cfg->dvr_storage, 1,
                              generated_filename,
                              sizeof(generated_filename))) {
      dvr_rec_fatal_error(de, "Unable to create file");
      return -1;
    }
    if (muxer_open_file(muxer, generated_filename)) {
      dvr_rec_fatal_error(de, "Unable to open file");
      return -1;
    }
  }

  dvr_rec_register_filename(de, generated_filename);
  if (i == 1) {
    htsmsg_field_t *last = htsmsg_field_last(de->de_files);
    htsmsg_t *file_map = last ? htsmsg_field_get_map(last) : NULL;
    if (file_map)
      htsmsg_add_str(file_map, "g3bd_usb_volume_id", usb_volume_token);
  }
  /* The first payload must never precede its durable file mapping. */
  if (idnode_save_dvr_now(&de->de_id)) {
    dvr_rec_fatal_error(de, "Unable to persist recording file mapping");
    return -1;
  }
  dvr_vfs_refresh_entry(de);

  ss_copy = streaming_start_copy(ss);

  if(muxer_init(muxer, ss_copy, lang_str_get(de->de_title, NULL))) {
    dvr_rec_fatal_error(de, "Unable to init file");
    goto _err;
  }

  if(cfg->dvr_tag_files) {
    if(muxer_write_meta(muxer, de->de_bcast, de->de_comment)) {
      dvr_rec_fatal_error(de, "Unable to write meta data");
      goto _err;
    }
  }

  tvhinfo(LS_DVR, "%s from "
	 "adapter: \"%s\", "
	 "network: \"%s\", mux: \"%s\", provider: \"%s\", "
	 "service: \"%s\"",

	 dvr_get_filename(de) ?: lang_str_get(de->de_title, NULL),
	 si->si_adapter  ?: "<N/A>",
	 si->si_network  ?: "<N/A>",
	 si->si_mux      ?: "<N/A>",
	 si->si_provider ?: "<N/A>",
	 si->si_service  ?: "<N/A>");


  tvhinfo(LS_DVR,
	 " #  %-16s  %-4s  %-10s  %-12s  %-11s  %-8s",
	 "type",
	 "lang",
	 "resolution",
	 "aspect ratio",
	 "sample rate",
	 "channels");

  info = htsmsg_create_list();
  for(i = 0; i < ss_copy->ss_num_components; i++) {
    ssc = &ss_copy->ss_components[i];

    if(ssc->ssc_muxer_disabled)
      continue;

    e = htsmsg_create_map();
    htsmsg_add_str(e, "type", streaming_component_type2txt(ssc->es_type));
    if (ssc->es_lang[0])
       htsmsg_add_str(e, "language", ssc->es_lang);

    if(SCT_ISAUDIO(ssc->es_type)) {
      htsmsg_add_u32(e, "audio_type", ssc->es_audio_type);
      if(ssc->es_audio_version)
        htsmsg_add_u32(e, "audio_version", ssc->es_audio_version);
      if(ssc->es_sri < 16)
	snprintf(sr, sizeof(sr), "%d", sri_to_rate(ssc->es_sri));
      else
	strcpy(sr, "?");

      if(ssc->es_channels == 6)
	snprintf(ch, sizeof(ch), "5.1");
      else if(ssc->es_channels == 0)
	strcpy(ch, "?");
      else
	snprintf(ch, sizeof(ch), "%d", ssc->es_channels);
    } else {
      sr[0] = ch[0] = 0;
    }

    if(SCT_ISVIDEO(ssc->es_type)) {
      if(ssc->es_width && ssc->es_height)
	snprintf(res, sizeof(res), "%dx%d",
		 ssc->es_width, ssc->es_height);
      else
	strcpy(res, "?");

      if(ssc->es_aspect_num &&  ssc->es_aspect_den)
	snprintf(asp, sizeof(asp), "%d:%d",
		 ssc->es_aspect_num, ssc->es_aspect_den);
      else
	strcpy(asp, "?");

      htsmsg_add_u32(e, "width",      ssc->es_width);
      htsmsg_add_u32(e, "height",     ssc->es_height);
      htsmsg_add_u32(e, "duration",   ssc->es_frame_duration);
      htsmsg_add_u32(e, "aspect_num", ssc->es_aspect_num);
      htsmsg_add_u32(e, "aspect_den", ssc->es_aspect_den);
    } else {
      res[0] = asp[0] = 0;
    }

    if (SCT_ISSUBTITLE(ssc->es_type)) {
      htsmsg_add_u32(e, "composition_id", ssc->es_composition_id);
      htsmsg_add_u32(e, "ancillary_id",   ssc->es_ancillary_id);
    }

    tvhinfo(LS_DVR,
	   "%2d  %-16s  %-4s  %-10s  %-12s  %-11s  %-8s  %s",
	   ssc->es_index,
	   streaming_component_type2txt(ssc->es_type),
	   ssc->es_lang,
	   res,
	   asp,
	   sr,
	   ch,
	   ssc->ssc_disabled ? "<disabled, no valid input>" : "");
    htsmsg_add_msg(info, NULL, e);
  }

  streaming_start_unref(ss_copy);

  /* update the info field for a filename */
  if ((f = htsmsg_field_last(de->de_files)) != NULL &&
      (e = htsmsg_field_get_map(f)) != NULL) {
    htsmsg_set_msg(e, "info", info);
    htsmsg_set_s64(e, "start", gclk());
  } else {
    htsmsg_destroy(info);
  }
  return 0;

_err:
  streaming_start_unref(ss_copy);
  return -1;
}

/**
 *
 */
static inline int
dvr_thread_global_lock(dvr_entry_t *de, int *run)
{
  if (atomic_add(&de->de_thread_shutdown, 1) > 0) {
    *run = 0;
    return 0;
  }
  while (tvh_mutex_timedlock(&global_lock, 10000)) {
    if (atomic_get(&de->de_thread_shutdown) > 1) {
      *run = 0;
      return 0;
    }
  }
  return 1;
}

/**
 *
 */
static inline void
dvr_thread_global_unlock(dvr_entry_t *de)
{
  tvh_mutex_unlock(&global_lock);
  atomic_dec(&de->de_thread_shutdown, 1);
}

/**
 *
 */
static void
dvr_streaming_restart(dvr_entry_t *de, int *run)
{
  if (dvr_thread_global_lock(de, run)) {
    service_restart(de->de_s->ths_service);
    dvr_thread_global_unlock(de);
  }
}

/**
 *
 */
static int
dvr_thread_pkt_stats(dvr_entry_t *de, th_pkt_t *pkt, int payload)
{
  th_subscription_t *ts;
  int ret = 0;

  if ((ts = de->de_s) != NULL) {
    if (pkt->pkt_err) {
      de->de_data_errors += pkt->pkt_err;
      ret = 1;
    }
    if (payload && pkt->pkt_payload)
      subscription_add_bytes_out(ts, pktbuf_len(pkt->pkt_payload));
  }
  return ret;
}

/**
 *
 */
static int
dvr_thread_mpegts_stats(dvr_entry_t *de, void *sm_data)
{
  th_subscription_t *ts;
  pktbuf_t *pb = sm_data;
  int ret = 0;

  if (pb) {
    if ((ts = de->de_s) != NULL) {
      if (pb->pb_err) {
        de->de_data_errors += pb->pb_err;
        ret = 1;
      }
      subscription_add_bytes_out(ts, pktbuf_len(pb));
    }
  }
  return ret;
}

/**
 *
 */
/* Open the exact volume-verified recording and retain its descriptor.
 * Do not validate a path and then reopen it by name. */
int
dvr_open_recording_usb_file(const char *path, const char *expected)
{
  const char *slash;
  char root[4096];
  unsigned long mount_id = 0;
  size_t n;
  int rootfd, filefd = -1;

  if (!path || strncmp(path, "/var/media/", 11) ||
      !expected || strlen(expected) != 32)
    return -1;
  slash = strchr(path + 11, '/');
  if (!slash || !slash[1]) return -1;
  n = (size_t)(slash - path);
  if (n >= sizeof(root)) return -1;
  memcpy(root, path, n);
  root[n] = '\0';
  if (dvr_usb_storage_check_mount_identity(root, &mount_id) != 1)
    return -1;
  rootfd = dvr_usb_secure_open_root(root);
  if (rootfd < 0) return -1;
  if (!dvr_usb_secure_root_matches_id(rootfd, mount_id) ||
      !dvr_usb_secure_root_is_current(rootfd, root) ||
      dvr_usb_secure_recording_verify_at(rootfd, slash + 1, expected, &filefd) ||
      !dvr_usb_secure_root_is_current(rootfd, root)) {
    if (filefd >= 0) close(filefd);
    filefd = -1;
  }
  close(rootfd);
  return filefd;
}

/* Called from the DVR thread, outside global_lock, only during packet
 * writes. Do not select a different storage device during rotation. */
static int
dvr_rotate_segment_fd(muxer_t *muxer, int oldfd, void *opaque)
{
  dvr_entry_t *de = opaque;
  htsmsg_field_t *field;
  htsmsg_t *old, *next, *info;
  const char *name, *token, *slash;
  char root[PATH_MAX], path[PATH_MAX], id[33], actual[33];
  struct stat oldst, verified, newst;
  unsigned long mount_id = 0;
  size_t len, count = 0;
  int run = 1, rootfd = -1, checkfd = -1, fd = -1, n, result = -1;
  (void)muxer;
  if (!dvr_thread_global_lock(de, &run))
    return -1;
  HTSMSG_FOREACH(field, de->de_files) count++;
  if (count >= 128) goto done;
  field = htsmsg_field_last(de->de_files);
  old = field ? htsmsg_field_get_map(field) : NULL;
  name = old ? htsmsg_get_str(old, "filename") : NULL;
  token = old ? htsmsg_get_str(old, "g3bd_usb_volume_id") : NULL;
  if (!name || strncmp(name, "/var/media/", 11) ||
      !token || strlen(token) != 32 || fstat(oldfd, &oldst))
    goto done;
  memcpy(id, token, sizeof(id));
  slash = strchr(name + 11, '/');
  if (!slash || !slash[1]) goto done;
  len = slash - name;
  if (len >= sizeof(root)) goto done;
  memcpy(root, name, len);
  root[len] = 0;
  if (dvr_usb_storage_check_mount_identity(root, &mount_id) != 1)
    goto done;
  rootfd = dvr_usb_secure_open_root(root);
  if (rootfd < 0 || !dvr_usb_secure_root_matches_id(rootfd, mount_id) ||
      !dvr_usb_secure_root_matches_id(oldfd, mount_id) ||
      !dvr_usb_secure_root_is_current(rootfd, root) ||
      dvr_usb_secure_recording_verify_at(rootfd, slash+1, id, &checkfd) ||
      fstat(checkfd, &verified) || oldst.st_dev != verified.st_dev ||
      oldst.st_ino != verified.st_ino)
    goto done;
  for (n = 1; n <= 128; n++) {
    char uuid[UUID_HEX_SIZE];
    const char *base = strrchr(name, '/');
    int k = snprintf(path, sizeof(path), "%.*s/segment-%s-%03d.ts",
                     (int)(base-name), name,
                     idnode_uuid_as_str(&de->de_id, uuid), n);
    if (k < 0 || (size_t)k >= sizeof(path)) goto done;
    fd = dvr_usb_secure_open_at(rootfd, path+len+1,
           de->de_config->dvr_muxcnf.m_directory_permissions,
           de->de_config->dvr_muxcnf.m_file_permissions);
    if (fd >= 0) break;
    if (errno != EEXIST) goto done;
  }
  if (fd < 0 || fstat(fd, &newst) || newst.st_dev != oldst.st_dev ||
      !dvr_usb_secure_root_matches_id(rootfd, mount_id) ||
      !dvr_usb_secure_root_is_current(rootfd, root) ||
      dvr_usb_secure_volume_token_read(rootfd, actual) || strcmp(id, actual))
    goto done;
  info = htsmsg_get_list(old, "info");
  dvr_rec_register_filename(de, path);
  field = htsmsg_field_last(de->de_files);
  next = htsmsg_field_get_map(field);
  htsmsg_add_str(next, "g3bd_usb_volume_id", id);
  htsmsg_add_u32(next, "segment_continuous", 1);
  htsmsg_set_s64(next, "start", gclk());
  if (info) htsmsg_set_msg(next, "info", htsmsg_copy(info));
  htsmsg_set_s64(old, "stop", gclk());
  htsmsg_set_s64(old, "size", oldst.st_size);
  htsmsg_delete_field(old, "g3bd_file_open");
  dvr_vfs_refresh_entry(de);
  dvr_entry_changed(de);
  /* Commit the new file mapping before the writer can emit payload.
   * Keep the empty registered file on failure; never unlink by path. */
  if (idnode_save_dvr_now(&de->de_id)) {
    tvherror(LS_DVR, "Unable to persist recording segment mapping");
    goto done;
  }
  result = fd;
  fd = -1;
done:
  if (fd >= 0) close(fd);
  if (checkfd >= 0) close(checkfd);
  if (rootfd >= 0) close(rootfd);
  dvr_thread_global_unlock(de);
  return result;
}

static int
dvr_thread_rec_start(dvr_entry_t **_de, streaming_start_t *ss,
                     int *run, int *started, int64_t *dts_offset,
                     const char *postproc)
{
  dvr_entry_t *de = *_de;
  profile_chain_t *prch = de->de_chain;
  int ret = 0;

  if (*started) {
    if (muxer_reconfigure(prch->prch_muxer, ss) >= 0)
      return 1;
    tvhwarn(LS_DVR, "Unable to reconfigure \"%s\"",
            dvr_get_filename(de) ?: lang_str_get(de->de_title, NULL));

    // Try to restart the recording if the muxer doesn't
    // support reconfiguration of the streams.
    if (!dvr_thread_global_lock(de, run)) {
      *dts_offset = PTS_UNSET;
      *started = 0;
      return 0;
    }
    dvr_thread_epilog(de, postproc);
    *dts_offset = PTS_UNSET;
    *started = 0;
    if (de->de_config->dvr_clone)
      *_de = dvr_entry_clone(de);
    dvr_thread_global_unlock(de);
    de = *_de;
  }

  if (!*started) {
    if (!dvr_thread_global_lock(de, run))
      return 0;
    int code = dvr_rec_start(de, ss);
    if (code == -EAGAIN) {
      dvr_rec_set_state(de, DVR_RS_ERROR, SM_CODE_INVALID_TARGET);
      dvr_thread_global_unlock(de);
      return -EAGAIN;
    }
    if (code == 0)
      dvr_rec_set_state(de, DVR_RS_WAIT_PROGRAM_START, 0);
    /* Persist entry so we save the filename details to avoid orphan
     * files if we crash before the programme completes recording.
     */
    de->de_rating_label = NULL;  //Forget the rating label pointer and only rely on the saved values from here on.
    dvr_entry_changed(de);
    htsp_dvr_entry_update(de);
    if(code == 0) {
      ret = 1;
      *started = 1;
      prch = de->de_chain;
      if (prch->prch_muxer->m_config.m_type == MC_PASS) {
        htsmsg_field_t *last = htsmsg_field_last(de->de_files);
        htsmsg_t *file = last ? htsmsg_field_get_map(last) : NULL;
        if (file && htsmsg_get_str(file, "g3bd_usb_volume_id")) {
          prch->prch_muxer->m_rotate_fd = dvr_rotate_segment_fd;
          prch->prch_muxer->m_rotate_opaque = de;
        }
      }
    } else {
      /* dvr_stop_recording() would join this very thread */
      dvr_stop_recording_deferred(de, code == SM_CODE_NO_SPACE ? SM_CODE_NO_SPACE : SM_CODE_INVALID_TARGET);
    }
    dvr_thread_global_unlock(de);
  }
  return ret;
}

/**
 *
 */
static inline int
dts_pts_valid(th_pkt_t *pkt, int64_t dts_offset)
{
  if (pkt->pkt_dts == PTS_UNSET ||
      pkt->pkt_pts == PTS_UNSET ||
      dts_offset == PTS_UNSET ||
      pkt->pkt_dts < dts_offset ||
      pkt->pkt_pts < dts_offset)
    return 0;
  return 1;
}

/**
 *
 */
static int64_t
get_dts_ref(th_pkt_t *pkt, streaming_start_t *ss)
{
  const streaming_start_component_t *ssc;
  int64_t audio = PTS_UNSET;
  int i;

  if (pkt->pkt_dts == PTS_UNSET)
    return PTS_UNSET;
  for (i = 0; i < ss->ss_num_components; i++) {
    ssc = &ss->ss_components[i];
    if (ssc->es_index == pkt->pkt_componentindex) {
      if (SCT_ISVIDEO(ssc->es_type))
        return pkt->pkt_dts;
      if (audio == PTS_UNSET && SCT_ISAUDIO(ssc->es_type))
        audio = pkt->pkt_dts;
    }
  }
  return audio;
}

/**
 *
 */
/* A recording-side watchdog. Merge repeated gaps until media delivery
 * has been stable for ten seconds. An isolated packet or a drained buffer
 * during reconnection must not split an outage into multiple incidents.
 * This measures delivery to DVR, not exact missing programme duration. */
typedef struct dvr_input_gap {
  int64_t last;
  int64_t stable_since;
  int active;
} dvr_input_gap_t;

#define DVR_INPUT_GAP_SECONDS 30
#define DVR_INPUT_STABLE_SECONDS 10
#define DVR_INPUT_STABLE_MAX_INTERVAL 5
static void
dvr_input_gap_check(dvr_entry_t *de, dvr_input_gap_t *gap, int media,
                    int running_disabled, int comm_skip,
                    time_t real_start, int *initial_checked)
{
  int64_t now = mclk();
  time_t start, stop, pause;

  if (!running_disabled) {
    start = atomic_get_time_t(&de->de_running_start);
    stop = atomic_get_time_t(&de->de_running_stop);
    pause = atomic_get_time_t(&de->de_running_pause);
    if ((stop && stop > start) ||
        (comm_skip && pause && pause >= start)) {
      memset(gap, 0, sizeof(*gap));
      return;
    }
  }
  /* For clock-scheduled recordings (including XMLTV events without
   * an EIT running flag), include the wait before the first accepted
   * packet, excluding warm-up. Never infer a missing start from an
   * EIT-controlled programme whose actual start is not known here. */
  if (!*initial_checked && gclk() >= real_start) {
    *initial_checked = 1;
    if (running_disabled && gclk() - real_start >= DVR_INPUT_GAP_SECONDS) {
      if (de->de_input_gaps < UINT32_MAX)
        de->de_input_gaps++;
      tvhwarn(LS_DVR, "Recording input gap: %s (%"PRId64" seconds, initial)",
              lang_str_get(de->de_title, NULL),
              (int64_t)(gclk() - real_start));
      gap->active = 1;
    }
  }
  if (gap->last && now - gap->last >= sec2mono(DVR_INPUT_GAP_SECONDS)) {
    if (!gap->active) {
      if (de->de_input_gaps < UINT32_MAX)
        de->de_input_gaps++;
      tvhwarn(LS_DVR, "Recording input gap: %s (%"PRId64" seconds)",
              lang_str_get(de->de_title, NULL),
              (int64_t)((now - gap->last) / sec2mono(1)));
    }
    gap->active = 1;
    gap->stable_since = 0;
  }
  if (!media) {
    memset(gap, 0, sizeof(*gap));
    return;
  }
  if (gap->active) {
    if (!gap->stable_since || !gap->last ||
        now - gap->last > sec2mono(DVR_INPUT_STABLE_MAX_INTERVAL))
      gap->stable_since = now;
    if (now - gap->stable_since >= sec2mono(DVR_INPUT_STABLE_SECONDS)) {
      gap->active = 0;
      gap->stable_since = 0;
    }
  }
  gap->last = now;
}

static void *
dvr_thread(void *aux)
{
  dvr_entry_t *de = aux;
  profile_chain_t *prch = de->de_chain;
  streaming_queue_t *sq = &prch->prch_sq;
  struct streaming_message_queue backlog;
  streaming_message_t *sm, *sm2;
  th_pkt_t *pkt, *pkt2, *pkt3;
  streaming_start_t *ss = NULL;
  int run = 1, started = 0, muxing = 0, comm_skip, rs;
  int epg_running = 0, old_epg_running, epg_pause = 0;
  int commercial = COMMERCIAL_UNKNOWN;
  int running_disabled;
  int64_t packets = 0, dts_offset = PTS_UNSET;
  dvr_input_gap_t input_gap = { 0 };
  int initial_gap_checked = 0;
  int64_t storage_retry = 0;
  time_t now, real_start, start_time = 0, running_start = 0, running_stop = 0;
  char *postproc;
  char ubuf[UUID_HEX_SIZE];

  if (!dvr_thread_global_lock(de, &run))
    return NULL;
  comm_skip = de->de_config->dvr_skip_commercials;
  postproc  = de->de_config->dvr_postproc ? strdup(de->de_config->dvr_postproc) : NULL;
  running_disabled = dvr_entry_get_epg_running(de) <= 0;
  real_start = dvr_entry_get_start_time(de, 0);
  tvhtrace(LS_DVR, "%s - recoding thread started for \"%s\"",
           idnode_uuid_as_str(&de->de_id, ubuf), lang_str_get(de->de_title, NULL));
  if (!running_disabled && de->de_bcast) {
    now = gclk();
    switch (de->de_bcast->running) {
    case EPG_RUNNING_PAUSE:
      atomic_set_time_t(&de->de_running_pause, now);
      /* fall through */
    case EPG_RUNNING_NOW:
      atomic_set_time_t(&de->de_running_start, now);
      break;
    }
  }
  dvr_thread_global_unlock(de);

  TAILQ_INIT(&backlog);

  tvh_mutex_lock(&sq->sq_mutex);
  while(run) {
    sm = TAILQ_FIRST(&sq->sq_queue);
    if(sm == NULL) {
      tvh_cond_wait(&sq->sq_cond, &sq->sq_mutex);
      continue;
    }
    streaming_queue_remove(sq, sm);

    old_epg_running = epg_running;
    if (running_disabled) {
      epg_running = real_start <= gclk();
    } else if (sm->sm_type == SMT_PACKET || sm->sm_type == SMT_MPEGTS) {
      running_start = atomic_get_time_t(&de->de_running_start);
      running_stop  = atomic_get_time_t(&de->de_running_stop);
      if (running_start > 0) {
        epg_running = running_start >= running_stop ? 1 : 0;
        if (epg_running && atomic_get_time_t(&de->de_running_pause) >= running_start)
          epg_running = 2;
      } else if (running_stop == 0) {
        if (start_time + 2 >= gclk()) {
          TAILQ_INSERT_TAIL(&backlog, sm, sm_link);
          continue;
        } else {
          if (TAILQ_FIRST(&backlog))
            streaming_queue_clear(&backlog);
          epg_running = real_start <= gclk();
        }
      } else {
        epg_running = 0;
      }
    }
    if (epg_running != old_epg_running)
      tvhtrace(LS_DVR, "%s - running flag changed from %d to %d",
               idnode_uuid_as_str(&de->de_id, ubuf), old_epg_running, epg_running);

    tvh_mutex_unlock(&sq->sq_mutex);

    switch(sm->sm_type) {

    case SMT_PACKET:
      pkt = sm->sm_data;

      rs = DVR_RS_RUNNING;
      if (!epg_running)
        rs = DVR_RS_EPG_WAIT;
      else if (pkt->pkt_commercial == COMMERCIAL_YES || epg_running == 2)
        rs = DVR_RS_COMMERCIAL;
      if (!storage_retry)
        dvr_rec_set_state(de, rs, 0);

      if ((rs == DVR_RS_COMMERCIAL && comm_skip) || !epg_running) {
        if (gclk() >= real_start)
          initial_gap_checked = 1; /* intentional wait or commercial skip */
        memset(&input_gap, 0, sizeof(input_gap));
        if (ss && packets && running_start == 0) {
          dvr_streaming_restart(de, &run);
          packets = 0;
          started = 0;
        }
        break;
      }

      if (epg_pause != (epg_running == 2)) {
        epg_pause = epg_running == 2;
	if (muxing) muxer_add_marker(prch->prch_muxer);
      } else if (commercial != pkt->pkt_commercial) {
        commercial = pkt->pkt_commercial;
        if (muxing) muxer_add_marker(prch->prch_muxer);
      } else if (atomic_exchange(&de->de_running_change, 0)) {
        if (muxing) muxer_add_marker(prch->prch_muxer);
      }

      if (ss == NULL)
        break;

      if (muxing == 0) {
        if (storage_retry && mclk() < storage_retry)
          break;
        int ready = dvr_thread_rec_start(&de, ss, &run, &started, &dts_offset, postproc);
        if (ready == -EAGAIN) {
          storage_retry = mclk() + sec2mono(1);
          streaming_queue_clear(&backlog);
          break;
        }
        if (!ready)
        {
          tvherror(LS_DVR, "Recording thread failed to start. (SMT_PACKET)");
          run = 0;
          break;
        }
        tvhtrace(LS_DVR, "%s - muxing activated", idnode_uuid_as_str(&de->de_id, ubuf));
      }

      storage_retry = 0;
      muxing = 1;
      while ((sm2 = TAILQ_FIRST(&backlog)) != NULL) {
        TAILQ_REMOVE(&backlog, sm2, sm_link);
        pkt2 = sm2->sm_data;
        if (pkt2->pkt_dts != PTS_UNSET) {
          if (dts_offset == PTS_UNSET)
            dts_offset = get_dts_ref(pkt2, ss);
          if (dts_pts_valid(pkt2, dts_offset)) {
            pkt3 = pkt_copy_shallow(pkt2);
            pkt3->pkt_dts -= dts_offset;
            if (pkt3->pkt_pts != PTS_UNSET)
              pkt3->pkt_pts -= dts_offset;
            dvr_thread_pkt_stats(de, pkt3, 1);
            muxer_write_pkt(prch->prch_muxer, sm2->sm_type, pkt3);
          } else {
            dvr_thread_pkt_stats(de, pkt2, 0);
          }
        }
        streaming_msg_free(sm2);
      }
      if (dts_offset == PTS_UNSET)
        dts_offset = get_dts_ref(pkt, ss);
      if (dts_pts_valid(pkt, dts_offset)) {
        pkt3 = pkt_copy_shallow(pkt);
        pkt3->pkt_dts -= dts_offset;
        if (pkt3->pkt_pts != PTS_UNSET)
          pkt3->pkt_pts -= dts_offset;
        dvr_input_gap_check(de, &input_gap, 1, running_disabled, comm_skip,
                            real_start, &initial_gap_checked);
        dvr_thread_pkt_stats(de, pkt3, 1);
        muxer_write_pkt(prch->prch_muxer, sm->sm_type, pkt3);
      } else {
        dvr_thread_pkt_stats(de, pkt, 0);
      }
      dvr_notify(de);
      packets++;
      break;

    case SMT_MPEGTS:
      rs = DVR_RS_RUNNING;
      if (!epg_running)
        rs = DVR_RS_EPG_WAIT;
      else if (epg_running == 2)
        rs = DVR_RS_COMMERCIAL;
      if (!storage_retry)
        dvr_rec_set_state(de, rs, 0);

      if (ss == NULL)
        break;

      if ((rs == DVR_RS_COMMERCIAL && comm_skip) || !epg_running) {
        if (gclk() >= real_start)
          initial_gap_checked = 1; /* intentional wait or commercial skip */
        memset(&input_gap, 0, sizeof(input_gap));
        if (packets && running_start == 0) {
          dvr_streaming_restart(de, &run);
          packets = 0;
          started = 0;
        }
        break;
      }

      if (epg_pause != (epg_running == 2)) {
        epg_pause = epg_running == 2;
	if (muxing) muxer_add_marker(prch->prch_muxer);
      } else if (atomic_exchange(&de->de_running_change, 0)) {
        if (muxing) muxer_add_marker(prch->prch_muxer);
      }

      if (muxing == 0) {
        if (storage_retry && mclk() < storage_retry)
          break;
        int ready = dvr_thread_rec_start(&de, ss, &run, &started, &dts_offset, postproc);
        if (ready == -EAGAIN) {
          storage_retry = mclk() + sec2mono(1);
          streaming_queue_clear(&backlog);
          break;
        }
        if (!ready)
        {
          tvherror(LS_DVR, "Recording thread failed to start. (SMT_MPEGTS)");
          run = 0;
          break;
        }
        tvhtrace(LS_DVR, "%s - muxing activated", idnode_uuid_as_str(&de->de_id, ubuf));
      }

      storage_retry = 0;
      muxing = 1;
      int write_error = 0;
      while ((sm2 = TAILQ_FIRST(&backlog)) != NULL) {
        TAILQ_REMOVE(&backlog, sm2, sm_link);
        dvr_thread_mpegts_stats(de, sm2->sm_data);
        write_error = muxer_write_pkt(prch->prch_muxer, sm2->sm_type, sm2->sm_data);
        sm2->sm_data = NULL;
        streaming_msg_free(sm2);
        if (write_error) break;
      }
      dvr_input_gap_check(de, &input_gap, 1, running_disabled, comm_skip,
                            real_start, &initial_gap_checked);
      dvr_thread_mpegts_stats(de, sm->sm_data);
      if (!write_error) {
        write_error = muxer_write_pkt(prch->prch_muxer, sm->sm_type, sm->sm_data);
        sm->sm_data = NULL;
      }
      if (write_error && prch->prch_muxer->m_rotate_fd) {
        streaming_queue_clear(&backlog);
        if (dvr_thread_global_lock(de, &run)) {
          if (de->de_input_gaps < UINT32_MAX)
            de->de_input_gaps++;
          dvr_thread_epilog(de, NULL);
          dvr_thread_global_unlock(de);
          started = muxing = 0;
          storage_retry = mclk() + sec2mono(1);
        }
        break;
      }
      dvr_notify(de);
      packets++;
      break;

    case SMT_START:
      start_time = gclk();
      packets = 0;
      if (ss)
	streaming_start_unref(ss);
      ss = streaming_start_copy((streaming_start_t *)sm->sm_data);
      break;

    case SMT_STOP:
       if (sm->sm_code != SM_CODE_SOURCE_RECONFIGURED)
         dvr_input_gap_check(de, &input_gap, 0, running_disabled, comm_skip,
                             real_start, &initial_gap_checked);
       if (sm->sm_code == SM_CODE_SOURCE_RECONFIGURED) {
	 // Subscription is restarting, wait for SMT_START
	 if (muxing)
           tvhtrace(LS_DVR, "%s - source reconfigured", idnode_uuid_as_str(&de->de_id, ubuf));
	 muxing = 0; // reconfigure muxer

       } else if(sm->sm_code == 0) {
	 // Recording is completed

	/* G3BD-P152D56: success only after muxer close. */
        goto fin;

      } else if (de->de_last_error != sm->sm_code) {
	 // Error during recording

	dvr_rec_set_state(de, DVR_RS_ERROR, sm->sm_code);
	tvherror(LS_DVR, "Recording stopped: \"%s\": %s",
                dvr_get_filename(de) ?: lang_str_get(de->de_title, NULL),
                streaming_code2txt(sm->sm_code));

fin:
        streaming_queue_clear(&backlog);
        if (!dvr_thread_global_lock(de, &run))
          break;
        dvr_thread_epilog(de, postproc);
        /* Do not replace an existing failure with success. */
        if (sm->sm_code == SM_CODE_OK &&
            de->de_last_error == SM_CODE_OK) {
          dvr_entry_set_state(de, de->de_sched_state,
                              de->de_rec_state, SM_CODE_OK);
          tvhinfo(LS_DVR, "Recording completed: \"%s\"",
                  dvr_get_filename(de) ?:
                  lang_str_get(de->de_title, NULL));
        }
        dvr_thread_global_unlock(de);
	start_time = 0;
	started = 0;
	muxing = 0;
	if (ss) {
	  streaming_start_unref(ss);
	  ss = NULL;
        }
      }
      break;

    case SMT_SERVICE_STATUS:
      if (sm->sm_code & TSS_PACKETS) {

      } else if (sm->sm_code & TSS_ERRORS) {

	int code = tss2errcode(sm->sm_code);

	if(de->de_last_error != code) {
	  dvr_rec_set_state(de, DVR_RS_ERROR, code);
	  tvherror(LS_DVR, "Streaming error: \"%s\": %s",
		   dvr_get_filename(de) ?: lang_str_get(de->de_title, NULL),
		   streaming_code2txt(code));
	}
      }
      break;

    case SMT_NOSTART:

      if (de->de_last_error != sm->sm_code) {
	dvr_rec_set_state(de, DVR_RS_PENDING, sm->sm_code);

	tvherror(LS_DVR, "Recording unable to start: \"%s\": %s",
	         dvr_get_filename(de) ?: lang_str_get(de->de_title, NULL),
	         streaming_code2txt(sm->sm_code));
      }
      break;

    case SMT_GRACE:
    case SMT_NOSTART_WARN:
    case SMT_SPEED:
    case SMT_SKIP:
    case SMT_SIGNAL_STATUS:
    case SMT_TIMESHIFT_STATUS:
    case SMT_DESCRAMBLE_INFO:
      break;

    case SMT_EXIT:
      dvr_input_gap_check(de, &input_gap, 0, running_disabled, comm_skip,
                             real_start, &initial_gap_checked);
      run = 0;
      break;
    }//END of switch statement

    streaming_msg_free(sm);
    tvh_mutex_lock(&sq->sq_mutex);
  }//END of while loop

  tvh_mutex_unlock(&sq->sq_mutex);

  streaming_queue_clear(&backlog);

  if (ss)
    streaming_start_unref(ss);

  return postproc;
}

/**
 *
 */
void
dvr_spawn_cmd(dvr_entry_t *de, const char *cmd, const char *filename, int pre)
{
  char buf1[MAX(PATH_MAX, 2048)], *buf2;
  char tmp[MAX(PATH_MAX, 512)];
  htsmsg_t *info = NULL, *e;
  htsmsg_field_t *f;
  char **args;

  if (!pre) {
    if ((f = htsmsg_field_last(de->de_files)) != NULL &&
        (e = htsmsg_field_get_map(f)) != NULL) {
      if (filename == NULL) {
        filename = htsmsg_get_str(e, "filename");
        if (filename == NULL)
          return;
      }
      info = htsmsg_get_list(e, "info");
    } else {
      return;
    }
  }

  /* Substitute DVR entry formatters */
  htsstr_substitute(cmd, buf1, sizeof(buf1), '%', dvr_subs_postproc_entry, de, tmp, sizeof(tmp));
  buf2 = tvh_strdupa(buf1);
  /* Substitute filename formatters */
  if (!pre) {
    htsstr_substitute(buf2, buf1, sizeof(buf1), '%', dvr_subs_postproc_filename, filename, tmp, sizeof(tmp));
    buf2 = tvh_strdupa(buf1);
  }
  /* Substitute info formatters */
  if (info)
    htsstr_substitute(buf2, buf1, sizeof(buf1), '%', dvr_subs_postproc_info, info, tmp, sizeof(tmp));

  args = htsstr_argsplit(buf1);
  if(args[0])
    spawnv(args[0], (void *)args, NULL, 1, 1);

  htsstr_argsplit_free(args);
}

/**
 *
 */
static void
dvr_thread_epilog(dvr_entry_t *de, const char *dvr_postproc)
{
  profile_chain_t *prch = de->de_chain;
  htsmsg_t *e;
  htsmsg_field_t *f;

  lock_assert(&global_lock);

  if (prch == NULL || prch->prch_muxer == NULL)
    return;

  /*
   * G3BD-P152D56:
   * A successful stream stop does not prove that the file
   * was written and finalized successfully.
   *
   * Some muxers report write failures through m_errors
   * rather than through the packet-writing return value.
   */
  {
    muxer_t *muxer = prch->prch_muxer;
    muxer->m_rotate_fd = NULL;
    int close_rc = muxer_close(muxer);
    int write_errors = muxer->m_errors;

    if (close_rc != 0 || write_errors > 0) {
      tvherror(LS_DVR,
               "G3BD: recording write/finalize failure: "
               "close_rc=%d muxer_errors=%d",
               close_rc, write_errors);

      f = htsmsg_field_last(de->de_files);
      e = f ? htsmsg_field_get_map(f) : NULL;
      if (e)
        htsmsg_set_u32(e, "segment_interrupted", 1);

      /* Preserve an earlier, more specific streaming error. */
      if (de->de_last_error == SM_CODE_OK)
        dvr_rec_set_state(de, DVR_RS_ERROR,
                          SM_CODE_UNDEFINED_ERROR);
    }

    muxer_destroy(muxer);
  }
  prch->prch_muxer = NULL;

  if ((f = htsmsg_field_last(de->de_files)) != NULL &&
      (e = htsmsg_field_get_map(f)) != NULL) {
    htsmsg_set_s64(e, "stop", gclk());
    htsmsg_delete_field(e, "g3bd_file_open");
  }

  if(dvr_postproc && dvr_postproc[0])
    dvr_spawn_cmd(de, dvr_postproc, NULL, 0);

  idnode_changed(&de->de_id);
}

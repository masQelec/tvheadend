/*
 *  Digital Video Recorder - file system management
 *  Copyright (C) 2015 Jaroslav Kysela
 *  Copyright (C) 2015 Glenn Christiaensen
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

#include "tvheadend.h"
#include "dvr.h"
#include "dvr_usb_storage.h"
#include "dvr_usb_secure_open.h"
#include <unistd.h>
#include <string.h>
#include "atomic.h"
#include "htsp_server.h"
#include "notify.h"
#include "tvhvfs.h"

#define MIB(v)   ((int64_t)v*((int64_t)1024*1024))
#define TOMIB(v) (v/((int64_t)1024*1024))

struct dvr_vfs_list dvrvfs_list;

static int dvr_disk_space_config_idx;
static int dvr_disk_space_config_size;
static int64_t dvr_disk_space_config_lastdelete;
static int64_t dvr_bfree;
static int64_t dvr_btotal;
static int64_t dvr_bused;
static tvh_mutex_t dvr_disk_space_mutex;
static mtimer_t dvr_disk_space_timer;
static tasklet_t dvr_disk_space_tasklet;
static uint64_t dvr_mountinfo_fingerprint;
static int dvr_mountinfo_fingerprint_valid;

static int
dvr_mountinfo_changed(void)
{
  FILE *fp;
  unsigned char buf[4096];
  size_t n, i;
  uint64_t hash = UINT64_C(14695981039346656037);

  fp = fopen("/proc/self/mountinfo", "r");
  if (!fp)
    return 0;
  while ((n = fread(buf, 1, sizeof(buf), fp)) != 0)
    for (i = 0; i < n; i++) {
      hash ^= buf[i];
      hash *= UINT64_C(1099511628211);
    }
  if (ferror(fp)) {
    fclose(fp);
    return 0;
  }
  fclose(fp);

  if (dvr_mountinfo_fingerprint_valid &&
      hash == dvr_mountinfo_fingerprint)
    return 0;
  dvr_mountinfo_fingerprint = hash;
  dvr_mountinfo_fingerprint_valid = 1;
  return 1;
}

/*
 *
 */
static dvr_vfs_t *
dvr_vfs_find(dvr_vfs_t *old, tvh_fsid_t *id)
{
  dvr_vfs_t *dv;

  if (old && tvh_vfs_fsid_match(&old->fsid, id))
    return old;
  LIST_FOREACH(dv, &dvrvfs_list, link)
    if (tvh_vfs_fsid_match(&dv->fsid, id))
      return dv;
  dv = calloc(1, sizeof(*dv));
  dv->fsid = *id;
  LIST_INSERT_HEAD(&dvrvfs_list, dv, link);
  return dv;
}

static dvr_vfs_t *
dvr_vfs_find1(dvr_vfs_t *old, htsmsg_t *m)
{
  int64_t v;
  tvh_fsid_t fsid;
  const char *s;

  if (!htsmsg_get_s64(m, "fsid", &v)) {
    fsid.fsid = v;
    fsid.id[0] = '\0';
    return dvr_vfs_find(old, &fsid);
  } else if ((s = htsmsg_get_str(m, "fsid0")) != NULL) {
    fsid.fsid = 0;
    strlcpy(fsid.id, s, sizeof(fsid.id));
    return dvr_vfs_find(old, &fsid);
  }
  return NULL;
}

/*
 *
 */
/* Read USB accounting from the verified file descriptor, never from
 * a potentially recycled mount pathname. Legacy unmarked USB records
 * remain visible but are not attributed to an unverified filesystem. */
static int
dvr_vfs_recording_stat(const char *filename, htsmsg_t *m,
                       struct stat *st, tvh_fsid_t *fsid)
{
  const char *token = htsmsg_get_str(m, "g3bd_usb_volume_id");
  const char *slash;
  char root[PATH_MAX];
  size_t len;
  unsigned long mount_id = 0;
  int rootfd, fd = -1, rc = -1;
  struct statvfs sv;
  tvh_fsid_t pathid;
  struct stat pathst;

  if (!filename)
    return -1;
  if (!token && strncmp(filename, "/var/media/", 11))
    return stat(filename, st) || tvh_vfs_fsid_build(filename, NULL, fsid) ? -1 : 0;

  if (!token || strncmp(filename, "/var/media/", 11) ||
      !(slash = strchr(filename + 11, '/')) || !slash[1])
    return -1;
  len = slash - filename;
  if (len >= sizeof(root))
    return -1;
  memcpy(root, filename, len);
  root[len] = 0;
  if (dvr_usb_storage_check_mount_identity(root, &mount_id) != 1)
    return -1;
  rootfd = dvr_usb_secure_open_root(root);
  if (rootfd < 0)
    return -1;
  if (dvr_usb_secure_root_matches_id(rootfd, mount_id) &&
      dvr_usb_secure_recording_verify_at(rootfd, slash + 1, token, &fd) == 0 &&
      !fstat(fd, st) && !fstatvfs(fd, &sv) &&
      !tvh_vfs_fsid_build(root, NULL, &pathid) &&
      !stat(root, &pathst) && pathst.st_dev == st->st_dev &&
      tvh_fsid(sv.f_fsid) == pathid.fsid &&
      dvr_usb_secure_root_is_current(rootfd, root)) {
    *fsid = pathid;
    rc = 0;
  }
  if (fd >= 0)
    close(fd);
  close(rootfd);
  return rc;
}

void
dvr_vfs_refresh_entry(dvr_entry_t *de)
{
  htsmsg_field_t *f;
  htsmsg_t *m;
  struct stat st;
  dvr_vfs_t *vfs = NULL;
  uint64_t size;
  const char *filename;
  tvh_fsid_t fsid;

  lock_assert(&global_lock);
  if (de->de_files == NULL)
    return;
  HTSMSG_FOREACH(f, de->de_files)
    if ((m = htsmsg_field_get_map(f)) != NULL) {
      vfs = dvr_vfs_find1(vfs, m);
      if (vfs) {
        size = htsmsg_get_s64_or_default(m, "size", 0);
        vfs->used_size = size <= vfs->used_size ? vfs->used_size - size : 0;
      }
      filename = htsmsg_get_str(m, "filename");
      if (dvr_vfs_recording_stat(filename, m, &st, &fsid))
        goto rem;
      htsmsg_delete_field(m, "fsid");
      htsmsg_delete_field(m, "fsid0");
      vfs = dvr_vfs_find(vfs, &fsid);
      if (vfs && st.st_size >= 0) {
        if (fsid.fsid != 0)
          htsmsg_set_s64(m, "fsid", fsid.fsid);
        else
          htsmsg_set_str(m, "fsid0", fsid.id);
        htsmsg_set_s64(m, "size", st.st_size);
        vfs->used_size += st.st_size;
      } else {
rem:
        htsmsg_delete_field(m, "fsid");
        htsmsg_delete_field(m, "fsid0");
        htsmsg_delete_field(m, "size");
      }
    }
}

/*
 *
 */
void
dvr_vfs_remove_entry(dvr_entry_t *de)
{
  htsmsg_field_t *f;
  htsmsg_t *m;
  dvr_vfs_t *vfs = NULL;
  uint64_t size;

  lock_assert(&global_lock);
  HTSMSG_FOREACH(f, de->de_files)
    if ((m = htsmsg_field_get_map(f)) != NULL) {
      vfs = dvr_vfs_find1(vfs, m);
      if (vfs) {
        size = htsmsg_get_s64_or_default(m, "size", 0);
        vfs->used_size = size <= vfs->used_size ? vfs->used_size - size : 0;
      }
      htsmsg_delete_field(m, "fsid");
      htsmsg_delete_field(m, "fsid0");
      htsmsg_delete_field(m, "size");
    }
}

/*
 *
 */
int64_t
dvr_vfs_update_filename(const char *filename, htsmsg_t *fdata)
{
  dvr_vfs_t *vfs;
  struct stat st;
  tvh_fsid_t fsid;
  int64_t size;

  if (filename == NULL || fdata == NULL)
    return -1;
  vfs = dvr_vfs_find1(NULL, fdata);
  if (vfs) {
    size = htsmsg_get_s64_or_default(fdata, "size", 0);
    vfs->used_size = size <= vfs->used_size ? vfs->used_size - size : 0;
    if (!dvr_vfs_recording_stat(filename, fdata, &st, &fsid) &&
        tvh_vfs_fsid_match(&vfs->fsid, &fsid) && st.st_size >= 0) {
      htsmsg_set_s64(fdata, "size", st.st_size);
      vfs->used_size += st.st_size;
      return st.st_size;
    }
  }
  htsmsg_delete_field(fdata, "fsid");
  htsmsg_delete_field(fdata, "fsid0");
  htsmsg_delete_field(fdata, "size");
  return -1;
}

/**
 * Cleanup old recordings for this config until the dvr_cleanup_threshold is reached
 * Only "Keep until space needed" recordings are deleted, starting with the oldest one
 * Return -1 on failure, -2 if disk stats unstable (no action taken), otherwise number of bytes cleaned
 */
static int64_t
dvr_disk_space_cleanup(dvr_config_t *cfg, int include_active, const char *storage)
{
  dvr_entry_t *de, *oldest;
  time_t stoptime;
  int64_t requiredBytes, maximalBytes, availBytes, usedBytes, diskBytes;
  int64_t clearedBytes = 0, fileSize;
  struct statvfs diskdata;
  struct tm tm;
  int loops = 0;
  char tbuf[64];
  const char *configName;
  dvr_vfs_t *dvfs;
  tvh_fsid_t fsid, fsid2;

  if (!cfg || !cfg->dvr_enabled)
    return -1;

  if (tvh_vfs_fsid_build(storage, &diskdata, &fsid))
    return -1;

  /* G3BD-P46 destination-aware cleanup */
  dvfs = dvr_vfs_find(NULL, &fsid);
  if (!dvfs)
    return -1;

  /* When deleting a file from the disk, the system needs some time to actually do this */
  /* If calling this function too soon after the previous call, statvfs might be wrong/not updated yet */
  /* So return a "disk stats unreliable" status */
  if (dvr_disk_space_config_lastdelete + sec2mono(10) > mclk()) {
    tvhtrace(LS_DVR,"disk space cleanup called <10s after last call - ignoring");
    return -2;
  }

  availBytes    = diskdata.f_frsize * (int64_t)diskdata.f_bavail;
  requiredBytes = MIB(cfg->dvr_cleanup_threshold_free);
  diskBytes     = diskdata.f_frsize * (int64_t)diskdata.f_blocks;
  usedBytes     = dvfs->used_size;
  maximalBytes  = MIB(cfg->dvr_cleanup_threshold_used);
  configName    = cfg != dvr_config_find_by_name(NULL) ? cfg->dvr_config_name : "Default profile";

  if (diskBytes < requiredBytes) {
    tvhwarn(LS_DVR,"disk space cleanup for config \"%s\", required free space \"%"PRId64" MiB\" is smaller than the total disk size!",
            configName, TOMIB(requiredBytes));
    if (maximalBytes >= usedBytes)
      return -1;
  }

  tvhtrace(LS_DVR, "disk space cleanup for config \"%s\", required/current free space \"%"PRId64"/%"PRId64" MiB\", required/current used space \"%"PRId64"/%"PRId64" MiB\"",
           configName, TOMIB(requiredBytes), TOMIB(availBytes), TOMIB(maximalBytes), TOMIB(usedBytes));

  while (availBytes < requiredBytes || ((maximalBytes < usedBytes) && cfg->dvr_cleanup_threshold_used)) {
    oldest = NULL;
    stoptime = gclk();

    LIST_FOREACH(de, &dvrentries, de_global_link) {
      if (de->de_sched_state != DVR_COMPLETED &&
          de->de_sched_state != DVR_MISSED_TIME)
        continue;

      if (dvr_entry_get_stop_time(de) > stoptime)
        continue;

      if (dvr_entry_get_removal_days(de) != DVR_REM_SPACE) // only remove the allowed ones
        continue;

      if (dvr_get_filename(de) == NULL || dvr_get_filesize(de, DVR_FILESIZE_TOTAL) <= 0)
        continue;

      if (tvh_vfs_fsid_build(dvr_get_filename(de), NULL, &fsid2))
        continue;

      /* Checking for the same config is useless as it's storage path might be changed meanwhile */
      /* Check for the same file system instead */
      if (tvh_vfs_fsid_match(&fsid, &fsid2) == 0)
        continue;

      oldest = de; // the oldest one until now
      stoptime = dvr_entry_get_stop_time(de);
    }

    if (oldest) {
      fileSize = dvr_get_filesize(oldest, DVR_FILESIZE_TOTAL);
      availBytes += fileSize;
      clearedBytes += fileSize;
      usedBytes -= fileSize;

      localtime_r(&stoptime, &tm);
      if (strftime(tbuf, sizeof(tbuf), "%F %T", &tm) <= 0)
        *tbuf = 0;
      tvhinfo(LS_DVR,"Delete \"until space needed\" recording \"%s\" with stop time \"%s\" and file size \"%"PRId64" MB\"",
              lang_str_get(oldest->de_title, NULL), tbuf, TOMIB(fileSize));

      dvr_disk_space_config_lastdelete = mclk();
      dvr_entry_cancel_remove(oldest, 0); /* Remove stored files and mark as "removed" */
    } else {
      /* Stop active recordings if cleanup is not possible */
      if (loops == 0 && include_active) {
        tvhwarn(LS_DVR, "No \"until space needed\" recordings found for config \"%s\", aborting active recordings now!", configName);
        LIST_FOREACH(de, &dvrentries, de_global_link) {
          if (de->de_sched_state != DVR_RECORDING || !de->de_config || de->de_config != cfg)
            continue;

        /* G3BD-P43 filesystem isolation */
        {
          const char *recfile = dvr_get_filename(de);
          tvh_fsid_t recfsid;

          if (!recfile ||
              tvh_vfs_fsid_build(recfile, NULL, &recfsid) ||
              !tvh_vfs_fsid_match(&fsid, &recfsid))
            continue;
        }
          dvr_stop_recording(de, SM_CODE_NO_SPACE, 1, 0);
        }
      }
      goto finish;
    }

    loops++;
    if (loops >= 10) {
      tvhwarn(LS_DVR, "Not able to clear the required disk space after deleting %i \"until space needed\" recordings...", loops);
      goto finish;
    }
  }

finish:
  tvhtrace(LS_DVR, "disk space cleanup for config \"%s\", cleared \"%"PRId64" MB\" of disk space, new free disk space \"%"PRId64" MiB\", new used disk space \"%"PRId64" MiB\"",
           configName, TOMIB(clearedBytes), TOMIB(availBytes), TOMIB(usedBytes));

  return clearedBytes;
}

/**
 * Check for each dvr config if the free disk size is below the dvr_cleanup_threshold
 * If so and we are using the dvr config ATM (active recording), we start the cleanup procedure
 */
static void
dvr_disk_space_check()
{
  dvr_config_t *cfg;
  dvr_entry_t *de;
  struct statvfs diskdata;
  int64_t requiredBytes, maximalBytes, availBytes, usedBytes;
  int idx = 0, cleanupDone = 0;
  dvr_vfs_t *dvfs;
  tvh_fsid_t fsid;

  tvh_mutex_lock(&global_lock);


  /*
   * G3BD-P152D37: read-only per-recording USB monitoring.
   *
   * Do not select a new USB by free space or alphabetical order.
   * Check the actual recording mount and its persisted token.
   * Never delete files or change the DVR storage configuration.
   */
  {
    LIST_FOREACH(de, &dvrentries, de_global_link) {
      const char *recfile, *slash, *expected_token;
      htsmsg_field_t *last;
      htsmsg_t *file_map;
      char usb_root[4096], actual_token[33];
      size_t rootlen;
      unsigned long detected_id = 0;
      struct statvfs usb_stat;
      tvh_fsid_t usb_fsid, rec_fsid;
      int rootfd, verified;
      int64_t available, required;

      if (de->de_sched_state != DVR_RECORDING ||
          !de->de_config || !de->de_config->dvr_enabled)
        continue;

      recfile = dvr_get_filename(de);
      if (!recfile || strncmp(recfile, "/var/media/", 11))
        continue;

      if (!de->de_files)
        continue;

      last = htsmsg_field_last(de->de_files);
      file_map = last ? htsmsg_field_get_map(last) : NULL;
      expected_token = file_map ?
          htsmsg_get_str(file_map, "g3bd_usb_volume_id") : NULL;

      /* Never treat an unmarked recording as a managed USB file. */
      if (!expected_token || strlen(expected_token) != 32)
        continue;

      slash = strchr(recfile + 11, '/');
      if (!slash)
        continue;

      rootlen = (size_t)(slash - recfile);
      if (rootlen >= sizeof(usb_root))
        continue;

      memcpy(usb_root, recfile, rootlen);
      usb_root[rootlen] = '\0';

      if (dvr_usb_storage_check_mount_identity(
              usb_root, &detected_id) != 1) {
        tvhwarn(LS_DVR,
                "G3BD USB monitoring: original USB mount unavailable: %s",
                recfile);
        continue;
      }

      rootfd = dvr_usb_secure_open_root(usb_root);
      if (rootfd < 0) {
        tvhwarn(LS_DVR,
                "G3BD USB monitoring: cannot open USB root: %s",
                recfile);
        continue;
      }

      verified =
          dvr_usb_secure_root_matches_id(rootfd, detected_id) &&
          dvr_usb_secure_root_is_current(rootfd, usb_root) &&
          dvr_usb_secure_volume_token_read(
              rootfd, actual_token) == 0 &&
          strcmp(actual_token, expected_token) == 0;

      close(rootfd);

      if (!verified) {
        tvhwarn(LS_DVR,
                "G3BD USB monitoring: volume identity mismatch: %s",
                recfile);
        continue;
      }

      if (tvh_vfs_fsid_build(usb_root, &usb_stat, &usb_fsid) ||
          tvh_vfs_fsid_build(recfile, NULL, &rec_fsid) ||
          !tvh_vfs_fsid_match(&usb_fsid, &rec_fsid)) {
        tvhwarn(LS_DVR,
                "G3BD USB monitoring: filesystem mismatch: %s",
                recfile);
        continue;
      }

      available = (int64_t)usb_stat.f_frsize *
                  (int64_t)usb_stat.f_bavail;
      required = MIB(
          de->de_config->dvr_cleanup_threshold_free);

      if (available < required)
        tvhwarn(LS_DVR,
                "G3BD USB LOW SPACE: available=%"PRId64
                " MiB required=%"PRId64" MiB",
                TOMIB(available), TOMIB(required));
      else
        tvhtrace(LS_DVR,
                 "G3BD USB space OK: available=%"PRId64
                 " MiB required=%"PRId64" MiB",
                 TOMIB(available), TOMIB(required));
    }
  }

  dvr_disk_space_config_idx++;
  if (dvr_disk_space_config_idx > dvr_disk_space_config_size)
    dvr_disk_space_config_idx = 1;

  LIST_FOREACH(cfg, &dvrconfigs, config_link) {
    idx++;

    if (!cfg->dvr_enabled)
      continue;
    if (cleanupDone)
      continue;
    if (idx < dvr_disk_space_config_idx)
      continue;
    if (tvh_vfs_fsid_build(cfg->dvr_storage, &diskdata, &fsid))
      continue;

    dvfs = dvr_vfs_find(NULL, &fsid);
    if (!dvfs) {
      tvhwarn(LS_DVR, "G3BD VFS filesystem entry unavailable");
      continue;
    }

    availBytes = diskdata.f_frsize * (int64_t)diskdata.f_bavail;
    usedBytes = dvfs->used_size;
    requiredBytes = MIB(cfg->dvr_cleanup_threshold_free);
    maximalBytes = MIB(cfg->dvr_cleanup_threshold_used);

    if (availBytes < requiredBytes || ((maximalBytes < usedBytes) && cfg->dvr_cleanup_threshold_used)) {
      LIST_FOREACH(de, &dvrentries, de_global_link) {

        /* only start cleanup if we are actually writing files right now */
        if (de->de_sched_state != DVR_RECORDING || !de->de_config || de->de_config != cfg)
          continue;

        /* G3BD-P43 filesystem isolation */
        {
          const char *recfile = dvr_get_filename(de);
          tvh_fsid_t recfsid;

          if (!recfile ||
              tvh_vfs_fsid_build(recfile, NULL, &recfsid) ||
              !tvh_vfs_fsid_match(&fsid, &recfsid))
            continue;
        }

        if (availBytes < requiredBytes) {
          tvhwarn(LS_DVR,"running out of free disk space for dvr config \"%s\", required free space \"%"PRId64" MiB\", current free space \"%"PRId64" MiB\"",
                  cfg != dvr_config_find_by_name(NULL) ? cfg->dvr_config_name : "Default profile",
                  TOMIB(requiredBytes), TOMIB(availBytes));
        } else {
          tvhwarn(LS_DVR,"running out of used disk space for dvr config \"%s\", required used space \"%"PRId64" MiB\", current used space \"%"PRId64" MiB\"",
                  cfg != dvr_config_find_by_name(NULL) ? cfg->dvr_config_name : "Default profile",
                  TOMIB(maximalBytes), TOMIB(usedBytes));
        }

        /* only cleanup one directory at the time as the system needs time to delete the actual files */
        dvr_disk_space_cleanup(de->de_config, 1, cfg->dvr_storage);
        cleanupDone = 1;
        dvr_disk_space_config_idx = idx;
        break;
      }
      if (!cleanupDone)
        goto checking;
    } else {
checking:
      tvhtrace(LS_DVR, "checking free and used disk space for config \"%s\" : OK",
             cfg != dvr_config_find_by_name(NULL) ? cfg->dvr_config_name : "Default profile");
    }
  }

  if (!cleanupDone)
    dvr_disk_space_config_idx = 0;

  dvr_disk_space_config_size = idx;

  tvh_mutex_unlock(&global_lock);
}

/**
 *
 */
/* Report the destination eligible for the next recording under the
 * default DVR profile, not the sum of all mounted filesystems.
 * Never create a volume token or invoke recording cleanup here.
 * Hold global_lock while selecting and reading DVR accounting. */
static int
dvr_get_usb_disk_space(dvr_config_t *cfg, struct statvfs *diskdata,
                       tvh_fsid_t *fsid)
{
  char path[PATH_MAX];
  unsigned long expected = 0, current = 0;
  struct statvfs pinned;
  int fd, ok = 0;
  dvr_vfs_t *dvfs;

  lock_assert(&global_lock);
  if (!cfg || !cfg->dvr_enabled ||
      dvr_usb_storage_detect_identity(path, sizeof(path), &expected) != 1 ||
      !dvr_vfs_rec_start_check_path(cfg, path))
    return -1;

  fd = dvr_usb_secure_open_root(path);
  if (fd < 0)
    return -1;
  if (dvr_usb_secure_root_matches_id(fd, expected) &&
      dvr_usb_secure_root_is_current(fd, path) &&
      !fstatvfs(fd, &pinned) &&
      !(pinned.f_flag & ST_RDONLY) &&
      (uint64_t)pinned.f_bavail * pinned.f_frsize >= 1024ULL * 1024 * 1024 &&
      (int64_t)pinned.f_bavail * pinned.f_frsize >= MIB(cfg->dvr_cleanup_threshold_free) &&
      !tvh_vfs_fsid_build(path, diskdata, fsid) &&
      tvh_fsid(diskdata->f_fsid) == tvh_fsid(pinned.f_fsid) &&
      dvr_usb_storage_check_mount_identity(path, &current) == 1 &&
      expected == current &&
      dvr_usb_secure_root_is_current(fd, path)) {
    /* Re-evaluate the accounting threshold against the verified volume,
     * not the path observed before opening it. */
    dvfs = dvr_vfs_find(NULL, fsid);
    if (!cfg->dvr_cleanup_threshold_used ||
        (dvfs && dvfs->used_size <= MIB(cfg->dvr_cleanup_threshold_used))) {
      *diskdata = pinned;
      ok = 1;
    }
  }
  close(fd);
  return ok ? 0 : -1;
}

static void
dvr_get_disk_space_update(int locked)
{
  struct statvfs diskdata;
  dvr_config_t *cfg;
  dvr_vfs_t *dvfs;
  tvh_fsid_t fsid;
  int64_t bfree = 0, btotal = 0, bused = 0;

  if (!locked)
    tvh_mutex_lock(&global_lock);

  cfg = dvr_config_find_by_name_default(NULL);
  if (cfg &&
      (!dvr_get_usb_disk_space(cfg, &diskdata, &fsid) ||
       (cfg->dvr_storage && cfg->dvr_storage[0] &&
        !tvh_vfs_fsid_build(cfg->dvr_storage, &diskdata, &fsid)))) {
    dvfs = dvr_vfs_find(NULL, &fsid);
    bfree = diskdata.f_frsize * (int64_t)diskdata.f_bavail;
    btotal = diskdata.f_frsize * (int64_t)diskdata.f_blocks;
    bused = dvfs ? dvfs->used_size : 0;
  }

  /* Publish all three values together. Invalidate an unavailable path
   * instead of retaining statistics from an earlier mounted volume. */
  tvh_mutex_lock(&dvr_disk_space_mutex);
  dvr_bfree = bfree;
  dvr_btotal = btotal;
  dvr_bused = bused;
  tvh_mutex_unlock(&dvr_disk_space_mutex);

  if (!locked)
    tvh_mutex_unlock(&global_lock);
}

static void
dvr_vfs_recover_usb_entries(void)
{
  dvr_entry_t *de;
  htsmsg_field_t *field;
  htsmsg_t *m;
  const char *filename, *token;
  struct stat st;
  tvh_fsid_t fsid, oldfsid;
  dvr_vfs_t *oldvfs, *newvfs;
  int64_t oldsize, stored_fsid;
  const char *oldfsid0;
  int oldfsid_valid;
  int changed, recovered = 0;

  lock_assert(&global_lock);
  LIST_FOREACH(de, &dvrentries, de_global_link) {
    if (de->de_sched_state != DVR_COMPLETED || !de->de_files)
      continue;
    changed = 0;
    HTSMSG_FOREACH(field, de->de_files) {
      m = htsmsg_field_get_map(field);
      if (!m)
        continue;
      filename = htsmsg_get_str(m, "filename");
      token = htsmsg_get_str(m, "g3bd_usb_volume_id");
      if (!filename || !token || strncmp(filename, "/var/media/", 11))
        continue;
      if (dvr_vfs_recording_stat(filename, m, &st, &fsid))
        continue;

      oldfsid_valid = 0;
      if (!htsmsg_get_s64(m, "fsid", &stored_fsid)) {
        oldfsid.fsid = stored_fsid;
        oldfsid.id[0] = '\0';
        oldfsid_valid = 1;
      } else if ((oldfsid0 = htsmsg_get_str(m, "fsid0")) != NULL) {
        oldfsid.fsid = 0;
        strlcpy(oldfsid.id, oldfsid0, sizeof(oldfsid.id));
        oldfsid_valid = 1;
      }
      if (oldfsid_valid &&
          tvh_vfs_fsid_match(&oldfsid, &fsid) &&
          htsmsg_get_s64_or_default(m, "size", -1) == st.st_size)
        continue;

      oldvfs = dvr_vfs_find1(NULL, m);
      oldsize = htsmsg_get_s64_or_default(m, "size", 0);
      if (oldvfs)
        oldvfs->used_size = oldsize <= oldvfs->used_size ?
                            oldvfs->used_size - oldsize : 0;
      newvfs = dvr_vfs_find(NULL, &fsid);
      if (fsid.fsid) {
        htsmsg_delete_field(m, "fsid0");
        htsmsg_set_s64(m, "fsid", fsid.fsid);
      } else {
        htsmsg_delete_field(m, "fsid");
        htsmsg_set_str(m, "fsid0", fsid.id);
      }
      htsmsg_set_s64(m, "size", st.st_size);
      if (newvfs)
        newvfs->used_size += st.st_size;
      changed = 1;
    }
    if (changed) {
      /* Refresh availability without rescheduling the recording. */
      idnode_notify_changed(&de->de_id);
      htsp_dvr_entry_update(de);
      recovered++;
    }
  }
  if (recovered)
    tvhinfo(LS_DVR, "Restored metadata for %d DVR entries after a USB mount change",
            recovered);
}

static void
dvr_get_disk_space_tcb(void *opaque, int dearmed)
{
  if (!dearmed) {
    htsmsg_t *m = htsmsg_create_map();

    dvr_get_disk_space_update(0);
    if (dvr_mountinfo_changed()) {
      tvh_mutex_lock(&global_lock);
      dvr_vfs_recover_usb_entries();
      tvh_mutex_unlock(&global_lock);
    }
    tvh_mutex_lock(&dvr_disk_space_mutex);
    htsmsg_add_s64(m, "freediskspace", dvr_bfree);
    htsmsg_add_s64(m, "useddiskspace", dvr_bused);
    htsmsg_add_s64(m, "totaldiskspace", dvr_btotal);
    tvh_mutex_unlock(&dvr_disk_space_mutex);
    notify_by_msg("diskspaceUpdate", m, 0, 0);

    /* Preserve the existing cleanup policy, independent of reporting. */
    dvr_disk_space_check();
  }
}

static void
dvr_get_disk_space_cb(void *aux)
{
  lock_assert(&global_lock);
  tasklet_arm(&dvr_disk_space_tasklet, dvr_get_disk_space_tcb, NULL);
  mtimer_arm_rel(&dvr_disk_space_timer, dvr_get_disk_space_cb, NULL, sec2mono(15));
}

/**
 * Check the available disk space for a new recording.
 * If '0' (= error or below configured minimum), a new recording should not be started.
 */

/*
 * G3BD: Check space on a selected recording destination.
 *
 * Non-destructive: never invokes automatic cleanup.
 * The original DVR check remains unchanged.
 */
int
dvr_vfs_rec_start_check_path(dvr_config_t *cfg, const char *path)
{
  struct statvfs diskdata;
  dvr_vfs_t *dvfs;
  tvh_fsid_t fsid;
  int64_t availBytes, requiredBytes, usedBytes, maximalBytes;

  lock_assert(&global_lock);

  if (!cfg || !cfg->dvr_enabled || !path || !path[0])
    return 0;

  if (tvh_vfs_fsid_build(path, &diskdata, &fsid))
    return 0;

  availBytes = diskdata.f_frsize * (int64_t)diskdata.f_bavail;
  requiredBytes = MIB(cfg->dvr_cleanup_threshold_free);

  if (availBytes < requiredBytes)
    return 0;

  if (cfg->dvr_cleanup_threshold_used) {
    dvfs = dvr_vfs_find(NULL, &fsid);
    if (!dvfs)
      return 0;

    usedBytes = dvfs->used_size;
    maximalBytes = MIB(cfg->dvr_cleanup_threshold_used);

    if (usedBytes > maximalBytes)
      return 0;
  }

  return 1;
}

int
dvr_vfs_rec_start_check(dvr_config_t *cfg)
{
  struct statvfs diskdata;
  dvr_vfs_t *dvfs;
  tvh_fsid_t fsid;
  int64_t availBytes, requiredBytes, usedBytes, maximalBytes, cleanedBytes;

  lock_assert(&global_lock);
  if (!cfg || !cfg->dvr_enabled)
    return 0;
  if (tvh_vfs_fsid_build(cfg->dvr_storage, &diskdata, &fsid))
    return 0;

  availBytes    = diskdata.f_frsize * (int64_t)diskdata.f_bavail;
  requiredBytes = MIB(cfg->dvr_cleanup_threshold_free);
  maximalBytes  = MIB(cfg->dvr_cleanup_threshold_used);
  dvfs          = dvr_vfs_find(NULL, &fsid);
  usedBytes     = dvfs->used_size;

  if (availBytes < requiredBytes || ((maximalBytes < usedBytes) && cfg->dvr_cleanup_threshold_used)) {
    /* Not enough space to start recording, check if cleanup helps */
    cleanedBytes = dvr_disk_space_cleanup(cfg, 0, cfg->dvr_storage);
    if (cleanedBytes == -1)
      return 0;
    else if (cleanedBytes == -2)    // Disk stats may be unreliable, continue anyway
      return 1;
    availBytes += cleanedBytes;
    usedBytes -= cleanedBytes;
    if (availBytes < requiredBytes || ((maximalBytes < usedBytes) && cfg->dvr_cleanup_threshold_used))
      return 0;
  }
  return 1;
}

/**
 *
 */
void
dvr_disk_space_boot(void)
{
  LIST_INIT(&dvrvfs_list);
}

/**
 *
 */
void
dvr_disk_space_init(void)
{
  tvh_mutex_init(&dvr_disk_space_mutex, NULL);
  dvr_get_disk_space_update(1);
  mtimer_arm_rel(&dvr_disk_space_timer, dvr_get_disk_space_cb, NULL, sec2mono(5));
}

/**
 *
 */
void
dvr_disk_space_done(void)
{
  dvr_vfs_t *vfs;

  tasklet_disarm(&dvr_disk_space_tasklet);
  tvh_mutex_lock(&global_lock);
  mtimer_disarm(&dvr_disk_space_timer);
  while ((vfs = LIST_FIRST(&dvrvfs_list)) != NULL) {
    LIST_REMOVE(vfs, link);
    free(vfs);
  }
  tvh_mutex_unlock(&global_lock);
}

/**
 *
 */
int
dvr_get_disk_space(int64_t *bfree, int64_t *bused, int64_t *btotal)
{
  int res = 0;

  tvh_mutex_lock(&dvr_disk_space_mutex);
  if (dvr_btotal > 0) {
    *bfree = dvr_bfree;
    *bused = dvr_bused;
    *btotal = dvr_btotal;
  } else {
    res = -EINVAL;
  }
  tvh_mutex_unlock(&dvr_disk_space_mutex);
  return res;
}

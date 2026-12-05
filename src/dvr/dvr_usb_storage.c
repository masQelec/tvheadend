#include "dvr_usb_storage.h"

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <limits.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <unistd.h>

/* P08 lab prototype: no file creation, no writes. Linux/CoreELEC only. */
static int decode_mount(const char *src, char *out, size_t len) {
  size_t i = 0;
  while (*src) {
    unsigned int o;
    if (*src == '\\' && src[1] >= '0' && src[1] <= '7' &&
        src[2] >= '0' && src[2] <= '7' && src[3] >= '0' && src[3] <= '7') {
      o = ((unsigned)(src[1]-'0') << 6) | ((unsigned)(src[2]-'0') << 3) | (unsigned)(src[3]-'0');
      src += 4;
    } else {
      o = (unsigned char)*src++;
    }
    if (o == 0 || i + 1 >= len) return -1;
    out[i++] = (char)o;
  }
  out[i] = 0;
  return 0;
}

static int is_usb_device(unsigned maj, unsigned min, const char *sys_root) {
  char linkname[PATH_MAX], resolved[PATH_MAX];
  if (snprintf(linkname, sizeof linkname, "%s/dev/block/%u:%u", sys_root, maj, min) >= (int)sizeof linkname) return 0;
  if (!realpath(linkname, resolved)) return 0;
  /* Linux sysfs USB topology contains a /usbN/ component. */
  for (const char *p = resolved; (p = strstr(p, "/usb")) != NULL; p += 4) {
    const char *q = p + 4;
    if (*q >= '0' && *q <= '9') {
      while (*q >= '0' && *q <= '9') q++;
      if (*q == '/') return 1;
    }
  }
  return 0;
}

static int probe(const char *mountinfo, const char *sys_root, const char *media_root, uint64_t min_free, char *selected, size_t sz, unsigned long *selected_id,
                 const char *required_path) {
  FILE *fp = fopen(mountinfo, "r");
  char *line = NULL;
  size_t cap = 0;
  int found = 0;
  if (!fp) return -1;
  if (!selected_id) {
    fclose(fp);
    return -1;
  }
  selected[0] = 0;
  *selected_id = 0;
  while (getline(&line, &cap, fp) >= 0) {
    char *copy = strdup(line), *save = NULL, *tok, *dev, *mnt;
    unsigned maj, min;
    char mount[PATH_MAX];
    struct stat st;
    struct statvfs sv;
    int n = 0;
    unsigned long candidate_id = 0;
    char *endptr = NULL;
    if (!copy) break;
    dev = NULL; mnt = NULL;
    for (tok = strtok_r(copy, " ", &save); tok; tok = strtok_r(NULL, " ", &save), n++) {
      if (n == 0) {
        errno = 0;
        candidate_id = strtoul(tok, &endptr, 10);
        if (errno || !tok[0] || !endptr || *endptr ||
            candidate_id == 0)
          candidate_id = 0;
      }
      if (n == 2) dev = tok;
      if (n == 4) { mnt = tok; break; }
    }
    if (!candidate_id || !dev || !mnt || sscanf(dev, "%u:%u", &maj, &min) != 2 ||
        decode_mount(mnt, mount, sizeof mount) != 0) { free(copy); continue; }
    size_t prefix = strlen(media_root);
    if (required_path && strcmp(mount, required_path)) {
      free(copy);
      continue;
    }
    if (strncmp(mount, media_root, prefix) != 0 || mount[prefix] != '/' || !mount[prefix+1] ||
        strchr(mount + prefix + 1, '/') != NULL || !is_usb_device(maj, min, sys_root) ||
        lstat(mount, &st) != 0 || !S_ISDIR(st.st_mode) ||
        statvfs(mount, &sv) != 0 ||
        (!required_path &&
         ((sv.f_flag & ST_RDONLY) ||
          (uint64_t)sv.f_bavail * sv.f_frsize < min_free ||
          access(mount, W_OK | X_OK) != 0))) {
      free(copy); continue;
    }
    if (strlen(mount) + 1 <= sz && (!found || strcmp(mount, selected) < 0)) {
      strcpy(selected, mount);
      *selected_id = candidate_id;
      found = 1;
    }
    free(copy);
  }
  free(line);
  fclose(fp);
  return found;
}


int
dvr_usb_storage_detect_identity(char *path, size_t size,
                                unsigned long *mount_id)
{
  if (!path || size == 0 || !mount_id)
    return -1;

  return probe("/proc/self/mountinfo",
               "/sys",
               "/var/media",
               1024ULL * 1024 * 1024,
               path,
               size,
               mount_id,
               NULL);
}

int
dvr_usb_storage_detect(char *path, size_t size)
{
  unsigned long mount_id = 0;
  return dvr_usb_storage_detect_identity(path, size, &mount_id);
}

/* Read-only verification of a particular USB mount.
 * No minimum-free-space policy is applied during monitoring.
 */
int
dvr_usb_storage_check_mount_identity(
    const char *mountpoint, unsigned long *mount_id)
{
  char selected[PATH_MAX];
  int found;

  if (!mountpoint || !mount_id) {
    errno = EINVAL;
    return -1;
  }

  *mount_id = 0;
  found = probe("/proc/self/mountinfo",
                "/sys",
                "/var/media",
                0,
                selected,
                sizeof(selected),
                mount_id,
                mountpoint);

  return found == 1 && strcmp(selected, mountpoint) == 0;
}

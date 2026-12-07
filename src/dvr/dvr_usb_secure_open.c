#define _GNU_SOURCE
#include "dvr_usb_secure_open.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

/* G3BD-P134: verify every traversed descriptor remains on the pinned mount. */
static int dvr_usb_fd_mount_id(int fd, unsigned long *id);

static int
dvr_usb_fd_same_mount(int fd, unsigned long id)
{
  unsigned long actual;
  if (dvr_usb_fd_mount_id(fd, &actual)) return 0;
  return actual == id;
}

/*
 * G3BD-P62: create a recording below an already verified
 * directory FD. Never traverse symlinks or parent components.
 */
int
dvr_usb_secure_open_at(int rootfd, const char *relative,
                       mode_t dir_mode, mode_t file_mode)
{
  char *copy, *part, *next, *save = NULL;
  int dirfd, childfd, result = -1, err;
  struct stat st;
  unsigned long root_mount_id;
  size_t len;

  if (rootfd < 0 || !relative || !relative[0] ||
      relative[0] == '/') {
    errno = EINVAL;
    return -1;
  }

  len = strlen(relative);
  if (len >= PATH_MAX || relative[len - 1] == '/' ||
      strstr(relative, "//")) {
    errno = EINVAL;
    return -1;
  }

  if (dvr_usb_fd_mount_id(rootfd, &root_mount_id))
    return -1;

  copy = strdup(relative);
  if (!copy)
    return -1;

  dirfd = openat(rootfd, ".", O_RDONLY | O_DIRECTORY |
                 O_CLOEXEC | O_NOFOLLOW);
  if (dirfd < 0)
    goto finish;
  if (!dvr_usb_fd_same_mount(dirfd, root_mount_id)) {
    errno = EXDEV;
    goto close_dir;
  }

  part = strtok_r(copy, "/", &save);
  while (part) {
    next = strtok_r(NULL, "/", &save);

    if (!strcmp(part, ".") || !strcmp(part, "..")) {
      errno = EINVAL;
      goto close_dir;
    }

    if (!next) {
      result = openat(dirfd, part,
                      O_WRONLY | O_CREAT | O_EXCL |
                      O_CLOEXEC | O_NOFOLLOW,
                      file_mode);

      if (result >= 0) {
        if (!dvr_usb_fd_same_mount(result, root_mount_id)) {
          /* Never adopt a file on a different mount. No unsafe path unlink. */
          close(result);
          result = -1;
          errno = EXDEV;
        } else if (fstat(result, &st) || !S_ISREG(st.st_mode)) {
          err = errno ? errno : EINVAL;
          close(result);
          result = -1;
          errno = err;
        }
      }
      break;
    }

    if (mkdirat(dirfd, part, dir_mode) && errno != EEXIST)
      goto close_dir;

    childfd = openat(dirfd, part,
                     O_RDONLY | O_DIRECTORY |
                     O_CLOEXEC | O_NOFOLLOW);
    if (childfd < 0)
      goto close_dir;
    if (!dvr_usb_fd_same_mount(childfd, root_mount_id)) {
      close(childfd);
      errno = EXDEV;
      goto close_dir;
    }

    close(dirfd);
    dirfd = childfd;
    part = next;
  }

close_dir:
  err = errno;
  close(dirfd);
  errno = err;

finish:
  err = errno;
  free(copy);
  errno = err;
  return result;
}

int
dvr_usb_secure_ensure_directory_at(int rootfd, const char *relative,
                                   mode_t dir_mode)
{
  char *copy, *part, *save = NULL;
  int dirfd, childfd, rc = -1, saved_errno;
  unsigned long mount_id;
  struct statvfs sv;
  size_t len;
  const char *component, *end;

  if (rootfd < 0 || !relative || relative[0] == '/') {
    errno = EINVAL;
    return -1;
  }
  len = strlen(relative);
  if (len >= PATH_MAX || (len && relative[len - 1] == '/') ||
      strstr(relative, "//")) {
    errno = EINVAL;
    return -1;
  }
  for (component = relative; *component; component = end + 1) {
    end = strchr(component, '/');
    if (!end) end = component + strlen(component);
    if ((end - component == 1 && component[0] == '.') ||
        (end - component == 2 && component[0] == '.' &&
         component[1] == '.')) {
      errno = EINVAL;
      return -1;
    }
    if (!*end) break;
  }
  if (dvr_usb_fd_mount_id(rootfd, &mount_id))
    return -1;
  copy = strdup(relative);
  if (!copy) return -1;
  dirfd = openat(rootfd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
  if (dirfd < 0) goto done;
  if (!dvr_usb_fd_same_mount(dirfd, mount_id)) {
    errno = EXDEV;
    goto close_dir;
  }
  for (part = strtok_r(copy, "/", &save); part;
       part = strtok_r(NULL, "/", &save)) {
    if (mkdirat(dirfd, part, dir_mode) && errno != EEXIST)
      goto close_dir;
    childfd = openat(dirfd, part, O_RDONLY | O_DIRECTORY |
                     O_CLOEXEC | O_NOFOLLOW);
    if (childfd < 0) goto close_dir;
    if (!dvr_usb_fd_same_mount(childfd, mount_id)) {
      close(childfd);
      errno = EXDEV;
      goto close_dir;
    }
    close(dirfd);
    dirfd = childfd;
  }
  if (fstatvfs(dirfd, &sv))
    goto close_dir;
  if (sv.f_flag & ST_RDONLY) {
    errno = EROFS;
    goto close_dir;
  }
  if (faccessat(dirfd, ".", W_OK | X_OK, AT_EACCESS))
    goto close_dir;
  rc = 0;
close_dir:
  saved_errno = errno;
  close(dirfd);
  errno = saved_errno;
done:
  saved_errno = errno;
  free(copy);
  errno = saved_errno;
  return rc;
}


/*
 * G3BD-P66: pin a directly mounted filesystem below /var/media.
 *
 * The caller must first validate the candidate with the USB
 * detector. Reject the underlying internal filesystem if
 * the removable mount has disappeared.
 */
int
dvr_usb_secure_open_root(const char *mountpoint)
{
  static const char parent[] = "/var/media";
  const size_t len = sizeof(parent) - 1;
  const char *name;
  struct stat parent_st, root_st;
  int parentfd, rootfd, saved_errno;

  if (!mountpoint ||
      strncmp(mountpoint, parent, len) != 0 ||
      mountpoint[len] != '/' ||
      !mountpoint[len + 1]) {
    errno = EINVAL;
    return -1;
  }

  name = mountpoint + len + 1;

  /* Only direct mountpoints are accepted. */
  if (strchr(name, '/') ||
      !strcmp(name, ".") ||
      !strcmp(name, "..")) {
    errno = EINVAL;
    return -1;
  }

  parentfd = open(parent, O_RDONLY | O_DIRECTORY |
                  O_CLOEXEC | O_NOFOLLOW);
  if (parentfd < 0)
    return -1;

  if (fstat(parentfd, &parent_st) != 0)
    goto fail_parent;

  rootfd = openat(parentfd, name, O_RDONLY | O_DIRECTORY |
                  O_CLOEXEC | O_NOFOLLOW);
  if (rootfd < 0)
    goto fail_parent;

  if (fstat(rootfd, &root_st) != 0)
    goto fail_root;

  if (!S_ISDIR(root_st.st_mode) ||
      root_st.st_dev == parent_st.st_dev) {
    errno = ENODEV;
    goto fail_root;
  }

  close(parentfd);
  return rootfd;

fail_root:
  saved_errno = errno;
  close(rootfd);
  errno = saved_errno;

fail_parent:
  saved_errno = errno;
  close(parentfd);
  errno = saved_errno;
  return -1;
}

/* G3BD-P133: Linux mount ID from fdinfo; st_dev alone is insufficient. */
static int
dvr_usb_fd_mount_id(int fd, unsigned long *id)
{
  char path[80], line[256];
  FILE *fp;
  int rc = -1;

  if (fd < 0 || !id) { errno = EINVAL; return -1; }
  snprintf(path, sizeof(path), "/proc/self/fdinfo/%d", fd);
  fp = fopen(path, "r");
  if (!fp) return -1;
  while (fgets(line, sizeof(line), fp)) {
    unsigned long value;
    if (sscanf(line, "mnt_id: %lu", &value) == 1) {
      *id = value;
      rc = 0;
      break;
    }
  }
  fclose(fp);
  if (rc) errno = ENODEV;
  return rc;
}

int
dvr_usb_secure_root_matches_id(int rootfd,
                                unsigned long expected_id)
{
  unsigned long actual_id;

  if (!expected_id ||
      dvr_usb_fd_mount_id(rootfd, &actual_id))
    return 0;

  return actual_id == expected_id;
}

int
dvr_usb_secure_root_is_current(int rootfd, const char *mountpoint)
{
  int current, rc;
  unsigned long pinned_id, current_id;
  struct stat a, b;

  if (dvr_usb_fd_mount_id(rootfd, &pinned_id)) return 0;
  current = dvr_usb_secure_open_root(mountpoint);
  if (current < 0) return 0;
  rc = !dvr_usb_fd_mount_id(current, &current_id) &&
       !fstat(rootfd, &a) && !fstat(current, &b) &&
       pinned_id == current_id && a.st_dev == b.st_dev &&
       a.st_ino == b.st_ino;
  close(current);
  return rc;
}

/* Walk only directories on the originally pinned filesystem. */
int
dvr_usb_secure_rollback_at(int rootfd, const char *relative, int created_fd)
{
  char *copy, *part, *next, *save = NULL;
  int dirfd = -1, childfd, rc = -1, saved_errno;
  struct stat expected, found, root;
  unsigned long root_mount_id;
  size_t len;

  if (rootfd < 0 || created_fd < 0 || !relative ||
      !relative[0] || relative[0] == '/') {
    errno = EINVAL; return -1;
  }
  len = strlen(relative);
  if (len >= PATH_MAX || relative[len-1] == '/' || strstr(relative,"//") ||
      fstat(created_fd, &expected) || fstat(rootfd, &root) ||
      !S_ISREG(expected.st_mode) || expected.st_dev != root.st_dev) {
    if (errno == 0) errno = EINVAL;
    return -1;
  }
  if (dvr_usb_fd_mount_id(rootfd, &root_mount_id) ||
      !dvr_usb_fd_same_mount(created_fd, root_mount_id)) {
    errno = EXDEV;
    return -1;
  }
  copy = strdup(relative);
  if (!copy) return -1;
  dirfd = openat(rootfd, ".", O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
  if (dirfd < 0) goto done;
  if (!dvr_usb_fd_same_mount(dirfd, root_mount_id)) {
    errno = EXDEV; goto done;
  }
  part = strtok_r(copy, "/", &save);
  while (part) {
    next = strtok_r(NULL, "/", &save);
    if (!strcmp(part,".") || !strcmp(part,"..")) {
      errno = EINVAL; goto done;
    }
    if (!next) {
      if (!fstatat(dirfd, part, &found, AT_SYMLINK_NOFOLLOW) &&
          S_ISREG(found.st_mode) && found.st_dev == expected.st_dev &&
          found.st_ino == expected.st_ino) {
        rc = unlinkat(dirfd, part, 0);
      } else {
        errno = ESTALE;
      }
      break;
    }
    childfd = openat(dirfd, part,
                     O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
    if (childfd < 0) goto done;
    if (fstat(childfd, &found) || found.st_dev != root.st_dev ||
        !dvr_usb_fd_same_mount(childfd, root_mount_id)) {
      saved_errno = errno ? errno : EXDEV;
      close(childfd);
      errno = saved_errno;
      goto done;
    }
    close(dirfd);
    dirfd = childfd;
    part = next;
  }

done:
  saved_errno = errno;
  if (dirfd >= 0) close(dirfd);
  free(copy);
  errno = saved_errno;
  return rc;
}


/* G3BD-P135: persistent per-volume token. This is not the Linux mount ID.
 * Caller must already have verified this is an approved USB mount. The marker
 * is created once, exclusively, and reused across remounts/reboots. */
#define DVR_USB_MARKER ".tvheadend-volume-id"

static int
dvr_usb_token_valid(const char *s)
{
  int i;
  if (s[32] != '\n') return 0;
  for (i = 0; i < 32; i++)
    if (!((s[i] >= '0' && s[i] <= '9') ||
          (s[i] >= 'a' && s[i] <= 'f'))) return 0;
  return 1;
}

static int
dvr_usb_read_exact(int fd, void *buffer, size_t len)
{
  size_t done = 0;
  while (done < len) {
    ssize_t n = read(fd, (char *)buffer + done, len - done);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) { if (n == 0) errno = EIO; return -1; }
    done += (size_t)n;
  }
  return 0;
}

int
dvr_usb_secure_volume_token(int rootfd, char token[33])
{
  int fd, rnd = -1, rc = -1, saved;
  unsigned char bytes[16];
  char data[34], extra;
  struct stat st, root;
  static const char digits[] = "0123456789abcdef";
  int i;
  unsigned long mount_id;

  if (rootfd < 0 || !token) { errno = EINVAL; return -1; }
  if (dvr_usb_fd_mount_id(rootfd, &mount_id) || fstat(rootfd, &root) ||
      !S_ISDIR(root.st_mode)) return -1;

  fd = openat(rootfd, DVR_USB_MARKER,
              O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0 && errno == ENOENT) {
    rnd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (rnd < 0 || dvr_usb_read_exact(rnd, bytes, sizeof(bytes))) goto done;
    close(rnd); rnd = -1;
    for (i = 0; i < 16; i++) {
      data[i * 2] = digits[bytes[i] >> 4];
      data[i * 2 + 1] = digits[bytes[i] & 15];
    }
    data[32] = '\n';
    fd = openat(rootfd, DVR_USB_MARKER,
                O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                0600);
    if (fd >= 0) {
      size_t pos = 0;
      while (pos < 33) {
        ssize_t n = write(fd, data + pos, 33 - pos);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { if (n == 0) errno = EIO; goto done; }
        pos += (size_t)n;
      }
      if (fsync(fd) != 0 || fsync(rootfd) != 0) goto done;
      memcpy(token, data, 32); token[32] = 0;
      rc = 0;
      goto done;
    }
    /* A concurrent writer may have created the marker. */
    if (errno != EEXIST) goto done;
    fd = openat(rootfd, DVR_USB_MARKER,
                O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  }
  if (fd < 0) goto done;
  if (fstat(fd, &st) || !S_ISREG(st.st_mode) ||
      st.st_dev != root.st_dev || st.st_size != 33 ||
      !dvr_usb_fd_same_mount(fd, mount_id)) {
    errno = EINVAL; goto done;
  }
  if (dvr_usb_read_exact(fd, data, 33) ||
      read(fd, &extra, 1) != 0 || !dvr_usb_token_valid(data)) {
    errno = EINVAL; goto done;
  }
  memcpy(token, data, 32); token[32] = 0;
  rc = 0;
done:
  saved = errno;
  if (rnd >= 0) close(rnd);
  if (fd >= 0) close(fd);
  errno = saved;
  return rc;
}


/* G3BD-P137: read-only verification. Never create or rewrite a marker
 * while determining whether an existing recording may be removed. */
int
dvr_usb_secure_volume_token_read(int rootfd, char token[33])
{
  int fd, rc = -1, saved;
  char data[33], extra;
  struct stat root, marker;
  unsigned long mount_id;

  if (rootfd < 0 || !token) { errno = EINVAL; return -1; }
  token[0] = '\0';
  if (dvr_usb_fd_mount_id(rootfd, &mount_id) || fstat(rootfd, &root) ||
      !S_ISDIR(root.st_mode)) return -1;

  fd = openat(rootfd, DVR_USB_MARKER,
              O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0) return -1;

  if (fstat(fd, &marker) || !S_ISREG(marker.st_mode) ||
      marker.st_dev != root.st_dev || marker.st_size != sizeof(data) ||
      !dvr_usb_fd_same_mount(fd, mount_id)) {
    errno = EINVAL;
    goto out;
  }
  if (dvr_usb_read_exact(fd, data, sizeof(data))) goto out;
  {
    ssize_t n;
    do { n = read(fd, &extra, 1); } while (n < 0 && errno == EINTR);
    if (n != 0 || !dvr_usb_token_valid(data)) {
      errno = EINVAL;
      goto out;
    }
  }
  memcpy(token, data, 32);
  token[32] = '\0';
  rc = 0;
out:
  saved = errno;
  close(fd);
  errno = saved;
  return rc;
}


/* G3BD-P138: verify an existing recording without creating, renaming or
 * deleting anything. A caller MUST also verify that rootfd still denotes
 * the currently mounted, approved volume. The returned fd is NOT a safe
 * authorization to unlink a pathname later: path replacement is possible. */
int
dvr_usb_secure_recording_verify_at(int rootfd, const char *relative,
                                   const char *expected_token, int *recording_fd)
{
  char actual_token[33];
  char *copy = NULL, *part, *next, *saveptr = NULL;
  int dirfd = -1, childfd, fd = -1, rc = -1, saved;
  unsigned long mount_id;
  struct stat root, st;
  size_t len;
  int i;

  if (recording_fd) *recording_fd = -1;
  if (rootfd < 0 || !relative || !recording_fd || !expected_token) {
    errno = EINVAL;
    return -1;
  }
  len = strlen(relative);
  if (len == 0 || len >= PATH_MAX || relative[0] == '/' ||
      relative[len - 1] == '/' || strstr(relative, "//")) {
    errno = EINVAL;
    return -1;
  }
  if (strnlen(expected_token, 33) != 32) { errno = EINVAL; return -1; }
  for (i = 0; i < 32; i++) {
    char c = expected_token[i];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
      errno = EINVAL;
      return -1;
    }
  }
  if (expected_token[32]) { errno = EINVAL; return -1; }
  if (dvr_usb_secure_volume_token_read(rootfd, actual_token) != 0 ||
      strcmp(actual_token, expected_token) != 0) {
    errno = ESTALE;
    return -1;
  }
  if (fstat(rootfd, &root) || !S_ISDIR(root.st_mode) ||
      dvr_usb_fd_mount_id(rootfd, &mount_id)) {
    if (!errno) errno = EINVAL;
    return -1;
  }
  copy = strdup(relative);
  if (!copy) return -1;
  dirfd = openat(rootfd, ".", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (dirfd < 0) goto done;
  if (!dvr_usb_fd_same_mount(dirfd, mount_id)) { errno = EXDEV; goto done; }
  part = strtok_r(copy, "/", &saveptr);
  while (part) {
    next = strtok_r(NULL, "/", &saveptr);
    if (!strcmp(part, ".") || !strcmp(part, "..")) {
      errno = EINVAL;
      goto done;
    }
    if (!next) {
      fd = openat(dirfd, part, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
      if (fd < 0) goto done;
      if (fstat(fd, &st) || !S_ISREG(st.st_mode) ||
          st.st_dev != root.st_dev ||
          !dvr_usb_fd_same_mount(fd, mount_id)) {
        errno = EXDEV;
        goto done;
      }
      if (dvr_usb_secure_volume_token_read(rootfd, actual_token) != 0 ||
          strcmp(actual_token, expected_token) != 0) {
        errno = ESTALE;
        goto done;
      }
      *recording_fd = fd;
      fd = -1;
      rc = 0;
      break;
    }
    childfd = openat(dirfd, part, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (childfd < 0) goto done;
    if (!dvr_usb_fd_same_mount(childfd, mount_id)) {
      close(childfd);
      errno = EXDEV;
      goto done;
    }
    close(dirfd);
    dirfd = childfd;
    part = next;
  }
done:
  saved = errno;
  if (fd >= 0) close(fd);
  if (dirfd >= 0) close(dirfd);
  free(copy);
  errno = saved;
  return rc;
}

/* G3BD-P15: a separate entry point for manual deletion of existing files.
 * Retain existing verification and reject stale mounts before and after
 * opening the candidate. Inode checked unlink via pinned directory FDs.
 * The check+unlink pair is not an atomic kernel operation. */
int
dvr_usb_secure_delete_verified_at(int rootfd, const char *relative,
                                  const char *expected_token,
                                  const char *mountpoint)
{
  int fd = -1, rc = -1, saved;
  char actual_token[33];
  if (!mountpoint || !expected_token ||
      !dvr_usb_secure_root_is_current(rootfd, mountpoint)) {
    errno = ESTALE;
    return -1;
  }
  if (dvr_usb_secure_recording_verify_at(rootfd, relative, expected_token,
                                         &fd))
    return -1;
  if (!dvr_usb_secure_root_is_current(rootfd, mountpoint) ||
      dvr_usb_secure_volume_token_read(rootfd, actual_token) ||
      strcmp(actual_token, expected_token)) {
    errno = ESTALE;
    goto out;
  }
  rc = dvr_usb_secure_rollback_at(rootfd, relative, fd);
out:
  saved = errno;
  if (fd >= 0) close(fd);
  errno = saved;
  return rc;
}

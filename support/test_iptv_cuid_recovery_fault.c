#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int rename(const char *old, const char *path)
{
  static unsigned matches;
  static int stage_injected;
  static unsigned channel_matches;
  const char *mode = getenv("IPTV_REPLAY_FAULT");
  int (*next)(const char *, const char *) = dlsym(RTLD_NEXT, "rename");
  if (mode && !strcmp(mode, "stage") && strstr(path, "/.playlist-transition") &&
      !stage_injected++) {
    errno = EIO;
    return -1;
  }
  if (mode && strstr(path, "/bouquet/")) {
    if (!strcmp(mode, "bouquet_eio")) {
      errno = EIO;
      return -1;
    }
    if (!strcmp(mode, "bouquet_kill")) {
      int rc = next(old, path);
      if (!rc) kill(getpid(), SIGKILL);
      return rc;
    }
  }
  if (mode && !strcmp(mode, "tag_eio") && strstr(path, "/channel/tag/")) {
    errno = EIO;
    return -1;
  }
  if (mode && !strncmp(mode, "channel_", 8) &&
      strstr(path, "/channel/config/")) {
    if (!strcmp(mode, "channel_eio") || !strcmp(mode, "channel_enospc")) {
      errno = !strcmp(mode, "channel_eio") ? EIO : ENOSPC;
      return -1;
    }
    if (!strcmp(mode, "channel_kill") && ++channel_matches == 2) {
      int rc = next(old, path);
      if (!rc) kill(getpid(), SIGKILL);
      return rc;
    }
  }
  if (mode && strstr(path, "/input/iptv/networks/") && strstr(path, "/muxes/")) {
    if (++matches == 2) {
      if (!strcmp(mode, "kill"))
        kill(getpid(), SIGKILL);
      if (!strcmp(mode, "io")) {
        errno = EIO;
        return -1;
      }
    }
  }
  return next(old, path);
}

int renameat(int olddir, const char *old, int dir, const char *path)
{
  const char *mode = getenv("IPTV_REPLAY_FAULT");
  int (*next)(int, const char *, int, const char *) = dlsym(RTLD_NEXT, "renameat");
  if (mode && !strcmp(path, "playlist.m3u")) {
    if (!strcmp(mode, "playlist_eio") || !strcmp(mode, "playlist_enospc")) {
      errno = !strcmp(mode, "playlist_eio") ? EIO : ENOSPC;
      return -1;
    }
    if (!strcmp(mode, "playlist_kill")) {
      int rc = next(olddir, old, dir, path);
      if (!rc) kill(getpid(), SIGKILL);
      return rc;
    }
  }
  return next(olddir, old, dir, path);
}

int unlinkat(int dir, const char *path, int flags)
{
  const char *mode = getenv("IPTV_REPLAY_FAULT");
  int (*next)(int, const char *, int) = dlsym(RTLD_NEXT, "unlinkat");
  if (mode && !strcmp(mode, "retire_kill") &&
      strlen(path) == 32 && strspn(path, "0123456789abcdef") == 32) {
    int rc = next(dir, path, flags);
    if (!rc) kill(getpid(), SIGKILL);
    return rc;
  }
  return next(dir, path, flags);
}

char *strdup(const char *text)
{
  const char *flag = getenv("IPTV_ALLOC_FLAG");
  char *(*next)(const char *) = dlsym(RTLD_NEXT, "strdup");
  if (flag && !strncmp(text, "#EXTM3U\n", 8) && !unlink(flag)) {
    errno = ENOMEM;
    return NULL;
  }
  return next(text);
}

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
  const char *mode = getenv("IPTV_REPLAY_FAULT");
  int (*next)(const char *, const char *) = dlsym(RTLD_NEXT, "rename");
  if (mode && !strcmp(mode, "stage") && strstr(path, "/.playlist-transition") &&
      !stage_injected++) {
    errno = EIO;
    return -1;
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

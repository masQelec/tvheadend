#ifndef DVR_USB_SECURE_OPEN_H
#define DVR_USB_SECURE_OPEN_H

#include <sys/types.h>

/* Returns a new file descriptor, or -1 with errno set. */
int dvr_usb_secure_open_at(int rootfd, const char *relative,
                           mode_t dir_mode, mode_t file_mode);

/* Create or verify a recording directory below a pinned USB mount. */
int dvr_usb_secure_ensure_directory_at(int rootfd, const char *relative,
                                       mode_t dir_mode);


/* Caller must verify USB origin before invoking this function. */
int dvr_usb_secure_open_root(const char *mountpoint);

/* Verify that this FD still refers to the filesystem currently mounted at
 * mountpoint; compare Linux mount IDs, not only st_dev or the path name. */
/* Verify the pinned root against the ID obtained at detection.
 * Reject mount replacement before any marker or recording is created.
 */
int dvr_usb_secure_root_matches_id(int rootfd,
                                    unsigned long expected_id);

int dvr_usb_secure_root_is_current(int rootfd, const char *mountpoint);

/* Remove only the exact inode created by the caller, relative to its pinned
 * root FD. Does not follow symlinks or traverse into another filesystem. */
int dvr_usb_secure_rollback_at(int rootfd, const char *relative, int created_fd);

/* Delete an existing recording only on its verified currently mounted USB.
 * This is inode-checked but cannot make stat+unlink atomic against hostile
 * concurrent renames. Returns -1 and preserves metadata on any failure. */
int dvr_usb_secure_delete_verified_at(int rootfd, const char *relative,
                                      const char *expected_token,
                                      const char *mountpoint);

/* Persistent removable-volume token (32 lowercase hex digits). */
int dvr_usb_secure_volume_token(int rootfd, char token[33]);

/* Read-only lookup for later verified deletion; never creates a marker. */
int dvr_usb_secure_volume_token_read(int rootfd, char token[33]);

/* Read-only candidate verification; returns an open regular-file FD.
 * Does not authorize a later path-based unlink. Caller closes *recording_fd. */
int dvr_usb_secure_recording_verify_at(int rootfd, const char *relative,
                                       const char *expected_token, int *recording_fd);

#endif

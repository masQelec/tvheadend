#ifndef DVR_USB_STORAGE_H
#define DVR_USB_STORAGE_H

#include <stddef.h>

/*
 * Returns:
 *   1 = USB storage selected
 *   0 = no suitable USB storage
 *  -1 = detection error
 */
int dvr_usb_storage_detect(char *path, size_t size);

/* Return the selected Linux mount ID together with its path.
 * Both values describe the same mountinfo observation.
 * The caller must verify the ID on its opened root FD.
 */
int dvr_usb_storage_detect_identity(char *path, size_t size,
                                    unsigned long *mount_id);

/* Verify a specific mounted USB without imposing the initial
 * free-space threshold. Return its current Linux mount ID.
 */
int dvr_usb_storage_check_mount_identity(
    const char *mountpoint, unsigned long *mount_id);

#endif

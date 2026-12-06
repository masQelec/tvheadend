/* FAT32 transport-stream rotation policy. Split only on TS packet
 * boundaries, before the filesystem's maximum file length.
 * A rotation is a storage boundary, not a new transport stream.
 */
#ifndef R21_FAT32_H
#define R21_FAT32_H
#include <stdint.h>
#include <stddef.h>
#include <sys/vfs.h>
#include <sys/stat.h>

#define R21_FAT32_MAGIC 0x4d44UL
#define R21_FAT32_MAX UINT64_C(4294967295)
#define R21_FAT32_LIMIT ((R21_FAT32_MAX - UINT64_C(16777216)) / 188 * 188)

/* Detect from the pinned recording FD rather than a replaceable path.
 * Linux reports FAT12/16/32 with the same magic; applying this limit
 * to all FAT variants is conservative. exFAT has a different magic.
 * Return -1 on detection failure rather than assume unlimited size.
 */
static inline int
r21_fat32_limit_fd(int fd, uint64_t *limit)
{
  struct statfs fs;
  struct stat st;
  if (!limit || fstat(fd, &st) || !S_ISREG(st.st_mode) ||
      fstatfs(fd, &fs))
    return -1;
  *limit = (unsigned long)fs.f_type == R21_FAT32_MAGIC ?
           R21_FAT32_LIMIT : 0;
  return 0;
}

/* Return the number of bytes that can safely be written now.
 * Zero at the limit requests rotation. Reject misaligned inputs.
 */
static inline int
r21_fat32_chunk(uint64_t position, size_t remaining, uint64_t limit,
                size_t *chunk)
{
  uint64_t available;
  if (!chunk || !limit || limit > R21_FAT32_MAX ||
      limit % 188 || position % 188 || remaining % 188 ||
      position > limit)
    return -1;
  available = limit - position;
  *chunk = available < remaining ? (size_t)available : remaining;
  return 0;
}
#endif

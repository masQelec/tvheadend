/* Standalone arithmetic regression for FAT32 packet-aligned splitting. */
#include <assert.h>
#include <stdio.h>
#include "../src/dvr/r21_fat32.h"

int main(void)
{
  size_t chunk;
  uint64_t limit = R21_FAT32_LIMIT;
  uint64_t position = limit - 188 * 3;
  size_t remaining = 188 * 10;
  assert(limit < R21_FAT32_MAX);
  assert(R21_FAT32_MAX - limit >= UINT64_C(16777216));
  assert(limit % 188 == 0);
  assert(!r21_fat32_chunk(position, remaining, limit, &chunk));
  assert(chunk == 188 * 3);
  position += chunk;
  remaining -= chunk;
  assert(!r21_fat32_chunk(position, remaining, limit, &chunk));
  assert(chunk == 0);
  assert(!r21_fat32_chunk(0, remaining, limit, &chunk));
  assert(chunk == remaining);
  assert(r21_fat32_chunk(1, remaining, limit, &chunk) == -1);
  assert(r21_fat32_chunk(0, 187, limit, &chunk) == -1);
  assert(r21_fat32_chunk(limit + 188, 188, limit, &chunk) == -1);
  assert(r21_fat32_chunk(0, 188, UINT64_C(4294967296), &chunk) == -1);
  assert(r21_fat32_chunk(0, 188, 0, &chunk) == -1);
  /* Multiple rotations with a small synthetic limit. */
  position = 0;
  remaining = 188 * 102;
  unsigned rotations = 0;
  while (remaining) {
    assert(!r21_fat32_chunk(position, remaining, 188 * 10, &chunk));
    if (!chunk) {
      rotations++;
      position = 0;
      continue;
    }
    remaining -= chunk;
    position += chunk;
    assert(position <= 188 * 10);
  }
  assert(rotations == 10 && position == 188 * 2);
  printf("R21_FAT32_LIMIT=%llu\n", (unsigned long long)limit);
  puts("R21_FAT32_POLICY=PASS");
  return 0;
}

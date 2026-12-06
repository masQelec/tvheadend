/* Standalone PSI and program map regression. GPL-3.0-or-later. */
#include <assert.h>
#include <stdio.h>
#include "../src/input/mpegts/iptv/iptv_program_map.h"

static void crc(uint8_t *p, size_t n)
{
  uint32_t v = iptv_psi_crc(p, n - 4);
  p[n-4] = v >> 24; p[n-3] = v >> 16;
  p[n-2] = v >> 8; p[n-1] = v;
  assert(iptv_psi_crc(p, n) == 0);
}

static void packet(uint8_t *p, unsigned pid, unsigned cc, int start,
                   const uint8_t *data, size_t n)
{
  size_t payload = n + !!start;
  assert(payload && payload <= 184);
  memset(p, 0xff, 188);
  p[0] = 0x47;
  p[1] = ((pid >> 8) & 31) | (start ? 0x40 : 0);
  p[2] = pid;
  p[3] = (payload == 184 ? 0x10 : 0x30) | cc;
  if (payload < 184) {
    p[4] = 183 - payload;
    if (p[4]) p[5] = 0;
  }
  if (start) p[188-payload] = 0;
  memcpy(p + 188 - n, data, n);
}

int main(void)
{
  uint8_t pat[] = {
    0,0xb0,13,0,1,0xc1,0,0,
    0,1,0xf0,0,0,0,0,0
  };
  uint8_t pmt[] = {
    2,0xb0,23,0,1,0xc1,0,0,
    0xe1,0,0xf0,0,
    0x1b,0xe1,0,0xf0,0,
    0x0f,0xe1,1,0xf0,0,
    0,0,0,0
  };
  uint8_t multi[] = {
    0,0xb0,17,0,1,0xc1,0,0,
    0,1,0xf0,0,0,2,0xf0,1,0,0,0,0
  };
  uint8_t p[188];
  iptv_psi_section_t s = {0};
  iptv_program_map_t m = {0};

  crc(pat, sizeof pat);
  crc(pmt, sizeof pmt);
  crc(multi, sizeof multi);
  packet(p, 0, 0, 1, pat, sizeof pat);
  assert(iptv_psi_feed(&s, p) == 1);
  assert(!iptv_program_pat(&m, s.bytes, s.need));
  assert(m.program == 1 && m.pmt_pid == 4096 && !m.valid);
  memset(&s, 0, sizeof s);
  packet(p, 4096, 15, 1, pmt, 2);
  assert(iptv_psi_feed(&s, p) == 0);
  packet(p, 4096, 0, 0, pmt + 2, 9);
  assert(iptv_psi_feed(&s, p) == 0);
  packet(p, 4096, 1, 0, pmt + 11, sizeof pmt - 11);
  assert(iptv_psi_feed(&s, p) == 1);
  assert(!iptv_program_pmt(&m, s.bytes, s.need));
  assert(m.valid && m.pcr_pid == 256);
  assert(m.elementary[256] && m.elementary[257]);
  assert(m.stream_type[256] == 0x1b && m.stream_type[257] == 0x0f);
  assert(!m.elementary[0] && !m.elementary[4096]);

  /* Missing fragment must not complete a section. */
  memset(&s, 0, sizeof s);
  packet(p, 4096, 2, 1, pmt, 8);
  assert(iptv_psi_feed(&s, p) == 0);
  packet(p, 4096, 4, 0, pmt + 8, sizeof pmt - 8);
  assert(iptv_psi_feed(&s, p) == 0);
  /* Bad CRC must fail. */
  pmt[13] ^= 1;
  packet(p, 4096, 5, 1, pmt, sizeof pmt);
  assert(iptv_psi_feed(&s, p) == -1);
  pmt[13] ^= 1;
  /* Wrong program and malformed descriptor length must fail. */
  pmt[4] = 2; crc(pmt, sizeof pmt);
  assert(iptv_program_pmt(&m, pmt, sizeof pmt) == -1 && !m.valid);
  pmt[4] = 1; pmt[16] = 250; crc(pmt, sizeof pmt);
  assert(iptv_program_pmt(&m, pmt, sizeof pmt) == -1 && !m.valid);
  pmt[16] = 0; crc(pmt, sizeof pmt);
  assert(!iptv_program_pmt(&m, pmt, sizeof pmt));
  /* DVB private audio descriptors: preserve stream type and identity. */
  {
    uint8_t audio_pmt[] = {
      2,0xb0,26,0,1,0xc1,0,0,
      0xe1,0,0xf0,0,
      0x1b,0xe1,0,0xf0,0,
      0x06,0xe1,1,0xf0,3,0x6a,1,0,
      0,0,0,0
    };
    crc(audio_pmt, sizeof audio_pmt);
    assert(!iptv_program_pmt(&m, audio_pmt, sizeof audio_pmt));
    assert(m.stream_type[257] == 0x06 && m.private_audio[257] == 0x6a);
    audio_pmt[22] = 0x7a; crc(audio_pmt, sizeof audio_pmt);
    assert(!iptv_program_pmt(&m, audio_pmt, sizeof audio_pmt));
    assert(m.private_audio[257] == 0x7a);
    audio_pmt[22] = 0x52; crc(audio_pmt, sizeof audio_pmt);
    assert(!iptv_program_pmt(&m, audio_pmt, sizeof audio_pmt));
    assert(!m.private_audio[257]);
    audio_pmt[22] = 0x6a; audio_pmt[24] = 0x80;
    crc(audio_pmt, sizeof audio_pmt);
    assert(iptv_program_pmt(&m, audio_pmt, sizeof audio_pmt) == -1);
    audio_pmt[24] = 0; audio_pmt[23] = 2;
    crc(audio_pmt, sizeof audio_pmt);
    assert(iptv_program_pmt(&m, audio_pmt, sizeof audio_pmt) == -1);
  }
  /* Registered AC-3 (0x81) is distinct from unknown private streams. */
  {
    uint8_t registered_pmt[] = {
      2,0xb0,29,0,1,0xc1,0,0,
      0xe1,0,0xf0,0,
      0x1b,0xe1,0,0xf0,0,
      0x81,0xe1,1,0xf0,6,0x05,4,'A','C','-','3',
      0,0,0,0
    };
    crc(registered_pmt, sizeof registered_pmt);
    assert(!iptv_program_pmt(&m, registered_pmt, sizeof registered_pmt));
    assert(m.stream_type[257] == 0x81 && m.private_audio[257] == 0x6a);
    registered_pmt[27] = '4'; crc(registered_pmt, sizeof registered_pmt);
    assert(!iptv_program_pmt(&m, registered_pmt, sizeof registered_pmt));
    assert(!m.private_audio[257]);
    registered_pmt[23] = 3; crc(registered_pmt, sizeof registered_pmt);
    assert(iptv_program_pmt(&m, registered_pmt, sizeof registered_pmt) == -1);
  }
  /* Multi-program input is intentionally unsupported. */
  assert(iptv_program_pat(&m, multi, sizeof multi) == -1);
  assert(!m.valid && !m.program);
  puts("IPTV_PROGRAM_MAP=PASS");
  return 0;
}

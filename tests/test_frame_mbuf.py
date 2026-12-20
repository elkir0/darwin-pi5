"""The network drivers hand the stack one contiguous packet (kexts/DtvGraphics/dtv_mbuf.h).

IONetworkingFamily takes the Ethernet header off a packet's first mbuf. mbuf_allocpacket() may
answer a chain whose first mbuf is empty, and the first frame the Pi 5 received panicked the
stack so (m27-hw-10b). The header is compiled here over a small fake of the kernel's calls.
"""

from __future__ import annotations

import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
KEXT = ROOT / "kexts" / "DtvGraphics"

FAKE = r"""
#pragma once
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
typedef struct fake { uint8_t *ext; uint8_t *data; size_t len, pkt; } *mbuf_t;
typedef int errno_t;
typedef enum { MBUF_WAITOK, MBUF_DONTWAIT } mbuf_how_t;
typedef enum { MBUF_TYPE_DATA = 1 } mbuf_type_t;
extern int fail_hdr, fail_cluster, alive;
static inline errno_t mbuf_gethdr(mbuf_how_t h, mbuf_type_t t, mbuf_t *m) {
  (void)h; (void)t; if (fail_hdr) return ENOMEM;
  *m = calloc(1, sizeof(**m)); alive++; return 0; }
static inline errno_t mbuf_getcluster(mbuf_how_t h, mbuf_type_t t, size_t n, mbuf_t *m) {
  (void)h; (void)t; if (n != 2048) return EINVAL; if (fail_cluster) return ENOMEM;
  (*m)->ext = malloc(n); (*m)->data = (*m)->ext; return 0; }
static inline void *mbuf_datastart(mbuf_t m) { return m->ext; }
static inline void *mbuf_data(mbuf_t m) { return m->data; }
static inline errno_t mbuf_setdata(mbuf_t m, void *d, size_t n) {
  if ((uint8_t *)d < m->ext || (uint8_t *)d + n > m->ext + 2048) return EINVAL;
  m->data = d; m->len = n; return 0; }
static inline void mbuf_pkthdr_setlen(mbuf_t m, size_t n) { m->pkt = n; }
static inline void mbuf_freem(mbuf_t m) { free(m->ext); free(m); alive--; }
"""

MAIN = r"""
#include "dtv_mbuf.h"
#include <stdio.h>
int fail_hdr, fail_cluster, alive;
#define CHECK(x) do { if (!(x)) { printf("FAIL %d: %s\n", __LINE__, #x); return 1; } } while (0)
int main(void) {
  static uint8_t f[2100]; for (unsigned i = 0; i < sizeof(f); i++) f[i] = (uint8_t)(i * 7 + 1);
  const size_t sizes[] = {14, 60, 200, 222, 300, 1514, 1522, 2046};
  for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
    mbuf_t m = dtv_mbuf_frame(f, sizes[i], MBUF_DONTWAIT);
    CHECK(m != NULL && m->len == sizes[i] && m->pkt == sizes[i]);
    CHECK(memcmp(m->data, f, sizes[i]) == 0);
    CHECK((m->data + 14 - m->ext) % 4 == 0);   /* the IP header on a word */
    mbuf_freem(m);
  }
  CHECK(dtv_mbuf_frame(f, 2047, MBUF_DONTWAIT) == NULL);
  fail_hdr = 1; CHECK(dtv_mbuf_frame(f, 60, MBUF_DONTWAIT) == NULL); fail_hdr = 0;
  fail_cluster = 1; CHECK(dtv_mbuf_frame(f, 60, MBUF_DONTWAIT) == NULL);
  CHECK(alive == 0);
  puts("ok");
  return 0;
}
"""


def test_a_received_frame_is_one_contiguous_mbuf(tmp_path: Path) -> None:
    cc = shutil.which("clang") or shutil.which("cc")
    if cc is None:
        pytest.skip("no host C compiler: install clang")
    (tmp_path / "sys").mkdir()
    (tmp_path / "sys" / "kpi_mbuf.h").write_text(FAKE)
    (tmp_path / "main.c").write_text(MAIN)
    built = subprocess.run(
        [
            cc,
            "-std=gnu11",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-fsanitize=address,undefined",
            f"-I{tmp_path}",
            f"-I{KEXT}",
            str(tmp_path / "main.c"),
            "-o",
            str(tmp_path / "t"),
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert built.returncode == 0, built.stderr
    ran = subprocess.run([str(tmp_path / "t")], capture_output=True, text=True, check=False)
    assert ran.returncode == 0, ran.stdout + ran.stderr


def test_no_driver_builds_a_packet_another_way() -> None:
    for name in ("DtvEthernet.cpp", "DtvWiFiInterface.cpp"):
        source = (KEXT / name).read_text()
        assert "dtv_mbuf_frame(" in source, name
        assert "mbuf_allocpacket(" not in source, name
        # the family's enable(IOService*) is what calls enable(IONetworkInterface*)
        assert "__kexthdr_slot_287(" not in source, name

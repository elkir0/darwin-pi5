"""Host tests for the V3D CLIF replay decoder at build/gpu/host/dtv-clif.

Replays the captured V3D 7.1 CLIF fixture through Mesa's own decoder with a real
XML packet spec, skipping when the host tool has not been built yet.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
HOST_CLIF_BIN = ROOT / "build" / "gpu" / "host" / "dtv-clif"
FIXTURE = ROOT / "tests" / "fixtures" / "clif" / "uart_20261208-164151-job0.clif"

BUILD_HINT = "host dtv-clif not built; run: bash scripts/build-mesa.sh --host"

pytestmark = pytest.mark.skipif(not HOST_CLIF_BIN.is_file(), reason=BUILD_HINT)


def _run_clif(
    args: list[str], *, input_bytes: bytes | None = None
) -> subprocess.CompletedProcess[bytes]:
    return subprocess.run(
        [str(HOST_CLIF_BIN), *args],
        cwd=ROOT,
        input=input_bytes,
        capture_output=True,
        timeout=30,
        check=False,
    )


def _parse_block_fields(text: str, header: str) -> dict[str, str]:
    """Return key->value lines belonging to the first block headed by ``header``."""
    lines = text.splitlines()
    for idx, line in enumerate(lines):
        if line.strip() == header:
            fields: dict[str, str] = {}
            for sub in lines[idx + 1 :]:
                if not sub.startswith("    "):
                    break
                key, _, val = sub.strip().partition(":")
                fields[key.strip()] = val.strip()
            return fields
    raise AssertionError(f"block {header!r} not found in decoded CLIF output")


@pytest.fixture(scope="module")
def decoded_fixture() -> str:
    assert FIXTURE.is_file(), f"missing CLIF fixture: {FIXTURE}"
    res = _run_clif([str(FIXTURE)])
    assert res.returncode == 0, res.stderr.decode(errors="replace")
    assert res.stderr == b"", res.stderr.decode(errors="replace")
    return res.stdout.decode("utf-8")


def test_clif_decodes_known_v3d71_packets(decoded_fixture: str) -> None:
    assert decoded_fixture.startswith("# job 0\n")
    assert "Unknown packet" not in decoded_fixture
    assert "MESA: info:" not in decoded_fixture
    assert "\nTILE_BINNING_MODE_CFG\n" in decoded_fixture
    assert "\nTILE_RENDERING_MODE_CFG_COMMON\n" in decoded_fixture
    assert "\nGL_SHADER\n" in decoded_fixture


def test_clif_tile_binning_mode_cfg(decoded_fixture: str) -> None:
    fields = _parse_block_fields(decoded_fixture, "TILE_BINNING_MODE_CFG")
    assert fields["Width (in pixels)"] == "1920"
    assert fields["Height (in pixels)"] == "1080"


def test_clif_clip_window(decoded_fixture: str) -> None:
    fields = _parse_block_fields(decoded_fixture, "CLIP")
    assert fields["Clip Window Left Pixel Coordinate"] == "0"
    assert fields["Clip Window Bottom Pixel Coordinate"] == "0"
    assert fields["Clip Window Width in pixels"] == "1920"
    assert fields["Clip Window Height in pixels"] == "1080"


def test_clif_clipper_xy_scaling(decoded_fixture: str) -> None:
    fields = _parse_block_fields(decoded_fixture, "CLIPPER_XY")
    assert float(fields["Viewport Half-Width in 1/64th of pixel"]) == pytest.approx(61440.0)
    assert float(fields["Viewport Half-Height in 1/64th of pixel"]) == pytest.approx(-34560.0)


def test_clif_viewport_offset(decoded_fixture: str) -> None:
    fields = _parse_block_fields(decoded_fixture, "VIEWPORT_OFFSET")
    assert float(fields["Fine X"]) == pytest.approx(960.0)
    assert fields["Coarse X"] == "0"
    assert float(fields["Fine Y"]) == pytest.approx(540.0)
    assert fields["Coarse Y"] == "0"


def test_clif_cfg_bits_depth_always(decoded_fixture: str) -> None:
    fields = _parse_block_fields(decoded_fixture, "CFG_BITS")
    assert fields["Depth-Test Function"] == "7 /* ALWAYS */"


def test_clif_index_buffer_and_indexed_prim_list(decoded_fixture: str) -> None:
    ib = _parse_block_fields(decoded_fixture, "INDEX_BUFFER_SETUP")
    assert "resource_0x8ef000" in ib["Address"]

    prim = _parse_block_fields(decoded_fixture, "INDEXED_PRIM_LIST")
    assert prim["mode"] == "4 /* TRIANGLES */"
    assert prim["Index type"] == "1 /* Index type 16-bit */"
    assert prim["Length"] == "6"
    assert prim["Index Offset"] == "432"


def test_clif_gl_shader_state_and_attributes(decoded_fixture: str) -> None:
    shader = _parse_block_fields(decoded_fixture, "GL_SHADER")
    assert shader["number of attribute arrays"] == "2"
    assert shader["address"] == "[CL_0x935000+0x00000080] /* 0x00935080 */"

    attr0 = _parse_block_fields(decoded_fixture, "@format shadrec_gl_attr /* 0 */")
    assert attr0["Address"] == "[resource_0x8ef000+0x000000f0] /* 0x008ef0f0 */"
    assert attr0["Stride"] == "48"
    assert attr0["Number of values read by Coordinate shader"] == "0"
    assert attr0["Number of values read by Vertex shader"] == "0"

    attr1 = _parse_block_fields(decoded_fixture, "@format shadrec_gl_attr /* 1 */")
    assert attr1["Address"] == "[resource_0x8ef000+0x00000110] /* 0x008ef110 */"
    assert attr1["Stride"] == "48"
    assert attr1["Number of values read by Coordinate shader"] == "1"
    assert attr1["Number of values read by Vertex shader"] == "0"


def test_clif_prefixed_uart_log_matches_stripped_fixture(tmp_path: Path) -> None:
    raw_res = _run_clif([str(FIXTURE)])
    assert raw_res.returncode == 0, raw_res.stderr.decode(errors="replace")

    prefixed_lines: list[str] = []
    for idx, line in enumerate(FIXTURE.read_text(encoding="utf-8").splitlines()):
        if idx > 0 and idx % 10 == 0:
            prefixed_lines.append("dtv aks: something")
        prefixed_lines.append(f"[16:43:15.060] +   83.140  MESA: info: {line}")
    uart_log = tmp_path / "uart_prefixed.log"
    uart_log.write_text("\n".join(prefixed_lines) + "\n", encoding="utf-8")

    uart_res = _run_clif([str(uart_log)])
    assert uart_res.returncode == 0, uart_res.stderr.decode(errors="replace")
    assert uart_res.stdout == raw_res.stdout


def test_clif_raw_capture_with_nul_and_truncated_tail(tmp_path: Path) -> None:
    """A UART capture as hil-uart writes it: a NUL byte of the power-on before the dump, and the
    run's time limit cutting a second job in the middle (logs/uart_20261208-164151.log has both)."""
    raw_res = _run_clif([str(FIXTURE)])
    assert raw_res.returncode == 0, raw_res.stderr.decode(errors="replace")

    lines = FIXTURE.read_text(encoding="utf-8").splitlines()
    prefix = "[16:43:15.060] +   83.140  MESA: info: "
    body = [f"{prefix}{line}" for line in lines]
    second_job_start = [f"{prefix}{line}" for line in lines if line.startswith("@createbuf")]
    capture = (
        b"[16:41:52.091] +    0.200  \x00\n"
        + "\n".join([*body, *second_job_start]).encode("utf-8")
        + b"\n"
    )
    log = tmp_path / "uart_truncated.log"
    log.write_bytes(capture)

    res = _run_clif([str(log)])
    assert res.returncode == 0, res.stderr.decode(errors="replace")
    assert res.stdout == raw_res.stdout
    assert b"job 1 is incomplete" in res.stderr


def test_clif_cli_flags_and_errors(tmp_path: Path) -> None:
    pretty_res = _run_clif([str(FIXTURE)])
    assert pretty_res.returncode == 0

    clif_res = _run_clif(["--clif", str(FIXTURE)])
    assert clif_res.returncode == 0, clif_res.stderr.decode(errors="replace")
    assert clif_res.stdout != pretty_res.stdout

    missing_job = _run_clif(["--job", "1", str(FIXTURE)])
    assert missing_job.returncode != 0

    nobin_res = _run_clif(["--nobin", str(FIXTURE)])
    assert nobin_res.returncode == 0, nobin_res.stderr.decode(errors="replace")
    assert b"@format binary" not in nobin_res.stdout

    stdin_res = _run_clif(["-"], input_bytes=FIXTURE.read_bytes())
    assert stdin_res.returncode == 0, stdin_res.stderr.decode(errors="replace")
    assert stdin_res.stdout == pretty_res.stdout

    bad = tmp_path / "bad.clif"
    bad.write_text("# comment\n@createbuf_aligned 4096 no_offset_name\n", encoding="utf-8")
    bad_res = _run_clif([str(bad)])
    assert bad_res.returncode != 0
    assert "line 2" in bad_res.stderr.decode(errors="replace")

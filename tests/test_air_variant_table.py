"""The table of the config variants, the fallback to the slow way, and what the log says.

A fragment shader of ours in the shape of CoreAnimation's generic one (a loop over a count, a
switch over an opcode, both read from `config_buffer`), large enough that tools/gpu/air/
air_metal.c keeps its NIR and makes a variant for each configuration, drawn on softpipe with
tests/air_config_host.c:

- a configuration seen again is found, 512 are kept, and the 513th takes the place of the one
  unused for longest;
- what air_specialize.c does not follow (a loop that stops on another buffer's content, one of
  more iterations than the driver unrolls, a NaN) is made the slow way, said once a pipeline,
  counted, and draws the same;
- RWA_VARIANT_SLOW=1 makes every variant the slow way;
- without RWA_VARIANT_LOG=1 the log is what it was: 64 lines, with no configuration in them.

Skipped without the host library (bash scripts/build-mesa.sh --host) or the Metal toolchain.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import re
from pathlib import Path

import air_kernels as ak
import air_variants as av
import pytest

MAX_VARIANTS = 512  # RWA_CONFIG_MAX_VARIANTS
LOG_LINES = 64  # RWA_CONFIG_LOG_LINES
CONFIG_BYTES = 8

# 192 cases of enough arithmetic to pass RWA_CONFIG_MIN_INSTRUCTIONS (4,000).
SHADER = """
#include <metal_stdlib>
using namespace metal;

struct Config {
    uchar count;
    uchar opcode;
    uchar gain;
    uchar until_large;   // a loop that stops on what `values` holds
    uchar many;          // a loop of `many` iterations
    uchar poison;        // the root of a negative number, clamped
    uchar pad[2];
};

#define CASE(n)                                                               \\
    case n: {                                                                 \\
        float4 a = values[(n) & 31] * (0.01 * (n)) + acc.yzwx;                \\
        float4 b = sin(a * (0.02 * (n) + 0.1)) + values[((n) + 7) & 31];      \\
        float4 c = b * a.wzyx + float4(0.001 * (n), 0.2, 0.003 * (n), 0.4);   \\
        acc = c * 0.25 + acc * (0.5 + 0.001 * (n)) + b.yxwz * 0.125;          \\
        if (config_buffer.gain > (n))                                         \\
            acc = acc.wxyz * 0.75 + a * 0.0625;                               \\
        break;                                                                \\
    }

#define CASE4(n)  CASE(n) CASE(n + 1) CASE(n + 2) CASE(n + 3)
#define CASE16(n) CASE4(n) CASE4(n + 4) CASE4(n + 8) CASE4(n + 12)
#define CASE64(n) CASE16(n) CASE16(n + 16) CASE16(n + 32) CASE16(n + 48)

fragment float4 generic_config(
    constant Config &config_buffer [[buffer(0)]],
    constant float4 *values [[buffer(1)]],
    float4 at [[position]])
{
    float4 acc = float4(at.xy * 0.0625, 0.25, 1.0);
    for (uint i = 0; i < config_buffer.count; i++) {
        switch (config_buffer.opcode) {
        CASE64(0)
        CASE64(64)
        CASE64(128)
        default:
            acc = acc.yzwx;
            break;
        }
    }
    if (config_buffer.until_large) {
        for (uint i = 0; i < 8; i++) {
            if (values[i].x * at.x > 6.0)
                break;
            acc += values[i];
        }
    }
    for (uint i = 0; i < config_buffer.many; i++)
        acc = acc * 0.875 + values[i & 31] * at.y;
    if (config_buffer.poison)
        acc += 0.5 + clamp(sqrt(-float(config_buffer.poison)), 0.0f, 1.0f);
    return acc * (1.0 + config_buffer.gain * 0.01);
}
"""

LOOP_ON_CONTENT = "a loop that stops on something the configuration does not decide"
LOOP_TOO_LONG = "a loop of more iterations than the driver unrolls"
NOT_A_NUMBER = "a constant that is not a number"


def _config(**fields: int) -> bytes:
    names = ("count", "opcode", "gain", "until_large", "many", "poison")
    return bytes(fields.get(name, 0) for name in names).ljust(CONFIG_BYTES, b"\0")


@pytest.fixture(scope="module")
def function(tmp_path_factory: pytest.TempPathFactory) -> av.Function:
    ak.require_host()
    ak.require_metal()
    library = ak.compile_metal(SHADER, tmp_path_factory.mktemp("variants"), "generic")
    found = av.find_function(library, "generic_config")
    assert found is not None
    return found


@pytest.fixture(scope="module")
def harness(tmp_path_factory: pytest.TempPathFactory) -> Path:
    ak.require_host()
    return ak.build_harness(ak.HOST_DYLIB, tmp_path_factory.mktemp("harness"), av.HARNESS_SRC)


def test_the_same_program_both_ways(harness: Path, function: av.Function, tmp_path: Path) -> None:
    configs = [
        _config(count=count, opcode=opcode, gain=gain, many=many)
        for count, many in ((0, 0), (1, 0), (3, 2), (5, 9))
        for opcode in (0, 5, 77, 191, 200)
        for gain in (0, 60, 255)
    ]
    fast = av.draw(harness, function, configs, tmp_path, RWA_VARIANT_LOG="1", RWA_VARIANT_CHECK="1")
    slow = av.draw(harness, function, configs, tmp_path, RWA_VARIANT_SLOW="1")
    assert ["walked" in v["how"] for v in fast.variants] == [True] * len(configs)
    assert av.CHECK.findall(fast.log) == ["same"] * len(configs)
    assert fast.pictures == slow.pictures
    assert len(set(fast.pictures)) > len(configs) // 2


def test_the_table_finds_keeps_and_evicts(
    harness: Path, function: av.Function, tmp_path: Path
) -> None:
    one = [_config(count=1, opcode=i % 200, gain=i // 200) for i in range(MAX_VARIANTS + 1)]
    kept, extra = one[:MAX_VARIANTS], one[MAX_VARIANTS]
    # 512 are made; all are found again, the first last; the 513th then takes the second's
    # place, which was used longest ago; the first and the third are still there; the second is
    # made again, in the place of the fourth, and the fourth again after it.
    drawn = [*kept, *kept[1:], kept[0], extra, kept[0], kept[2], kept[1], kept[3], extra]
    made = [*kept, extra, kept[1], kept[3]]

    fast = av.draw(harness, function, drawn, tmp_path, RWA_VARIANT_LOG="1")
    assert [v["config"] for v in fast.variants] == [c.hex() for c in made]
    assert max(int(v["number"]) for v in fast.variants) == MAX_VARIANTS

    # and each draw had its own configuration's variant, found or made
    picture = dict(zip(drawn[:MAX_VARIANTS], fast.pictures, strict=False))
    picture[extra] = fast.pictures[drawn.index(extra)]
    assert fast.pictures == [picture[c] for c in drawn]
    slow = av.draw(harness, function, one, tmp_path, RWA_VARIANT_SLOW="1")
    assert slow.pictures == [picture[c] for c in one]


@pytest.mark.parametrize(
    ("fields", "why"),
    [
        ({"until_large": 1}, LOOP_ON_CONTENT),
        ({"many": 200}, LOOP_TOO_LONG),
        ({"poison": 1}, NOT_A_NUMBER),
    ],
)
def test_what_it_does_not_follow_is_made_the_slow_way(
    harness: Path, function: av.Function, tmp_path: Path, fields: dict[str, int], why: str
) -> None:
    configs = [
        _config(count=2, opcode=9),
        _config(count=2, opcode=9, **fields),
        _config(count=2, opcode=10, **fields),
        _config(count=2, opcode=10),
    ]
    fast = av.draw(harness, function, configs, tmp_path, RWA_VARIANT_LOG="1")
    slow = av.draw(harness, function, configs, tmp_path, RWA_VARIANT_SLOW="1")
    ways = [v["how"] for v in fast.variants]
    assert "walked" in ways[0]
    assert ways[1:3] == [f"slow ({why}, 1 so far)", f"slow ({why}, 2 so far)"]
    assert "walked" in ways[3]
    assert av.SAID_SLOW.findall(fast.log) == [why]  # once for the pipeline
    assert fast.pictures == slow.pictures
    assert fast.pictures[0] != fast.pictures[1]


def test_the_slow_switch(harness: Path, function: av.Function, tmp_path: Path) -> None:
    configs = [_config(count=1, opcode=i) for i in range(4)]
    slow = av.draw(harness, function, configs, tmp_path, RWA_VARIANT_LOG="1", RWA_VARIANT_SLOW="1")
    assert [v["how"] for v in slow.variants] == ["slow (asked for, 0 so far)"] * 4
    assert av.SAID_SLOW.findall(slow.log) == []  # asked for: nothing to warn of


def test_the_log_without_its_switch(harness: Path, function: av.Function, tmp_path: Path) -> None:
    configs = [_config(count=1, opcode=i) for i in range(LOG_LINES + 6)]
    plain = av.draw(harness, function, configs, tmp_path).log
    lines = [line for line in plain.splitlines() if "config variant" in line]
    assert len(lines) == LOG_LINES
    line = re.compile(
        r"generic_config: config variant \d+: [\d.]+ ms, \d+ NIR instructions before, \d+ after$"
    )
    assert [text for text in lines if not line.search(text)] == []

    told = av.draw(harness, function, configs, tmp_path, RWA_VARIANT_LOG="1")
    assert [v["config"] for v in told.variants] == [c.hex() for c in configs]

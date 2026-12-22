"""A config variant made by partial evaluation is the variant today's passes make.

tools/gpu/air/air_specialize.c makes a variant of CoreAnimation's generic fragment shader by
walking its NIR as one configuration makes it run, where the slow way (RWA_VARIANT_SLOW=1)
clones the 25,000 instructions and lets Mesa's passes find what is dead. This draws several
hundred configurations both ways on softpipe, on this Mac's own QuartzCore library:

- the pixels are the same, bit for bit, for every configuration;
- the finished NIR is the same program too (RWA_VARIANT_CHECK=1 makes each variant both ways in
  one process and compares them), but for a few whose instructions stand in another order;
- no configuration that draws something falls back to the slow way, and one the shader has no
  case for (its answer is then a NaN) does.

The ranges below are those in which a value changes what the variant is, found by trying the 256
values of each byte. The fields' names are the ones the shader's own reflection has.

Skipped without the host library (bash scripts/build-mesa.sh --host) or QuartzCore's library.
Never commit, copy or print an Apple shader.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import random
from pathlib import Path

import air_kernels as ak
import air_variants as av
import pytest

QUARTZCORE = Path(
    "/System/Library/Frameworks/QuartzCore.framework/Versions/A/Resources/default.metallib"
)
FUNCTION = "fixed_frag_lph_cpf"
# fc_generic, framebuffer fetch, one attachment, and every feature: the pipeline the window
# server draws with while a configuration's own is being made.
CONSTANTS = "0=1 3=0 4=1 5=1 " + " ".join(f"{i}=1" for i in range(7, 28))

CONFIG_BYTES = 52
IMAGE_BYTES = 16
CONFIGS = 400
# How many programs may differ in the order of their instructions (2 of these 400 today, and 7
# of 4,379 in longer runs); the pixels may not differ at all.
MAX_REORDERED = 4

# Numbers the shader has no case for, whose answer is a NaN.
NO_IMAGE_FUNCTION = 26
NO_COORD_FUNCTION = 2
NO_TEXTURE_FUNCTIONS = range(27, 52)
NO_BLEND_FUNCTION = 42
# These mix an image into the colour: with no image, a NaN again.
MIXING_TEXTURE_FUNCTIONS = range(23, 26)


def _image(r: random.Random) -> bytes:
    image = bytearray(IMAGE_BYTES)
    image[0] = r.choice([1, 1] + [f for f in range(40) if f != NO_IMAGE_FUNCTION])
    image[1] = r.choice([0, 0, 1, 3, 4, 5])  # coord_function
    image[2] = r.choice([0, 0, 1, 2, 3])  # filter
    for opcode in range(4, 4 + r.choice([0, 0, 1, 2, 4, 6])):  # color_opcodes, and _ext at 8
        image[opcode] = r.randrange(1, 23)
    image[10] = r.choice([0, 0, 1, 2, 3])  # color_inputs
    image[11] = r.randrange(2)  # color_opaque
    image[12] = r.choice([1, 1, 2, 3])  # plane_count
    image[13] = r.choice([1, 1, 2])  # texcoord_count
    return bytes(image)


def _config(r: random.Random) -> bytes:
    config = bytearray(CONFIG_BYTES)
    images = r.choice([0, 1, 1, 2, 2, 2])
    for i in range(images):
        config[i * IMAGE_BYTES : (i + 1) * IMAGE_BYTES] = _image(r)
    textures = [f for f in range(64) if f not in NO_TEXTURE_FUNCTIONS]
    if images == 0:
        textures = [f for f in textures if f not in MIXING_TEXTURE_FUNCTIONS]
    blends = [f for f in range(1, 64) if f != NO_BLEND_FUNCTION]
    config[32] = r.randrange(4)  # layout
    config[33] = r.choice([0, 1, 1, 2, r.choice(textures)])  # texture_function
    config[34] = r.choice([1, 1, 1, r.choice(blends)])  # blend_function
    config[35] = r.choice([0, 0, 0, 1, 2, 3, 4])  # destination_function
    config[36] = images
    config[37] = r.choice([0] * 10 + [1, 2])  # dest_index
    config[38] = 1  # dest_count
    config[39] = r.choice([0, 0, 0, 1, 2])  # noise_width
    for flag in range(40, 49):
        config[flag] = r.random() < 0.25
    return bytes(config)


def _configs(count: int) -> list[bytes]:
    r = random.Random(20261221)
    found: dict[bytes, None] = {}
    while len(found) < count:
        found[_config(r)] = None
    return list(found)


@pytest.fixture(scope="module")
def function() -> av.Function:
    ak.require_host()
    if not QUARTZCORE.is_file():
        pytest.skip("no QuartzCore library on this machine")
    found = av.find_function(QUARTZCORE, FUNCTION)
    if found is None:
        pytest.skip(f"this macOS's QuartzCore has no {FUNCTION}")
    return found


@pytest.fixture(scope="module")
def harness(tmp_path_factory: pytest.TempPathFactory) -> Path:
    ak.require_host()
    return ak.build_harness(ak.HOST_DYLIB, tmp_path_factory.mktemp("harness"), av.HARNESS_SRC)


def test_the_two_ways_make_the_same_shader(
    harness: Path, function: av.Function, tmp_path: Path
) -> None:
    configs = _configs(CONFIGS)
    assert sum(c[36] == 2 for c in configs) > CONFIGS // 4  # several images

    fast = av.draw(
        harness,
        function,
        configs,
        tmp_path,
        CONSTANTS,
        RWA_VARIANT_LOG="1",
        RWA_VARIANT_CHECK="1",
    )
    slow = av.draw(
        harness, function, configs, tmp_path, CONSTANTS, RWA_VARIANT_LOG="1", RWA_VARIANT_SLOW="1"
    )

    # each configuration made one variant, each on the way it was asked for
    assert [v["config"] for v in fast.variants] == [c.hex() for c in configs]
    assert [v["config"] for v in slow.variants] == [c.hex() for c in configs]
    fell_back = [bytes.fromhex(v["config"]) for v in fast.variants if "walked" not in v["how"]]
    # (with one attachment only destination 0 draws; to another the shader's answer may be a NaN)
    assert [c.hex() for c in fell_back if c[37] == 0] == []
    assert len(fell_back) < CONFIGS // 10
    assert all(v["how"].startswith("slow (asked for") for v in slow.variants)

    other = [
        c.hex() for c, a, b in zip(configs, fast.pictures, slow.pictures, strict=True) if a != b
    ]
    assert other == [], f"{len(other)} configurations draw something else"
    assert len(set(fast.pictures)) > CONFIGS // 4  # the configurations do draw different things

    checks = av.CHECK.findall(fast.log)
    assert len(checks) == CONFIGS - len(fell_back)
    assert checks.count("DIFFERENT") <= MAX_REORDERED


def test_a_number_the_shader_has_no_case_for_takes_the_slow_way(
    harness: Path, function: av.Function, tmp_path: Path
) -> None:
    plain = bytearray(CONFIG_BYTES)
    for at in (0, 12, 13, 33, 34, 36, 38):  # one image, drawn as it is
        plain[at] = 1
    configs = [bytes(plain)]
    for at, value in (
        (0, NO_IMAGE_FUNCTION),
        (1, NO_COORD_FUNCTION),
        (33, NO_TEXTURE_FUNCTIONS[0]),
        (34, NO_BLEND_FUNCTION),
    ):
        config = bytearray(plain)
        config[at] = value
        configs.append(bytes(config))

    fast = av.draw(harness, function, configs, tmp_path, CONSTANTS, RWA_VARIANT_LOG="1")
    slow = av.draw(harness, function, configs, tmp_path, CONSTANTS, RWA_VARIANT_SLOW="1")
    ways = [v["how"] for v in fast.variants]
    assert "walked" in ways[0]
    assert ways[1:] == [
        f"slow (a constant that is not a number, {n} so far)" for n in range(1, len(configs))
    ]
    assert av.SAID_SLOW.findall(fast.log) == ["a constant that is not a number"]  # once
    assert fast.pictures == slow.pictures

"""Tests for ``tools.prelink --probe-score BUNDLE_ID:IOClass=N``, on synthetic images."""

from __future__ import annotations

import json
import re
from pathlib import Path

import pytest
from prelink_fixtures import Scene, scene

from tools.prelink.__main__ import build_parser, main
from tools.prelink.closure import resolve_closure
from tools.prelink.emit import emit
from tools.prelink.errors import EmissionError
from tools.prelink.layout import PRELINK_INFO, choose_placement
from tools.prelink.macho import MachO
from tools.prelink.metadata import collection_info, prelink_entries, read_prelink_info

# The option names the IOClass a personality carries, like --drop-personality does.
PERSONALITIES = {
    "com.example.alpha": {
        "OurDisplay": {
            "IOClass": "DtvDisplay",
            "IOProviderClass": "IOResources",
            "IOProbeScore": 30000,
        },
        "TheirCPU": {"IOClass": "AppleARMCPU", "IOProviderClass": "IOService"},
        "TheirGPU": {"IOClass": "AppleGPU", "IOProviderClass": "IOService"},
    }
}


def _prepare(built: Scene):
    kernel = MachO(built.kernel)
    collection_image = MachO(built.collection)
    closure = resolve_closure(
        prelink_entries(collection_info(collection_image)), ("com.example.beta",), collection_image
    )
    placement = choose_placement(kernel, closure)
    return built, kernel, collection_image, closure, placement


def _read_info(blob: bytes) -> dict:
    """Read the ``__PRELINK_INFO`` payload back out of an image."""
    image = MachO(blob)
    segment = image.segment(PRELINK_INFO)
    return read_prelink_info(blob[segment.file_offset : segment.file_offset + segment.size])


def _entries(info: dict) -> dict[str, dict]:
    return {entry["CFBundleIdentifier"]: entry for entry in info["_PrelinkInfoDictionary"]}


def test_probe_score_poses_the_score_in_the_named_personalities_only() -> None:
    built = scene(personalities=PERSONALITIES)
    _built, kernel, collection_image, closure, placement = _prepare(built)

    emission = emit(
        kernel,
        collection_image,
        closure,
        placement,
        probe_scores=(
            ("com.example.alpha", "AppleARMCPU", 1000),
            ("com.example.alpha", "DtvDisplay", 31000),
        ),
    )
    alpha = _entries(_read_info(emission.image))["com.example.alpha"]

    assert alpha["IOKitPersonalities"]["TheirCPU"]["IOProbeScore"] == 1000
    assert isinstance(alpha["IOKitPersonalities"]["TheirCPU"]["IOProbeScore"], int)
    assert alpha["IOKitPersonalities"]["OurDisplay"]["IOProbeScore"] == 31000
    # A personality the option does not name keeps what it had, here no score at all.
    assert "IOProbeScore" not in alpha["IOKitPersonalities"]["TheirGPU"]
    # Another module's entry is untouched.
    beta = _entries(_read_info(emission.image))["com.example.beta"]
    assert "IOKitPersonalities" not in beta
    assert emission.report["probe_scores"] == [
        {
            "module": "com.example.alpha",
            "io_class": "AppleARMCPU",
            "old_score": None,
            "new_score": 1000,
        },
        {
            "module": "com.example.alpha",
            "io_class": "DtvDisplay",
            "old_score": 30000,
            "new_score": 31000,
        },
    ]


def test_probe_score_is_serialized_as_an_integer_like_apple_writes_it() -> None:
    built = scene(personalities=PERSONALITIES)
    _built, kernel, collection_image, closure, placement = _prepare(built)

    emission = emit(
        kernel,
        collection_image,
        closure,
        placement,
        probe_scores=(("com.example.alpha", "AppleARMCPU", 1000),),
    )
    image = MachO(emission.image)
    segment = image.segment(PRELINK_INFO)
    payload = emission.image[segment.file_offset : segment.file_offset + segment.size]

    assert re.search(rb"<key>IOProbeScore</key>\s*<integer>1000</integer>", payload)
    # The fixture's own score, not named by the option, is still written as an integer.
    assert re.search(rb"<key>IOProbeScore</key>\s*<integer>30000</integer>", payload)


def test_probe_score_that_matches_nothing_is_an_error() -> None:
    built = scene(personalities=PERSONALITIES)
    _built, kernel, collection_image, closure, placement = _prepare(built)

    # com.example.beta carries no personality at all.
    with pytest.raises(EmissionError, match="matches no IOKit personality"):
        emit(
            kernel,
            collection_image,
            closure,
            placement,
            probe_scores=(("com.example.beta", "AppleARMCPU", 1000),),
        )
    # The module is in the closure but the IOClass is not one of its personalities.
    with pytest.raises(EmissionError, match="matches no IOKit personality"):
        emit(
            kernel,
            collection_image,
            closure,
            placement,
            probe_scores=(("com.example.alpha", "AppleARMIODevice", 1000),),
        )
    # The module is not in the closure.
    with pytest.raises(EmissionError, match="matches no IOKit personality"):
        emit(
            kernel,
            collection_image,
            closure,
            placement,
            probe_scores=(("com.example.gamma", "AppleARMCPU", 1000),),
        )


def test_probe_score_malformed_arguments_are_refused_by_the_argument_parser() -> None:
    parser = build_parser()
    base = [
        "--kernel",
        "kernel.padded",
        "--collection",
        "collection.bin",
        "--root",
        "com.example.beta",
        "--output",
        "out.macho",
    ]

    malformed = [
        "com.example.alpha",  # no colon
        "com.example.alpha:AppleARMCPU",  # no =
        "com.example.alpha:AppleARMCPU=",  # empty N
        ":AppleARMCPU=1000",  # empty BUNDLE_ID
        "com.example.alpha:=1000",  # empty IOClass
        "com.example.alpha:AppleARMCPU=-1",  # negative N
        "com.example.alpha:AppleARMCPU=3.5",  # not an integer
        "com.example.alpha:AppleARMCPU=0x10",  # not a decimal integer
        "com.example.alpha:AppleARMCPU=1_0",  # not a plain decimal integer
    ]
    for value in malformed:
        with pytest.raises(SystemExit) as refused:
            parser.parse_args([*base, "--probe-score", value])
        assert refused.value.code == 2

    parsed = parser.parse_args(
        [
            *base,
            "--probe-score",
            "com.example.alpha:AppleARMCPU=1000",
            "--probe-score",
            "com.example.alpha:DtvDisplay=0",
        ]
    )
    assert parsed.probe_score == [
        ("com.example.alpha", "AppleARMCPU", 1000),
        ("com.example.alpha", "DtvDisplay", 0),
    ]


def test_the_command_line_sets_the_score_and_traces_it_in_the_report(tmp_path: Path) -> None:
    built = scene(personalities=PERSONALITIES)
    kernel_path = tmp_path / "kernel.padded"
    collection_path = tmp_path / "collection.bin"
    kernel_path.write_bytes(built.kernel)
    collection_path.write_bytes(built.collection)
    output = tmp_path / "kernel.prelinked"

    status = main(
        [
            "--kernel",
            str(kernel_path),
            "--collection",
            str(collection_path),
            "--root",
            "com.example.beta",
            "--output",
            str(output),
            "--probe-score",
            "com.example.alpha:AppleARMCPU=1000",
        ]
    )

    assert status == 0
    report = json.loads(output.with_suffix(".json").read_text())
    assert report["probe_scores"] == [
        {
            "module": "com.example.alpha",
            "io_class": "AppleARMCPU",
            "old_score": None,
            "new_score": 1000,
        }
    ]
    alpha = _entries(_read_info(output.read_bytes()))["com.example.alpha"]
    assert alpha["IOKitPersonalities"]["TheirCPU"]["IOProbeScore"] == 1000
    assert alpha["IOKitPersonalities"]["OurDisplay"]["IOProbeScore"] == 30000


def test_without_the_option_the_emitted_image_is_byte_for_byte_unchanged() -> None:
    built = scene(personalities=PERSONALITIES)
    _built, kernel, collection_image, closure, placement = _prepare(built)

    plain = emit(kernel, collection_image, closure, placement)
    explicit_empty = emit(kernel, collection_image, closure, placement, probe_scores=())

    assert plain.image == explicit_empty.image
    assert plain.report == explicit_empty.report
    # No --probe-score, no key: the report is the one the tool always wrote.
    assert "probe_scores" not in plain.report
    # The fixture's own score survives untouched, and no other personality gains one.
    alpha = _entries(_read_info(plain.image))["com.example.alpha"]
    assert alpha["IOKitPersonalities"]["OurDisplay"]["IOProbeScore"] == 30000
    assert "IOProbeScore" not in alpha["IOKitPersonalities"]["TheirCPU"]
    assert "IOProbeScore" not in alpha["IOKitPersonalities"]["TheirGPU"]

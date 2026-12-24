"""Read and write the ``__PRELINK_INFO`` property list of a kernel collection.

XNU reads this segment as an XML property list holding ``_PrelinkInfoDictionary`` (one entry per
kext), ``_PrelinkLinkKASLROffsets`` (the packed 32-bit pointer offsets it slides) and
``_PrelinkKCID`` (a 16-byte collection UUID).  Apple writes the addresses that do not fit a signed
64-bit integer as negative decimals -- ``-2198904799232`` is ``0xfffffe0007621f70`` -- so every
integer this module returns is normalised back to an unsigned 64-bit value, and every integer it
writes is signed the same way.

The XML is serialised here rather than with :mod:`plistlib` so that the output is byte-for-byte
reproducible: one tab of indentation per level, no trailing space in empty elements, and a NUL
terminator, which is what makes the segment readable with ``strlen`` too.
"""

from __future__ import annotations

import base64
import xml.etree.ElementTree as ET
from collections.abc import Mapping, Sequence
from typing import Any, Final

from tools.prelink.errors import CollectionError
from tools.prelink.macho import MASK_64, MachO

PRELINK_INFO_SEGMENT: Final = "__PRELINK_INFO"
PRELINK_INFO_SECTION: Final = "__info"
PRELINK_DICTIONARY_KEY: Final = "_PrelinkInfoDictionary"
PRELINK_KASLR_OFFSETS_KEY: Final = "_PrelinkLinkKASLROffsets"
PRELINK_KCID_KEY: Final = "_PrelinkKCID"
BUNDLE_IDENTIFIER_KEY: Final = "CFBundleIdentifier"
BUNDLE_LIBRARIES_KEY: Final = "OSBundleLibraries"
IOKIT_PERSONALITIES_KEY: Final = "IOKitPersonalities"
IO_CLASS_KEY: Final = "IOClass"
IO_PROBE_SCORE_KEY: Final = "IOProbeScore"
KERNEL_RESOURCE_KEY: Final = "OSKernelResource"
PRELINK_EXECUTABLE_LOAD_KEY: Final = "_PrelinkExecutableLoadAddr"
PRELINK_EXECUTABLE_SIZE_KEY: Final = "_PrelinkExecutableSize"
PRELINK_EXECUTABLE_SOURCE_KEY: Final = "_PrelinkExecutableSourceAddr"
PRELINK_KMOD_INFO_KEY: Final = "_PrelinkKmodInfo"
KCID_SIZE: Final = 16

XML_DECLARATION: Final = b'<?xml version="1.0" encoding="UTF-8"?>\n'
DOCTYPE: Final = (
    b'<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" '
    b'"http://www.apple.com/DTDs/PropertyList-1.0.dtd">\n'
)


def read_prelink_info(blob: bytes) -> dict[str, Any]:
    """Parse a ``__PRELINK_INFO`` payload into Python values.

    Integers become unsigned 64-bit values, ``data`` becomes :class:`bytes`, ``true``/``false``
    become :class:`bool`.  Anything else is refused by name.
    """
    text = blob.split(b"\0", 1)[0].strip()
    if not text:
        raise CollectionError("the __PRELINK_INFO segment is empty")
    try:
        root = ET.fromstring(text)
    except ET.ParseError as exc:
        raise CollectionError(
            f"the __PRELINK_INFO segment is not an XML property list: {exc}"
        ) from exc
    parsed = _decode_element(root)
    if not isinstance(parsed, dict):
        raise CollectionError("the __PRELINK_INFO payload is not a dictionary")
    return parsed


def _decode_element(element: ET.Element) -> Any:
    if element.tag == "plist":
        children = list(element)
        if len(children) != 1:
            raise CollectionError("a <plist> element must hold exactly one value")
        return _decode_element(children[0])
    if element.tag == "dict":
        children = list(element)
        if len(children) % 2:
            raise CollectionError("an XML dictionary has an odd number of children")
        result: dict[str, Any] = {}
        for index in range(0, len(children), 2):
            key = _decode_element(children[index])
            if not isinstance(key, str):
                raise CollectionError("an XML dictionary key is not a string")
            if key in result:
                raise CollectionError(f"an XML dictionary repeats the key {key!r}")
            result[key] = _decode_element(children[index + 1])
        return result
    if element.tag == "array":
        return [_decode_element(child) for child in element]
    if element.tag in ("key", "string"):
        return element.text or ""
    if element.tag == "integer":
        try:
            value = int((element.text or "").strip(), 0)
        except ValueError as exc:
            raise CollectionError(f"an XML integer is not a number: {element.text!r}") from exc
        return value & MASK_64 if value < 0 else value
    if element.tag == "data":
        try:
            return base64.b64decode("".join((element.text or "").split()), validate=True)
        except ValueError as exc:
            raise CollectionError("an XML data element is not base64") from exc
    if element.tag in ("true", "false"):
        return element.tag == "true"
    raise CollectionError(f"unsupported XML element <{element.tag}> in __PRELINK_INFO")


def collection_info(collection: MachO) -> dict[str, Any]:
    """Read the collection root's own ``__PRELINK_INFO`` segment."""
    found = [segment for segment in collection.segments if segment.name == PRELINK_INFO_SEGMENT]
    if len(found) != 1:
        raise CollectionError(
            f"the collection has {len(found)} {PRELINK_INFO_SEGMENT} segments, not one"
        )
    segment = found[0]
    if not segment.file_size:
        raise CollectionError(f"the collection's {PRELINK_INFO_SEGMENT} segment is empty")
    return read_prelink_info(
        collection.data[segment.file_offset : segment.file_offset + segment.file_size]
    )


def prelink_entries(info: Mapping[str, Any]) -> dict[str, dict[str, Any]]:
    """Map each ``CFBundleIdentifier`` of the collection to its info dictionary entry."""
    dictionary = info.get(PRELINK_DICTIONARY_KEY)
    if not isinstance(dictionary, list):
        raise CollectionError(f"__PRELINK_INFO has no {PRELINK_DICTIONARY_KEY} array")
    entries: dict[str, dict[str, Any]] = {}
    for element in dictionary:
        if not isinstance(element, dict):
            raise CollectionError(f"{PRELINK_DICTIONARY_KEY} holds a non-dictionary entry")
        identifier = element.get(BUNDLE_IDENTIFIER_KEY)
        if not isinstance(identifier, str) or not identifier:
            raise CollectionError(f"an entry of {PRELINK_DICTIONARY_KEY} has no identifier")
        if identifier in entries:
            raise CollectionError(f"__PRELINK_INFO declares {identifier} twice")
        entries[identifier] = element
    return entries


def write_prelink_info(info: Mapping[str, Any]) -> bytes:
    """Serialise ``info`` as an XML property list followed by a NUL."""
    root = ET.Element("plist", {"version": "1.0"})
    _encode_element(root, dict(info))
    ET.indent(root, "\t")
    body = ET.tostring(root, encoding="utf-8")
    if not body.endswith(b"\n"):
        body += b"\n"
    # Apple writes empty elements closed without a space, and XNU reads the segment as a C string,
    # so the payload ends with a NUL.
    return XML_DECLARATION + DOCTYPE + body.replace(b" />", b"/>") + b"\0"


def _encode_element(parent: ET.Element, value: Any) -> None:
    if isinstance(value, bool):
        ET.SubElement(parent, "true" if value else "false")
    elif isinstance(value, int):
        element = ET.SubElement(parent, "integer")
        element.text = str(value if value < 1 << 63 else value - (1 << 64))
    elif isinstance(value, str):
        ET.SubElement(parent, "string").text = value
    elif isinstance(value, (bytes, bytearray)):
        ET.SubElement(parent, "data").text = base64.b64encode(bytes(value)).decode()
    elif isinstance(value, Mapping):
        element = ET.SubElement(parent, "dict")
        for key, child in value.items():
            if not isinstance(key, str):
                raise CollectionError(f"prelink info key {key!r} is not a string")
            ET.SubElement(element, "key").text = key
            _encode_element(element, child)
    elif isinstance(value, Sequence):
        element = ET.SubElement(parent, "array")
        for child in value:
            _encode_element(element, child)
    else:
        raise CollectionError(f"cannot serialise {type(value).__name__} into __PRELINK_INFO")


def kaslr_offsets(sites: Sequence[int]) -> bytes:
    """Pack pointer sites the way ``_PrelinkLinkKASLROffsets`` expects: count, then uint32s."""
    packed = bytearray(len(sites) * 4 + 4)
    packed[0:4] = len(sites).to_bytes(4, "little")
    for index, offset in enumerate(sites):
        if not 0 <= offset <= 0xFFFFFFFF:
            raise CollectionError(f"pointer offset {offset:#x} does not fit the 32-bit table")
        packed[4 + 4 * index : 8 + 4 * index] = offset.to_bytes(4, "little")
    return bytes(packed)


def unpack_kaslr_offsets(blob: bytes) -> tuple[int, ...]:
    """Inverse of :func:`kaslr_offsets`, for re-reading an emitted image."""
    if len(blob) < 4:
        raise CollectionError("_PrelinkLinkKASLROffsets is shorter than its count")
    count = int.from_bytes(blob[0:4], "little")
    if len(blob) != 4 + 4 * count:
        raise CollectionError(
            f"_PrelinkLinkKASLROffsets declares {count} offsets but is {len(blob)} bytes"
        )
    return tuple(
        int.from_bytes(blob[4 + 4 * index : 8 + 4 * index], "little") for index in range(count)
    )


__all__ = [
    "BUNDLE_IDENTIFIER_KEY",
    "BUNDLE_LIBRARIES_KEY",
    "KCID_SIZE",
    "KERNEL_RESOURCE_KEY",
    "PRELINK_DICTIONARY_KEY",
    "PRELINK_EXECUTABLE_LOAD_KEY",
    "PRELINK_EXECUTABLE_SIZE_KEY",
    "PRELINK_EXECUTABLE_SOURCE_KEY",
    "PRELINK_INFO_SEGMENT",
    "PRELINK_KASLR_OFFSETS_KEY",
    "PRELINK_KCID_KEY",
    "PRELINK_KMOD_INFO_KEY",
    "collection_info",
    "kaslr_offsets",
    "prelink_entries",
    "read_prelink_info",
    "unpack_kaslr_offsets",
    "write_prelink_info",
]

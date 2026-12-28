"""What keys type a character on macOS's own keyboard layouts, ``fr`` and ``us``.

``fr`` is macOS's own ``com.apple.keylayout.French``: not the PC one, not "French - PC".
``us`` is ``com.apple.keylayout.US``. For every printable ASCII character, é è à ç ù ° § € and
the French letters with their accents, a table gives the strokes that type it: one
``(modifiers, usage)`` per stroke, the modifier bits of a USB boot keyboard report (2 shift,
4 alt) and a HID usage of page 7. A dead key is one stroke and the key that follows it another:
``^`` on ``fr`` is the dead circumflex, then space.

The tables were made by a program kept out of the repository (the bench author's scratch
folder), which asks macOS itself (run on macOS 27.0.1): ``TISCreateInputSourceList`` with
``includeAllInstalled`` and the input source ID finds the layout;
``TISGetInputSourceProperty(kTISPropertyUnicodeKeyLayoutData)`` gives its ``UCKeyboardLayout``;
``UCKeyTranslate`` with ``kUCKeyActionDisplay``, keyboard type 40 (ANSI) and a modifier state
that is the high byte of the flags (shift 0x02, option 0x08) says what each virtual key of the
main block types alone, shifted, with option and with both. A key that leaves a dead state is
then followed by every key again (the top bit of the state says the composition worked) and by
space. Where several keys type one character, the one with the fewest modifiers was kept (none,
shift, option, both). The virtual key codes of Events.h became HID usages as an ANSI keyboard
maps them, so on ``fr`` ``@`` is option + the `` ` `` key: the key that types ``@`` on a French
ISO keyboard has no HID usage. The DUT must see its virtual keyboard as ANSI for these tables.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

# (modifier bits: 2 shift, 4 alt; HID usage, page 7)
Stroke = tuple[int, int]

# fmt: off
# fr: macOS's own French layout. The letters of the home row are shifted: a is where q is on US.
FRENCH: dict[str, tuple[Stroke, ...]] = {
    ' ': ((0, 0x2c),), '!': ((0, 0x25),), '"': ((0, 0x20),), '#': ((6, 0x31),),
    '$': ((0, 0x30),), '%': ((2, 0x34),), '&': ((0, 0x1e),), "'": ((0, 0x21),),
    '(': ((0, 0x22),), ')': ((0, 0x2d),), '*': ((2, 0x30),), '+': ((2, 0x38),),
    ',': ((0, 0x10),), '-': ((0, 0x2e),), '.': ((2, 0x36),), '/': ((2, 0x37),),
    '0': ((2, 0x27),), '1': ((2, 0x1e),), '2': ((2, 0x1f),), '3': ((2, 0x20),),
    '4': ((2, 0x21),), '5': ((2, 0x22),), '6': ((2, 0x23),), '7': ((2, 0x24),),
    '8': ((2, 0x25),), '9': ((2, 0x26),), ':': ((0, 0x37),), ';': ((0, 0x36),),
    '<': ((0, 0x35),), '=': ((0, 0x38),), '>': ((2, 0x35),), '?': ((2, 0x10),),
    '@': ((4, 0x31),), 'A': ((2, 0x14),), 'B': ((2, 0x05),), 'C': ((2, 0x06),),
    'D': ((2, 0x07),), 'E': ((2, 0x08),), 'F': ((2, 0x09),), 'G': ((2, 0x0a),),
    'H': ((2, 0x0b),), 'I': ((2, 0x0c),), 'J': ((2, 0x0d),), 'K': ((2, 0x0e),),
    'L': ((2, 0x0f),), 'M': ((2, 0x33),), 'N': ((2, 0x11),), 'O': ((2, 0x12),),
    'P': ((2, 0x13),), 'Q': ((2, 0x04),), 'R': ((2, 0x15),), 'S': ((2, 0x16),),
    'T': ((2, 0x17),), 'U': ((2, 0x18),), 'V': ((2, 0x19),), 'W': ((2, 0x1d),),
    'X': ((2, 0x1b),), 'Y': ((2, 0x1c),), 'Z': ((2, 0x1a),), '[': ((6, 0x22),),
    '\\': ((6, 0x37),), ']': ((6, 0x2d),), '^': ((0, 0x2f), (0, 0x2c),),
    '_': ((2, 0x2e),), '`': ((0, 0x31), (0, 0x2c),), 'a': ((0, 0x14),),
    'b': ((0, 0x05),), 'c': ((0, 0x06),), 'd': ((0, 0x07),), 'e': ((0, 0x08),),
    'f': ((0, 0x09),), 'g': ((0, 0x0a),), 'h': ((0, 0x0b),), 'i': ((0, 0x0c),),
    'j': ((0, 0x0d),), 'k': ((0, 0x0e),), 'l': ((0, 0x0f),), 'm': ((0, 0x33),),
    'n': ((0, 0x11),), 'o': ((0, 0x12),), 'p': ((0, 0x13),), 'q': ((0, 0x04),),
    'r': ((0, 0x15),), 's': ((0, 0x16),), 't': ((0, 0x17),), 'u': ((0, 0x18),),
    'v': ((0, 0x19),), 'w': ((0, 0x1d),), 'x': ((0, 0x1b),), 'y': ((0, 0x1c),),
    'z': ((0, 0x1a),), '{': ((4, 0x22),), '|': ((6, 0x0f),), '}': ((4, 0x2d),),
    '~': ((4, 0x11), (0, 0x2c),), 'à': ((0, 0x27),), 'â': ((0, 0x2f), (0, 0x14),),
    'ç': ((0, 0x26),), 'é': ((0, 0x1f),), 'è': ((0, 0x24),), 'ê': ((4, 0x08),),
    'ë': ((4, 0x1f),), 'î': ((4, 0x0c),), 'ï': ((6, 0x0c),), 'ô': ((4, 0x2f),),
    'ö': ((2, 0x2f), (0, 0x12),), 'ù': ((0, 0x34),), 'û': ((0, 0x2f), (0, 0x18),),
    'ü': ((2, 0x2f), (0, 0x18),), 'ÿ': ((2, 0x2f), (0, 0x1c),), 'œ': ((4, 0x12),),
    'æ': ((4, 0x14),), 'À': ((0, 0x31), (2, 0x14),), 'Â': ((4, 0x1a),),
    'Ç': ((4, 0x26),), 'É': ((6, 0x1e), (2, 0x08),), 'È': ((4, 0x0e),),
    'Ê': ((6, 0x08),), 'Ë': ((6, 0x0e),), 'Î': ((6, 0x0b),), 'Ï': ((4, 0x0d),),
    'Ô': ((6, 0x2f),), 'Ö': ((2, 0x2f), (2, 0x12),), 'Ù': ((4, 0x34),),
    'Û': ((6, 0x25),), 'Ü': ((2, 0x2f), (2, 0x18),), 'Ÿ': ((6, 0x1c),),
    'Œ': ((6, 0x12),), 'Æ': ((6, 0x14),), '°': ((2, 0x2d),), '§': ((0, 0x23),),
    '€': ((4, 0x30),),
}

# us
US: dict[str, tuple[Stroke, ...]] = {
    ' ': ((0, 0x2c),), '!': ((2, 0x1e),), '"': ((2, 0x34),), '#': ((2, 0x20),),
    '$': ((2, 0x21),), '%': ((2, 0x22),), '&': ((2, 0x24),), "'": ((0, 0x34),),
    '(': ((2, 0x26),), ')': ((2, 0x27),), '*': ((2, 0x25),), '+': ((2, 0x2e),),
    ',': ((0, 0x36),), '-': ((0, 0x2d),), '.': ((0, 0x37),), '/': ((0, 0x38),),
    '0': ((0, 0x27),), '1': ((0, 0x1e),), '2': ((0, 0x1f),), '3': ((0, 0x20),),
    '4': ((0, 0x21),), '5': ((0, 0x22),), '6': ((0, 0x23),), '7': ((0, 0x24),),
    '8': ((0, 0x25),), '9': ((0, 0x26),), ':': ((2, 0x33),), ';': ((0, 0x33),),
    '<': ((2, 0x36),), '=': ((0, 0x2e),), '>': ((2, 0x37),), '?': ((2, 0x38),),
    '@': ((2, 0x1f),), 'A': ((2, 0x04),), 'B': ((2, 0x05),), 'C': ((2, 0x06),),
    'D': ((2, 0x07),), 'E': ((2, 0x08),), 'F': ((2, 0x09),), 'G': ((2, 0x0a),),
    'H': ((2, 0x0b),), 'I': ((2, 0x0c),), 'J': ((2, 0x0d),), 'K': ((2, 0x0e),),
    'L': ((2, 0x0f),), 'M': ((2, 0x10),), 'N': ((2, 0x11),), 'O': ((2, 0x12),),
    'P': ((2, 0x13),), 'Q': ((2, 0x14),), 'R': ((2, 0x15),), 'S': ((2, 0x16),),
    'T': ((2, 0x17),), 'U': ((2, 0x18),), 'V': ((2, 0x19),), 'W': ((2, 0x1a),),
    'X': ((2, 0x1b),), 'Y': ((2, 0x1c),), 'Z': ((2, 0x1d),), '[': ((0, 0x2f),),
    '\\': ((0, 0x31),), ']': ((0, 0x30),), '^': ((2, 0x23),), '_': ((2, 0x2d),),
    '`': ((0, 0x35),), 'a': ((0, 0x04),), 'b': ((0, 0x05),), 'c': ((0, 0x06),),
    'd': ((0, 0x07),), 'e': ((0, 0x08),), 'f': ((0, 0x09),), 'g': ((0, 0x0a),),
    'h': ((0, 0x0b),), 'i': ((0, 0x0c),), 'j': ((0, 0x0d),), 'k': ((0, 0x0e),),
    'l': ((0, 0x0f),), 'm': ((0, 0x10),), 'n': ((0, 0x11),), 'o': ((0, 0x12),),
    'p': ((0, 0x13),), 'q': ((0, 0x14),), 'r': ((0, 0x15),), 's': ((0, 0x16),),
    't': ((0, 0x17),), 'u': ((0, 0x18),), 'v': ((0, 0x19),), 'w': ((0, 0x1a),),
    'x': ((0, 0x1b),), 'y': ((0, 0x1c),), 'z': ((0, 0x1d),), '{': ((2, 0x2f),),
    '|': ((2, 0x31),), '}': ((2, 0x30),), '~': ((2, 0x35),),
    'à': ((4, 0x35), (0, 0x04),), 'â': ((4, 0x0c), (0, 0x04),), 'ç': ((4, 0x06),),
    'é': ((4, 0x08), (0, 0x08),), 'è': ((4, 0x35), (0, 0x08),),
    'ê': ((4, 0x0c), (0, 0x08),), 'ë': ((4, 0x18), (0, 0x08),),
    'î': ((4, 0x0c), (0, 0x0c),), 'ï': ((4, 0x18), (0, 0x0c),),
    'ô': ((4, 0x0c), (0, 0x12),), 'ö': ((4, 0x18), (0, 0x12),),
    'ù': ((4, 0x35), (0, 0x18),), 'û': ((4, 0x0c), (0, 0x18),),
    'ü': ((4, 0x18), (0, 0x18),), 'ÿ': ((4, 0x18), (0, 0x1c),), 'œ': ((4, 0x14),),
    'æ': ((4, 0x34),), 'À': ((4, 0x35), (2, 0x04),), 'Â': ((6, 0x10),),
    'Ç': ((6, 0x06),), 'É': ((4, 0x08), (2, 0x08),), 'È': ((4, 0x35), (2, 0x08),),
    'Ê': ((4, 0x0c), (2, 0x08),), 'Ë': ((4, 0x18), (2, 0x08),), 'Î': ((6, 0x07),),
    'Ï': ((6, 0x09),), 'Ô': ((6, 0x0d),), 'Ö': ((4, 0x18), (2, 0x12),),
    'Ù': ((4, 0x35), (2, 0x18),), 'Û': ((4, 0x0c), (2, 0x18),),
    'Ü': ((4, 0x18), (2, 0x18),), 'Ÿ': ((4, 0x18), (2, 0x1c),), 'Œ': ((6, 0x14),),
    'Æ': ((6, 0x34),), '°': ((6, 0x25),), '§': ((4, 0x23),), '€': ((6, 0x1f),),
}
# fmt: on

LAYOUTS: dict[str, dict[str, tuple[Stroke, ...]]] = {"fr": FRENCH, "us": US}

# The keys that type no character: name on the ``key`` action -> HID usage (page 7). The number
# of a function key is its own (F1 is 0x3A, F13 is 0x68); the keypad is left out.
KEYS: dict[str, int] = {
    "return": 0x28,
    "enter": 0x28,
    "esc": 0x29,
    "escape": 0x29,
    "backspace": 0x2A,
    "tab": 0x2B,
    "space": 0x2C,
    "capslock": 0x39,
    **{f"f{n}": 0x3A + n - 1 for n in range(1, 13)},
    **{f"f{n}": 0x68 + n - 13 for n in range(13, 21)},
    "printscreen": 0x46,
    "scrolllock": 0x47,
    "pause": 0x48,
    "insert": 0x49,
    "home": 0x4A,
    "pageup": 0x4B,
    "forwarddelete": 0x4C,
    "end": 0x4D,
    "pagedown": 0x4E,
    "right": 0x4F,
    "left": 0x50,
    "down": 0x51,
    "up": 0x52,
    "help": 0x75,
}

"""Write APFS containers in plain files, with Python alone: on Linux and Windows too.

A port of Project Malum's reader and writer (``apfs_read.py``, ``apfs_files.py``,
``apfs_tree.py``, ``apfs_space.py``, ``apfs_write.py``;
https://github.com/Cam396/ProjectMalum, commit ``add7cab``), MIT, Copyright (c) 2026 cam396.
Changed here: the blocks come from and go to a file object rather than to a file descriptor
(no ``os.pread``, which Windows has not); the checksum, the constants and the small editor of a
finished container are those of ``tools.installer.apfs`` rather than a second copy; the date and
the UUIDs are given, never taken from the clock; a volume is written as macOS 27.2.1 writes one:
case-insensitive, names folded to their decomposed form, not encrypted, no snapshot.

What each module holds:

- :mod:`.read`: the newest checkpoint of a container, its object map, a volume's records and
  extents, and the blocks a container says are in use;
- :mod:`.files`: a file of a volume on its way in or out, and a tree of them;
- :mod:`.tree`: B-trees written from sorted records, or changed in a few records;
- :mod:`.write`: a container: new volumes, a volume adopted from a copy at the start, the
  space manager and the checkpoint.

Written from Apple's *Apple File System Reference*, and compared with what ``newfs_apfs``
(3288.1.3) and ``diskutil`` of macOS 27.0.1 wrote in a container of their own: the sizes of the
checkpoint areas, the limits of the free queues, the form of every record.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

"""The image of a card of this project: a master boot record, a FAT boot volume, a root.

The kernel reads its root from a primary entry of the master boot record
(``rd=disk0sN``, ``bsd/dev/dtv_disk.c``), and the firmware of the Pi reads the
loader and the payload from the FAT volume that entry 1 names. Both are written
here, with nothing of Apple in it: the tree and the dyld shared cache that make
``p2`` come from outside the repository, as inputs.
"""

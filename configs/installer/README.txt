darwin-pi5 installer kit
========================

What this is: a kernel built from Apple's published XNU source, drivers for the Raspberry Pi 5, and a
program that makes, on your own Apple silicon Mac and from your own macOS restore image, a disk
that starts macOS 27.2.1 on a Raspberry Pi 5. Nothing of Apple's macOS is in this kit.
On a computer with Linux it does it too, which is new and less tried; the code for Windows was
never tried on one. Read "On Linux or on Windows" in docs/install.md first.

There is an application with a window that does the same (darwin-pi5 Installer, on the page of the
releases). This kit is for the Terminal.

It is a beta, tried on one Raspberry Pi 5 with 4 GB. Use a drive and a Pi with nothing on them that you need.

    ./darwin-pi5-install doctor          what is missing on this computer
    ./darwin-pi5-install ipsw            find or download the restore image
    ./darwin-pi5-install image           make the disk image (asks for the account)
    ./darwin-pi5-install verify FILE     check an image
    ./darwin-pi5-install list-drives     the drives that may be written
    ./darwin-pi5-install write FILE      write it on one of them

Add --dry-run to any of them to see what it would do. docs/install.md is the whole guide.

MANIFEST.json has the SHA-256, the licence and the origin of each file. LICENSE, LICENSE.APSL, NOTICE,
THIRD_PARTY_LICENSES.md and licences/ are the licences. The source of the kernel, its changes and
everything else is at https://github.com/elkir0/darwin-pi5, at the commit that the manifest names.

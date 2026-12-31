This is the start partition of an experimental disk: macOS on a Raspberry Pi 5
==============================================================================

It was made by darwin-pi5-install, from the restore image that its owner has.
https://github.com/elkir0/darwin-pi5

  config.txt            what the Pi's firmware reads; the way to start is chosen there
  kernel8.img           the loader of darwin-pi5
  payload.bin           the kernel and what goes with it, open profile
  payload-strict.bin    the same, the system's files protected, strict profile
  nvram.bin             the settings macOS keeps in NVRAM: macOS writes it, do not edit it
  bcm2712-rpi-5-b.dtb   the description of the board (Raspberry Pi)
  install.json          what this disk was made from

To change the way to start, edit config.txt and move the "#" to the other of its first two lines.

The other partitions are macOS's own (APFS). Do not share this disk or an image of it: it holds
Apple's software, whose licence does not allow it, and the account of its owner.

Experimental, without any warranty. Not affiliated with Apple or with Raspberry Pi.

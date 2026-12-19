# tools/init: the first userland of a DarwinTV kernel, and the image it boots from.
#
#   make -C tools/init               builds dtv-init, a freestanding arm64 Mach-O executable
#   make -C tools/init all           also builds launchd and the programs of /bin, the same way
#   make -C tools/init rootfs.img    a FAT image of them: launchd is /sbin/launchd (mkrootfs.sh)
#   make -C tools/init root-hfs.img  the same tree on a case-sensitive HFS+ volume of 16 MB
#                                    (mkhfsroot.sh; a payload over 64 MiB is not carried
#                                    by QEMU's -initrd),
#                                    for a kernel prelinked with Apple's HFS+ from the kernelcache
#   make -C tools/init clean
#
# Needs Xcode's clang and ld only; the images also need macOS's hdiutil and diskutil.
# The executable is built for the iOS platform, the one the kernel is built for
# (scripts/build-xnu.sh: PLATFORM=iPhoneOS), and for no minimum OS lower than the
# SDK: these programs call the kernel, nothing else.  -Wl,-adhoc_codesign: the
# linker signs it ad hoc (it does not by itself for a static executable without
# libSystem).
#
# init.c is alone, with the entry point of dtv_start.S and without dtv.c: it is
# the RAM disk of a payload that has no file system (tools/payload pack --ramdisk
# tools/init/dtv-init).  The others share dtv.c and the same entry point, and
# live on a FAT image.

SDKVERSION ?= $(shell xcrun -sdk iphoneos -show-sdk-version)
SDKROOT ?= $(shell xcrun -sdk iphoneos -show-sdk-path)
CC ?= xcrun clang

CFLAGS = -target arm64-apple-ios$(SDKVERSION) -isysroot $(SDKROOT) -O2 -Wall -Wextra -Werror \
	-ffreestanding -fno-builtin -fno-stack-protector -fno-common
LDFLAGS = -nostdlib -static -Wl,-adhoc_codesign -Wl,-map,$@.map

# The first target is the one `make` builds here: the RAM disk of the bare payload.
dtv-init: init.c dtv_start.S
	$(CC) $(CFLAGS) -Wl,-e,_start $(LDFLAGS) -o $@ $^

# The programs of the image: each its own source, the runtime of dtv.c, the entry
# point of dtv_start.S.
PROGRAMS = launchd dtv-echo dtv-fork dtv-exec dtv-page dtv-pipe dtv-pthread dtv-sh dtv-trap dtv-sysctl

$(PROGRAMS): dtv.h dtv.c dtv_start.S
	$(CC) $(CFLAGS) -Wl,-e,_start $(LDFLAGS) -o $@ $(filter %.c %.S, $^)

launchd: launchd.c
dtv-echo: echo.c
dtv-fork: fork.c
dtv-exec: exec.c
dtv-page: page.c
dtv-pipe: pipe.c
dtv-pthread: pthread.c dtv_pthread.c dtv_pthread.S dtv_pthread.h
dtv-sh: sh.c
# dtv-trap executes the RCpc accesses (ldapur/stlur, FEAT_LRCPC2, ARMv8.4), which the
# default target of the SDK's clang does not assemble: -march=armv8.4-a is for that
# instruction class only, and the program uses no atomics or vector code of it.
dtv-trap: CFLAGS += -march=armv8.4-a
dtv-trap: trap.c
# The counters of the kernel (dtv.disk.*), for the estimate of a card's boot.
dtv-sysctl: sysctl.c

# The program that answers launchd's mount boot tasks (Q70): the macOS route's
# base root carries it as /sbin/mount, beside Apple's mount renamed
# /sbin/mount.real (the stand-in register of docs/patches.md).  It is not in the
# images of this directory.  On DarwinTV's root, the first boot task, Apple's
# fsck, passed by itself ("not booting main or diagnostic OS. Skipping fsck on
# OS container") and stayed.
#
# launchd reads the identifier of the signature of each boot task and stops the
# machine when it is not Apple's: `code signing identity mismatch for a boot-task
# (fsck, /sbin/fsck) observed=dtv-shim-fsck expected=com.apple.fsck`
# (logs/qemu_20261207-s4q-a2-disk-shims.log).  So the program is signed ad hoc
# again, under the identifier of Apple's mount, whose path it takes.
SHIM = dtv-shim-mount
CODESIGN ?= codesign

$(SHIM): dtv.h dtv.c dtv_start.S
	$(CC) $(CFLAGS) -Wl,-e,_start $(LDFLAGS) -o $@ $(filter %.c %.S, $^)
	$(CODESIGN) -f -s - -i com.apple.$(patsubst dtv-shim-%,%,$@) $@

dtv-shim-mount: shim_mount.c

shim: $(SHIM)

all: dtv-init $(PROGRAMS)

# The tree of the images: /sbin/launchd and the programs, with the directories the kernel
# mounts on or needs (devfs at /dev).  The root is read-only, and neither FAT nor an HFS+
# volume made as a plain user keeps the permissions a tvOS root needs.
ROOTFS = rootfs
$(ROOTFS).tree: dtv-init $(PROGRAMS)
	rm -rf $(ROOTFS)
	mkdir $(ROOTFS) $(ROOTFS)/sbin $(ROOTFS)/bin $(ROOTFS)/dev $(ROOTFS)/etc $(ROOTFS)/tmp
	cp launchd $(ROOTFS)/sbin/launchd
	cp dtv-init dtv-echo dtv-fork dtv-exec dtv-page dtv-pipe dtv-pthread dtv-sh \
		$(ROOTFS)/bin
	touch $@

# The FAT image: msdosfs mounts it, before any file system that came as a kext.
rootfs.img: mkrootfs.sh $(ROOTFS).tree
	./mkrootfs.sh -s 16m -o $@ $(ROOTFS)

# The HFS+ volume: Apple's HFS+ mounts it where it is prelinked (mkhfsroot.sh).
root-hfs.img: mkhfsroot.sh $(ROOTFS).tree
	./mkhfsroot.sh -s 16m -o $@ $(ROOTFS)

clean:
	rm -f dtv-init dtv-echo dtv-fork dtv-exec dtv-page dtv-pipe dtv-pthread dtv-sh launchd \
		$(SHIM) \
		*.map
	rm -rf $(ROOTFS) rootfs.img root-hfs.img $(ROOTFS).tree

.PHONY: all clean shim

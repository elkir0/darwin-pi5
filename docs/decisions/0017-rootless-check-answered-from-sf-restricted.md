# ADR 0017 — macOS's rootless check answered from `SF_RESTRICTED` alone, in the kernel variant, until the real Sandbox policy is loaded

- **Status:** accepted (2026-12-11, the author: "Variante fidèle (SF_RESTRICTED)", the answer to Q109)
- **Date:** 2026-12-11
- **Deciders:** the author; written by Claude (Opus 5.5)

## Context

On the macOS 13.5 route past the `EndpointSecurity` boot task (ADR 0015), `launchd` refuses the event
streams of sixteen services (`Non-system service tried to claim event stream`), `notifyd` dies on
`BUG IN LIBNOTIFY` every ten seconds, and every process that reaches `libsystem_notify` blocks, `WindowServer`
first (`docs/research/2026-12-11-m5-macos-beyond-endpointsecurity.md`, wall 5; Q109).

What `launchd` asks is `rootless_check_trusted_fd` on the service's plist. `libsystem_sandbox` 13.5 answers it in
two ways (`rootless_check_trusted_internal`, read in the shared cache):

1. a `getattrlist` of the volume: a root volume (`MNT_ROOTFS`) that is *sealed* is trusted without asking;
2. otherwise `__mac_syscall("Sandbox", 2, …)` with the operation `file-write-data` and the file (a path, or a
   descriptor): the `Sandbox` policy writes 1 into the result for a trusted file.

Our kernel loads no `Sandbox` kext (it is in the closure that stops at the kernel FIPS self-test, Q110). It
registers a policy of its own under that name (`bsd/kern/amfi_static.c`, patch 0048, from the tvOS route) that
accepts every operation and writes nothing: the result stays 0 and every file is "not trusted". (M5 first read
the probe's `errno 78` as the call's answer; the probe printed a stale `errno`, the call succeeds.) The shortcuts that were refused in M5 each turned a security subsystem
down: a sealed volume claimed for a volume that is not, a SIP configuration that makes files trusted, an
answer of ours that says yes to everything. The author chose the *faithful* one.

## Decision

1. In the kernel built for macOS's userland (`DTV_KEXT_ABI_MACOSX=1`, `DARWIN_TV_KEXT_ABI_MACOSX`), the policy
   `Sandbox` of `bsd/kern/amfi_static.c` hands call 2 to `dtv_rootless_syscall` (`security/mac_dtv_rootless.c`,
   patch 0101): the result is 1 for a file that carries
   `SF_RESTRICTED` (the BSD flag SIP sets on Apple's files), 0 for any other, and nothing else is looked at — no
   path rule, no entitlement, no volume rule, no `com.apple.rootless` attribute. Any other call number, any
   other operation or subject fails, and the other calls keep the stub's answers.
2. It answers a question; it enforces nothing, and it makes no subsystem permissive: AMFI and Sandbox stay
   unloaded, a restricted file stays as writable as it was.
3. The flag is set on the image by the recipe, **offline**, in the image's catalog
   (`tools.rootimage.restrict`, `scripts/mkroot-macos.sh --restrict-system`): `/System`, `/bin`, `/sbin`, `/usr`
   except `/usr/local`. The Mac cannot set it with `chflags` without `sudo`. The files of ours laid under those
   trees (the probe and report daemons of `configs/macos-root`) are flagged with them; that is what a sealed
   system volume would do too.
4. Visible: the kernel prints `dtv: Sandbox rootless check answered from SF_RESTRICTED alone (ADR 0017)` on the
   first call; the image carries `/private/etc/dtv-rootless-sf-restricted`; the fingerprint says
   `rootless SF_RESTRICTED: set on the system tree (ADR 0017)` or `not set`; the note and every boot log of a measure
   that uses it name the ADR.
5. One switch: build the image without `--restrict-system` (nothing is trusted, the answer is "no" as before)
   or boot with `dtv_rootless_sf=0` (the kernel then answers as the stub did, writing nothing). The default kernel build, the
   tvOS route and the exported symbols are untouched: the file compiles to nothing outside the variant.

## Consequences

- It is still a stand-in for part of one policy, said as such. It gives the macOS root what a sealed system
  volume gives it, a `launchd` that treats Apple's services as system services, and nothing the real policy
  does besides.
- When the real `Sandbox` is loaded (road a′, after Q110), it replaces the stub of `amfi_static.c` and this code
  with it, and the flag edit of the image goes too.
  **Exit criterion:** road (a′) works to a desktop.
- A file of Apple's with `SF_RESTRICTED` in the image cannot be told apart by `launchd` from a file SIP
  protects: that is intended, the image is the author's own and it is a local development image.

## Note on the number

The author's decision was given as "ADR 0016" in the mission that followed; 0016 was already the repository
split (`0016-a-repository-for-the-macos-route.md`), so this record is 0017.

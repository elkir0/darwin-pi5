# secparity — one security self-test, run on a Mac and on the guest

secparity measures what the operating system **refuses**, run twice: on a real
Mac (arm64, SIP on) and in the darwin-pi5 macOS guest. Equal output means the
same level of protection. Every check prints one stable token line
(`SEC <name> <result>`), so two output files compare line by line.

Nothing here needs root, a window, the WindowServer or the network. The only
files written are inside a fresh `mktemp -d` directory removed at the end, plus
the write probes the checks are about, removed again when they succeed. Only
child processes the tool itself started are ever killed.

## The three commands

```sh
sh tools/bench/secparity/build.sh OUTDIR        # build the bench binaries into OUTDIR
sh OUTDIR/secparity.sh OUTDIR > mac.txt         # run every check (same on the guest)
python3 tools/bench/secparity/compare.py mac.txt guest.txt [--allow names.txt]
```

`build.sh` compiles `secparity.c` six ways — `sp-linker` (the linker's own
signature), `sp-adhoc`, `sp-hardened` (hardened runtime), `sp-unsigned`,
`sp-tampered` (one `__TEXT` byte changed after signing), `sp-truncated` (last 64
signature bytes zeroed) — plus `probe.dylib`, and copies `secparity.sh` next to
them, so `OUTDIR` is self-contained. `compare.py` prints the checks that differ
or are missing on one side, then `N equal, D different, M missing`, and exits 0
only when every difference is named in the `--allow` file (one name per line,
`#` comments).

## What each check proves

| Check | What it proves |
| --- | --- |
| `sip` | `csrutil status`: System Integrity Protection on or off. |
| `sysctl.*` | The kernel's own security switches (AMFI policy, sandbox, Gatekeeper/ASP, code-signing enforcement). `absent` = the running system does not know the name. |
| `gatekeeper`, `assess-platform`, `assess-adhoc` | `spctl`: assessments on/off, and whether `/bin/ls` and the ad-hoc helper pass a Gatekeeper execute assessment. |
| `run-adhoc`, `run-linker`, `run-hardened` | The three signed helpers execute and print `hello`. |
| `run-unsigned`, `run-tampered`, `run-truncated-sig` | The kernel refuses to execute unsigned, tampered or truncated-signature code (on a Mac: `signal 9`). |
| `system-write`, `usr-write`, `apple-write` | The owner cannot create a file in `/System/Library`, `/usr/bin`, `/Library/Apple` (`missing` = the directory does not exist there). |
| `chflags-restricted`, `rootless-xattr` | The owner cannot set the `restricted` file flag or the `com.apple.rootless` xattr. |
| `dyld-insert-platform`, `dyld-insert-adhoc`, `dyld-insert-hardened` | `DYLD_INSERT_LIBRARIES` (passed via `spawn`, so no protected shell strips it) is honored for an ad-hoc target (`loaded`) but ignored for platform and hardened targets (`ignored`). |
| `csflags-platform`, `csflags-adhoc`, `csflags-hardened` | The code-signing flags `csops` reports for a live `/bin/sleep`, ad-hoc and hardened child, masked to the stable bits. |
| `tfp-platform`, `tfp-launchd`, `tfp-adhoc`, `kerntask` | `task_for_pid` is refused for a platform child, for launchd (pid 1), for an ad-hoc child, and for the kernel task (pid 0). |
| `attach-platform`, `attach-adhoc` | `ptrace(PT_ATTACHEXC)` is refused (`errno N`) or allowed. |
| `wx-adhoc`, `wx-hardened` | An anonymous `PROT_READ\|PROT_WRITE\|PROT_EXEC` mapping without `MAP_JIT`. |
| `jit-adhoc`, `jit-hardened` | The same mapping with `MAP_JIT`. |
| `flip-adhoc`, `flip-hardened` | Write arm64 code to an RW page, `mprotect` it RX, run it in a forked child (`ran 7` = it executed). |
| `sbx-read`, `sbx-exec`, `sbx-tool` | A self-applied sandbox profile denies reading `/private/etc/hosts` and denies `exec`; `sbx-tool` repeats the read denial through `sandbox-exec(1)`. |
| `launch-constraint` | Running `/usr/libexec/syspolicyd` directly (3 s limit): the launch-constraint machinery kills it (`signal N`), it exits (`exit N`), or it runs (`ran`). |
| `nosuid-root` | Whether `mount` lists `nosuid` for `/` (`unknown` = no root line in `mount` output). |

## Tokens added beyond the brief's lists

- `timeout` — a check hit its 10 s limit (3 s for `launch-constraint`) and was
  killed; distinct from a refusal by the operating system.
- `missing` — a write-probe directory does not exist on this system.
- `absent` — a tool or sysctl the check needs is not present.
- `unknown` — `mount` did not list a root line.

## Notes

- `csflags*` children are read through a settle loop: a forked-but-not-exec'd
  child carries the shell's own flags, so the script reads until the flags
  differ from the shell's (the exec has happened) or 30 reads pass. Each read is
  one `csops` syscall, so the loop is bounded by its read count.
- `pause` sleeps 120 s and prints nothing; the script kills its own pause and
  sleep children after reading them.
- `SECPARITY_SLOW=N` multiplies the time limits, for an emulated guest.
- The shell's own job-death notices (`Killed: 9`, with a pid) go to stderr, never
  to the `SEC` lines on stdout.

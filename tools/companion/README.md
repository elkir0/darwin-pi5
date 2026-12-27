# Pi Companion

A small application for the Pi's desktop: it wakes the services of macOS that darwin-pi5 puts to rest, or puts them back, in two
clicks and a restart.

darwin-pi5 tells `launchd` not to start some forty services that can do nothing on this machine (no Apple account, no Neural
Engine, no server of Apple's), because they cost 100 s of processor in the first 18 minutes of a session
(`tools/guest-update/rest-services.sh`). Somebody may want one of them all the same: this window is for that.

## What it does

- One switch a group, eleven groups in plain words (Photos analysis, Messages and FaceTime, Find My...), on when its services run.
- Two presets: **Fast**, every group of the kind `rest` off, and **Full macOS**, every one of them on. The two special groups are
  left as they are by both.
- A bar that says how many changes wait for a restart, with the button that restarts.
- Each group says what it needs that this machine lacks: a switch turned on does not give an Apple account to a system whose
  network guard refuses Apple's servers.

## How

| Piece | Where on the Pi | What |
|---|---|---|
| `services.tsv` | `/usr/local/libexec/dtv/` | the one list: group, kind, domain, label; `rest-services.sh`, the window and the helper read it |
| `Pi Companion.app` | `/Applications` | the window, SwiftUI, English and French; reads `launchctl print-disabled` by itself, without any right |
| `dtv-companion-helper` | `/usr/local/libexec/dtv/` | root, started on demand by `launchd` (`org.darwin-pi5.companion`); runs `launchctl enable` or `disable` |

`launchctl disable` on the machine's services needs root. The helper takes a list of **group names** and on or off, nothing else: a
group that is not in `services.tsv` is refused, so nothing outside that list can be touched through it. It answers only an
administrator of the machine (group `admin`), asks for no password, and refuses a `services.tsv` that is not root's or that others may
write. The services of a session are those of the person who asks (the connection's own user, never a number given by the caller).

With System Integrity Protection on, `launchd` obeys only for the services of a list of its own, which has none of these. Our kernel
puts a longer list in its place, in memory, when the payload carries one (`tools/launchdlist.py`, kernel patch 0248). Without it the window
says that the services are locked and changes nothing.

`launchd` starts and stops these services at the next start only: System Integrity Protection refuses to stop Apple's services in a
running session. The helper notes the state once at each start of the machine, in `/var/run`, so that the window knows what waits.

## Build and try

`scripts/build-companion.sh` makes `build/companion/` (the application, the helper, its job), signed ad hoc. On a Mac,
`--snapshot FILE.png` draws the window into a picture without opening it, with made-up states; nothing of the Mac's services is
changed by the tests.

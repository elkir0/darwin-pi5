# HIL bench tools

Four non-interactive command-line tools that drive the DarwinTV hardware bench
from the build host (macOS), over SSH and the PiKVM API. Nothing here is
interactive: no `minicom`, no `screen`, no web UI.

```
Mac (this host) ── WiFi ──► PiKVM (Pi 4) ── USB ──► FT232R ──► Pi 5 debug UART (115200 8N1)
      │                               │ └──────── HDMI capture stick ◄── Pi 5 HDMI1
      │                               └── eth0 192.168.77.1/24 ── direct cable ──► Pi 5 Ethernet
      │                                   (dnsmasq: DHCP + TFTP, root /srv/tftp)
      └── WiFi ──► Kasa plug (alias in hil.env; Pi 5 power)
```

## Setup

```sh
cd hil_tools
cp hil.env.example hil.env        # fill in: addresses, PiKVM API password
./hil setup                       # one-time: static eth0 + dnsmasq on the PiKVM (idempotent)
./hil setup --reboot              # proves the key, the address and the service survive a reboot
```

The first `./hil ...` call creates the private venv (`uv`, `requirements-hil.txt`).
The PiKVM is reached with a dedicated key and a bench-private `known_hosts`:

```sh
ssh-keygen -t ed25519 -N "" -f ~/.ssh/darwintv_hil_ed25519
ssh-keyscan -t ed25519 <pikvm-host> > ~/.ssh/darwintv_hil_known_hosts   # after checking the identity (MAC, API)
# then, once, with the PiKVM root password: rw; append ~/.ssh/darwintv_hil_ed25519.pub to /root/.ssh/authorized_keys; ro
```

The user's `~/.ssh/config` and `~/.ssh/known_hosts` are neither used nor modified
for the PiKVM. Everything that identifies the bench lives in the gitignored `hil.env`.

## The tools

| Tool | Role |
|---|---|
| `hil-power <on\|off\|cycle\|status>` | The one plug that powers the Pi 5. Refuses to act unless the alias **and** the MAC match. `cycle`/`off` shut the SD-card OS down cleanly first (`sudo -n poweroff`, then waits for `reboot: Power down` on the UART), cut the power for at least 3 s (PMIC discharge), power on. |
| `hil-uart --timeout <sec> [--stop-on REGEX]... [--no-stop] [--send TEXT --at SEC]...` | Capture of the Pi 5 UART through the PiKVM (`pyserial` there), one timestamped line per UART line, written live to `logs/uart_<ts>.log`. Prints `@ready <log>` once the port is open. `--send TEXT --at SEC` types TEXT on the Pi 5 console during the capture; each text typed is logged as a `>> sent` line and listed under `sent:` in the summary. **Run it in the background, before touching the plug.** |
| `hil-screen [out.jpg]` | HDMI snapshot (`/api/streamer/snapshot`, ustreamer socket as fallback). Says *pas de signal* when the frame is all black: the capture stick keeps streaming black with the Pi 5 off. |
| `hil-deploy <dir\|file>` | Publishes into the PiKVM TFTP root over SSH (`rw` → copy → `ro`, checksums verified). The only deploy path today. |
| `hil run` | The whole loop in one command: deploy → `hil-uart` (background) → `hil-power cycle` → `hil-screen` → timings relative to power-on. |
| `hil eeprom <check\|apply --yes>` | The one EEPROM change: `BOOT_ORDER=0xf12`, on the running Pi 5 OS over SSH. `check` is read-only and shows whether the write would be allowed. `apply` refuses unless `rpi-eeprom-update` reports the bootloader **up to date**, with the build timestamp measured on the UART, and the only difference in the configuration is the `BOOT_ORDER` line. |
| `hil relay <start [--open \| --allow FILE] [--max-seconds N] \| status \| log [N] \| stop>` | Runs the temporary HTTP relay (`hil_tools/relay/webrelay.py`) on the PiKVM's cable address as `nobody` from `/tmp` while the Pi's kernel guard stays closed (`dtvnet_open=0`). Without a flag, `start` allows only `hil_tools/relay/allow-night.txt` (160 connections, 256 MiB/conn, 8 GiB total); `--open` allows any non-Apple public name (512 connections, 4 GiB/conn, 64 GiB total) while still refusing Apple's names/networks, private addresses and ports outside 80/443. `--open` and `--allow` exclude each other. |
| `hil hid ACTION... [--shot FILE.jpg] [--wait SEC]` | A keyboard and a mouse for the DUT, typed over its debug UART while `hil uart` keeps capturing: `move`, `click`, `drag`, `scroll`, `key cmd+space`, `type TEXT`, `sleep`, in order in one SSH session. Needs the bench-only boot argument `dtvhidserial=1`. **Passwords are typed by the person, never with this tool.** |

Typical use:

```sh
make loader BOARD=pi5 CROSS_COMPILE="$PWD/hil_tools/cross/bin/aarch64-linux-gnu-"
make netboot
hil_tools/hil-deploy build/netboot/darwintv            # whole tree
hil_tools/hil-deploy build/netboot/darwintv/kernel8.img  # just the loader
hil_tools/hil run --timeout 90 --wait-sd 0 --note "M1a: first loader banner"
```

`hil run` exits 0 when its `--expect` text (default `DarwinTV loader`) appears in
the capture. `logs/events.jsonl` records every power event and every run with
the git commit, so a UART marker can be dated relative to power-on.

Useful flags:

* `hil run --wait-sd 0` / `hil-power cycle --wait-sd 0`: the plug is on but the
  SD OS is silent (a hung darwintv boot): cut at once instead of waiting 30 s.
* `--off-for SEC`: keep the plug off longer than the 3 s minimum.
* `hil-uart --stop-on REGEX`: replaces the default early-stop list
  (`panic`, `login:`, `reboot: Power down`, `FAULT`, `payload done`); the markers reported in the
  summary are always the same (boot ROM, bootloader, boot mode, config, kernel
  load, Linux, loader banner, load error, test stub, the stub's `xnu layout`
  verdict, XNU banner, fault, panic, power down, login).
* `hil run --send 'echo hello\r' --at 50` (also a `hil-uart` flag pair): type TEXT on the Pi 5 console 50 s after the start of the capture.
  `\r` is typed as Enter; `\n` and `\\` are accepted too, and no other escape.
  The delay counts from the start of the capture, so add the boot time: the plug is acted on
  about 5 s after the capture starts (`--settle`, plus the 3 s cut), and a network boot reached
  the shell 41 s after power-on on 2026-12-06 (a 27 MB payload).
  This needs the TX wire of the serial adapter on the RX pin of the Pi 5 debug connector.
  Repeat both flags to type several texts: the n-th `--send` goes with the n-th `--at`.
  The default stop list ends the capture at `login:`: add `--no-stop` to type into a booted system.
  Each text typed is recorded as a `>> sent` line; the markers, the stop list, `--expect` and
  the wait for a power down read what the DUT said, never those lines.
* `hil run --expect "xnu layout: ok"`: the first run with the test stub should end there.
* `hil-deploy status --log N`: TFTP root, service state, last dnsmasq lines.
* `hil-deploy --empty`: removes every entry of the TFTP root in one `rw` → delete → `ro`
  remote script, and exits non-zero if anything survived; the command that leaves the bench
  neutral at the end of a session (no `kernel8.img` left for the Pi 5 EEPROM to netboot).
* `hil setup --check` / `--uninstall`: verify without changing; restore the
  original `eth0.network` and remove the service.
* `hil setup --uninstall` leaves the bench neutral, and `hil run` does not install the service
  back: a session that starts from the neutral state runs `hil setup` first. Without it nothing
  answers the DHCP, the firmware waits 45 s and boots the SD card (2026-12-06, 10:35).

## `hil hid`: a keyboard and a mouse over the UART

With the bench-only boot argument `dtvhidserial=1` the Pi's kernel turns small frames that
arrive on its debug UART into the reports of a virtual USB keyboard and of a virtual absolute
pointer. `hil hid` sends the frames through the PiKVM, in one SSH session, while `hil uart`
keeps capturing: the sender there opens the port as root beside pyserial's `exclusive=True`.

```sh
hil_tools/hil hid click 960 540 key cmd+space type Terminal key return --shot after.jpg
hil_tools/hil hid --layout us drag 100 100 400 300 scroll-at 500 500 2
```

* The actions run in the order given: `move X Y`, `click`, `right-click`, `double-click`,
  `drag X1 Y1 X2 Y2`, `scroll N` (positive goes down the page, with macOS's natural scrolling,
  its default), `scroll-at X Y N`, `key COMBO`
  (`cmd+shift+4`, `ctrl+cmd+q`, `f5`, `up`...), `type TEXT`, `sleep SEC`. `hil hid --help` lists them.
* X and Y are pixels of the 1920x1080 picture `hil screen` gives (`--size WxH` for another one).
* `--layout fr` (the default) is macOS's own French layout, not "French - PC"; `--layout us` is
  the US one. They say what `type` and the key names mean on the DUT.
* Everything is checked before anything is sent: a wrong action, a character or a key the
  layout has not, is refused, by its place and never by what it is.
* Nothing typed is kept: neither the text of `type` nor the keys of `key` are printed, written to
  `logs/events.jsonl` or raised, only how many characters were typed. `type -` reads the text
  from stdin, out of the shell's history too.
* `--shot FILE.jpg` takes a picture `--wait` seconds (default 1) after the last action.
* `dtvhidserial=1` is off by default and stays on the bench: whoever holds the serial wires can type.
* **Passwords are typed by the person, never with this tool.**

## What `hil setup` changes on the PiKVM

| File | Effect |
|---|---|
| `/etc/systemd/network/eth0.network` | Static `HIL_IPV4` (default `192.168.77.1/24`), no DHCP client, no gateway, `ConfigureWithoutCarrier=yes`. The original is kept as `eth0.network.darwintv.orig`. |
| `/etc/darwintv-netboot.conf` | dnsmasq: DHCP range + TFTP root on `eth0` **only**, DNS disabled (`port=0`), no router and no DNS server option. |
| `/etc/systemd/system/darwintv-netboot.service` | Runs it; enabled at boot. |
| `HIL_TFTP_ROOT` (default `/srv/tftp`) | TFTP root, on the read-only root filesystem. |

A DHCP lease on the direct link never carries a default route, so the PiKVM
keeps reaching the LAN through wlan0 (its `eth0` network file used to ask for
DHCP with `RouteMetric=10`, lower than wlan0's 50).

## Cross compiler on macOS

`cross/bin/aarch64-linux-gnu-{gcc,objcopy,objdump}` are thin wrappers around the
LLVM tools of the Android NDK (`clang --target=aarch64-none-elf`, `ld.lld`,
`llvm-objcopy`): good for freestanding code such as the loader, and already on
the machine. Linux and CI keep `aarch64-linux-gnu-gcc`; the upstream Makefiles
are unchanged.

## Safety rails

* The plug identity is checked before every action: the plugs get their address
  from DHCP, and a stale address would cut something else.
* No `dd`, no partitioning, nothing is ever written to the Pi 5 SD card.
* The TFTP root must not contain `pieeprom.bin`, `recovery.bin` or `boot.conf`:
  the bootloader would rewrite its EEPROM from them.
* On a Pi 5 the bootloader configuration is a file inside the EEPROM image:
  changing it means reflashing the image, so the image must be the release
  already on the board. `hil eeprom` enforces that; a `rpi-eeprom-update`
  that says *update available* means the package would flash a newer
  bootloader, which is not this mission's to do.
* `logs/` holds UART captures and HDMI snapshots and is gitignored.

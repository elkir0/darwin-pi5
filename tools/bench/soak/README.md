# soak — the endurance run of the night (n3-soak)

`soak.sh` runs on the Pi (root, via `soak-start.sh`): rounds of six applications, Grapher on a
rotating example, `webgl.html` + `benchr.html`/`cssbench.html` in Safari through `srv.pl`, two
rotating sites, sound, a display-mode round-trip every 4th round, a window move, then close,
rest and the measures. Every step is bounded by `limit.pl`; a hang is logged `step-timeout
NAME` and the round goes on. One `soak: m ` + one `soak: p ` line per round go to stdout, to
`/dev/console` when `CONSOLE=1`, and to `/private/var/tmp/soak/soak-YYYYmmdd-HHMMSS.log` with a
`sync` once a round. `soakread.py` (host) judges the log: drift (Theil-Sen slope per hour after
3 warm-up rounds, per-key thresholds, rise > 2×MAD) and faults; exit 0 clean, 1 drift/fault, 2
fewer than 6 rounds; site failures reported apart, never faults.

## Run it on the bench

```sh
# on the host: build dmode once (the guest has no compiler)
clang -o tools/bench/soak/dmode tools/bench/soak/dmode.c -framework ApplicationServices
codesign -f -s - tools/bench/soak/dmode
# send the directory as a kit (gfast.sh style), then on the guest, as root:
soak-start.sh DUR=30600 HALT=1 MODES=1 SOUND=1
soak-start.sh status     # last 5 lines of the log
soak-start.sh stop       # bootout + kill the script, its step children and srv.pl
python3 tools/bench/soak/soakread.py [--json] <the log, or the bench console log>   # on the host
```

## Environment (all off/neutral by default)

`DUR` (30600 s), `ROUNDS` (0 = unbounded), `SITES` (URL file; defaults to the kit's sites.txt),
`MODES=1`, `SOUND=1` + `SOUND_FILE`, `HALT` (1 = `sync; shutdown -h now`), `CONSOLE=1`,
`ZONE=1` (zone_mb), `PAGE2`, the waits (`APPS_WAIT` 40, `GRAPHER_WAIT` 12, `WEBGL_LIMIT` 75,
`PAGE2_LIMIT` 150, `SITE_WAIT` 25, `MODE_WAIT` 8, `MOVE_WAIT` 8, `REST` 20), the step bounds
(`STEP_*`), `FP_LIMIT`/`TOP_LIMIT`/`IOREG_LIMIT`. Paths (`SOAK_TMP`, `KIT`, `LOG_DIR`,
`LIMIT_PL`, `MOVE_JS`, `DMODE`, `GRAPHER_DIR`, `IPS_DIR1/2`, `SAFARI_LIB`, `SRV_PORT`,
`SOAK_SLEEP`) are variables so the host test can stub everything. Measures: `ws_mb` = resident
(ps rss); `ws_fp` = footprint's total, else `top -l 1 -pid MEM`; `temp` = `DtvFan`'s
`temperature-millicelsius` / 1000 (na when absent or 0); `gpu_*` and `ws_h` = the `DtvV3D`
registry entry (`DtvGpuHandles/Bytes/Jobs/Timeouts/Violations/Resets/Refused`, `DtvGpuClients`
for WindowServer's handles), na while the kernel does not publish them. Safety: both scripts
refuse to run off the guest (arm64 + `SOAK_GUEST=1` or the marker file) unless `SOAK_TEST=1`;
the tests run `soak.sh` with every guest command stubbed through `PATH`.

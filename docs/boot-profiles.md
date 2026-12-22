# Boot profiles

A netboot lot's boot line is versioned in the repository, in `configs/macos-27/profiles/`,
instead of being typed by hand into the lab scripts.
Two profiles exist:

- `daily.conf` — the line of the `m27-hw-111` lot, each duplicate given once, with these changes
  since: `dtvmetal_auto=31` instead of the five lists of program names, `dtvgpu_reserve=512` and
  `dtvgpu_mem=1536` (what WindowServer keeps of the GPU), the GPU's queue and who waits for it
  (`dtvgpu_queue=1`, `dtvmetal_fence=1`), the pictures written back by the GPU (`dtvgpu_import=1`,
  `dtvmetal_gpuout=1`), the pace of the frames (`dtvfbpace=1`), the login window's device
  (`dtvmetal_wrapper=1`), `dtvquiet=1` (fewer debug lines).
  This is what a lot boots by default.
- `minimal.conf` — the smallest line that still boots to the desktop, to debug a lot whose
  daily line fails: no sound by HDMI, no governor, no EDID, no async commits, no limit on the
  GPU's memory, and none of the options that only measure or log.
  Every line says in its comment what it gives and how it is turned off; a line kept by
  judgment rather than by proof says `kept:`.

The format is one argument per line (`name=value` or a bare word), `#` comments after the
argument or on their own line, and at most one `include NAME` at the top.
Order is kept, and a duplicate name is an error: `PE_parse_boot_argn` keeps scanning the
line after a `name=value` match (`pexpert/gen/bootargs.c`), so a duplicate would silently
take the last value — the `m27-hw-111` line carried `dtvfbcost=2` and `dtvfbcost=10`, and
the boot ran with 10.

## Rendering a line

```sh
python3 -m tools.bootline render daily                 # the profile's line, on one line
python3 -m tools.bootline render daily --set dtvgl=0   # replace in place, or append if absent
python3 -m tools.bootline render daily --unset dtvfan  # remove (an absent name is an error)
python3 -m tools.bootline render minimal --append dtvmetal_stats=2
python3 -m tools.bootline check                        # render every profile, report lengths
python3 -m tools.bootline diff daily @build/netboot/NAME/manifest.txt   # line against profile
```

A lot takes a profile through the lab scripts: `set.sh NAME PRELINK UPDATE` renders `daily`,
`PROFILE=minimal set.sh NAME PRELINK UPDATE` renders `minimal`, a fourth argument
`"name=value -name2"` sets and unsets on top, and `PROFILE=none` keeps the old hand-typed line.
`mk-pi5-set.sh` takes a complete line in `FULL_LINE` and then adds nothing of its own.

To turn an option off, set it to its off value (`--set dtvgl=0`), unset it (`--unset dtvfan`),
or edit the profile; each line's comment names its off switch.

## The bound of the line

`BOOT_LINE_LENGTH` is 1024 bytes with its NUL (`pexpert/pexpert/arm64/boot.h`), so a line of
1023 bytes passes and 1024 fails: over the bound, `render` exits 2 with the length, the
excess and the five longest arguments. From 960 bytes up it warns on stderr.
The `m27-hw-111` line was 922 bytes; `daily` renders 868, `minimal` 606.

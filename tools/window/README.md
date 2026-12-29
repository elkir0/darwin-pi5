# tools/window: the installer with a window

<!-- SPDX-License-Identifier: MIT -->

The command line of the kit (`tools/installer`, [docs/install.md](../../docs/install.md)) makes a
disk that starts macOS on a Raspberry Pi 5. This is the same work behind a window. Three parts:

| Part | What it is |
|---|---|
| `tools/installer/service.py` | the engine: `./darwin-pi5-install serve`, which talks JSON lines on its standard input and output |
| `tools/window/ui/` | the window: HTML, CSS and JavaScript, the same for every system, without a library nor a request to the network |
| `tools/window/mac/` | the shell for the Mac: a Swift program with one `WKWebView`, which starts the engine and passes its lines on. Windows and Linux will have a shell of their own |

## The bridge between the window and its shell

- The window calls `window.shell.send(object)`; the shell writes it as one line of JSON to the engine.
- The shell calls `window.shell.receive(object)` for each line that the engine writes.
- Three requests are for the shell and never reach the engine, all with an `id` as below:
  `{"do": "shell.pick-image"}` opens the system's panel for a file and answers
  `{"path": "…"}` or `{"path": null}`; `{"do": "shell.pick-save", "name": "darwin-pi5.img"}`, the
  same for a file to write; `{"do": "shell.open", "what": "guide" | "issues"}` opens the project's
  page in the browser. The window never gives an address: the shell knows the two.
- If the engine ends by itself, the shell sends `{"event": "engine-gone", "code": 1}`.

## The lines of the engine

UTF-8, one JSON object a line, none over 1 MiB. A request has an `id` (a whole number, the window's
own) and `do`. Its answer has the same `id`, and `ok`:

    {"id": 4, "do": "drives", "needed": 58700000000}
    {"id": 4, "ok": true, "result": {…}}
    {"id": 5, "ok": false, "error": {"key": "not-a-drive", "text": "no drive is called disk99", "hint": "…", "code": 2}}

`text` and `hint` are English sentences of the engine. `key`, where the window has words for it,
wins over them. A line that is not JSON, an unknown `do` and a missing field each get an error with
the key `bad-request` (`"id": null` when there is none); the engine goes on.

| `do` | More fields | `result` |
|---|---|---|
| `look` | | `kit`: `{version, macos, build}`; `mac`: `{version, arm64}`; `missing`: names of the tools that this Mac lacks; `image`: `{path, checked}` or `null`; `image_size`, `image_name`, `image_host`; `radio`: `{have, size, count, hosts}`; `room`: `{free, needed, folder}`, `needed` for what is still missing; `disk_size`: bytes of the image that will be written |
| `choices` | | `defaults`: `{language, keyboard, timezone, hostname}`; `keyboards`: ids in order; `timezones`: names in order; `languages`: `[{id, name}]`, each in its own language |
| `check` | `settings` | `problems`: `[{field, key, text}]`, empty when all is right. Never says the password back |
| `drives` | `needed` (bytes, may be left out) | `drives`: `[{device, name, size, bus, volumes, fingerprint, refused}]`; `refused` is `null` or `{key, text}`, `key` one of `system`, `not-whole`, `not-physical`, `inside`, `write-protected`, `sector-size`, `too-small` |
| `start` | see below | `{stages: [{key, weight}]}`: what will be done, in order; the events follow |
| `stop` | | `{}` when the work has ended; what is on disk stays for the next time |
| `quit` | | `{}`, then the engine ends. The end of its standard input is the same |

`settings`: `name`, `full_name`, `password`, `hostname`, `language`, `keyboard`, `timezone` (text),
`autologin`, `second_screen`, `local_network` (true or false). The rules are the command line's.

`start`:

    {"id": 9, "do": "start",
     "image": {"from": "apple"} | {"from": "file", "path": "/…/UniversalMac_….ipsw"},
     "radio": true,
     "settings": {…},
     "target": {"kind": "drive", "device": "disk4", "fingerprint": "…", "name": "the drive's name"}
             | {"kind": "file", "path": "/…/darwin-pi5.img"}}

It is refused, before anything is done, when a setting is wrong (`settings`), when the drive is not
the one that was shown (`another-drive`), may not be written (`drive-refused`) or has another name
(`another-name`), when there is no room (`room`), when the file of the target exists (`exists`),
when work is going on already (`busy`).

The stages, in order, each only when there is something to do: `radio`, `download`, `check`,
`open`, `kernel`, `volumes`, `disk`, `write`, `read-back`. `weight` is a share of the whole time,
for one bar over all of them.

While it works:

    {"event": "stage", "key": "volumes"}
    {"event": "progress", "key": "write", "done": 1073741824, "total": 58685652992}
    {"event": "log", "text": "   BOOT: 8 files, the digests of the record are right"}
    {"event": "asks-password"}
    {"event": "finished", "ok": true, "target": {…}, "seconds": 512}
    {"event": "finished", "ok": false, "error": {"key", "text", "hint", "code"}, "stage": "write"}

`progress` comes at most four times a second, and not at all in a stage whose length is not known.
The key of an error of the work is the one of the stage that failed (`write`), or a more exact
one: `in-use` (another program holds the drive), `not-allowed` (macOS, or the user, said no),
`clock` (the certificate of Apple's server is refused, most often by a clock that is wrong),
`room`, `another-drive`, or `internal` for a fault of the installer.

`asks-password` comes just before macOS itself asks for the password of the Mac. That password goes
to macOS alone: neither the window nor the engine sees it. After `stop`, `finished` has the key
`stopped`.

## The passwords

The account's password goes from the window to the engine on that line, and nowhere else: not in a
file, an argument, the environment, a log, an event or an error.

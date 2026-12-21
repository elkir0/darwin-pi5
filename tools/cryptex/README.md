# App Cryptex (`Cryptex1,AppOS`)

## What it is and why it is needed

macOS 27 ships Safari and its companion services in the App cryptex (`Cryptex1,AppOS` in the restore image's `BuildManifest.plist`), stored as a raw, unencrypted APFS image inside the `.ipsw`.
Our USB SSD disk recipe does not install the App cryptex, even though the symlinks are already in place on the system and data volumes:

- `/Applications/Safari.app` → `../System/Cryptexes/App/System/Applications/Safari.app`
- `/System/Cryptexes/App` → `../../System/Volumes/Preboot/Cryptexes/App`

Note that WebKit's GPU process is **not** in the App cryptex — it lives on the system volume.
Installing the App cryptex only supplies Safari and the App cryptex bundle itself.

## Commands

### 1. Build the archive on the macOS host

Inspect the member name and 48-byte digest from the restore image's manifest:

```sh
tools/cryptex/app-cryptex.sh --manifest-only /path/to/UniversalMac.ipsw
```

Extract the raw APFS image, attach it read-only (no root required), pack it with `ditto -c`, and detach it:

```sh
tools/cryptex/app-cryptex.sh /path/to/UniversalMac.ipsw build/app-cryptex
```

This writes three files to the output directory:

- `app.cpgz` — `ditto` cpio archive of the App cryptex contents
- `app.count` — unique non-AppleDouble entry count from `cpio -it`
- `app.sha256` — SHA-256 checksum of `app.cpgz`

### 2. Install on the board

Copy `app.cpgz`, `app.count`, `app.sha256`, and `tools/cryptex/install-app-cryptex.sh` to the board (for example `/private/var/tmp/app-cryptex/`), then run as root:

```sh
sudo ./install-app-cryptex.sh
```

The guest script is idempotent: if `/System/Volumes/Preboot/Cryptexes/App` already exists, it moves it aside to `App.old` first.
It unpacks with `ditto -x`, verifies the extracted entry count against `app.count` (rather than relying on `ditto -x`'s exit status alone, which can be non-zero on quarantine metadata warnings even when all files are present), sets ownership to `0:0`, and runs `codesign --verify --strict /Applications/Safari.app`.

## Important constraints

- **Never commit or publish `app.cpgz` (or extracted files).** The archive contains Apple's binaries from your own restore image; keep it under git-ignored directories such as `build/`.
- **The system volume is untouched.** Everything is written under `/System/Volumes/Preboot/Cryptexes/App` on the Preboot volume; nothing on the system volume is modified.

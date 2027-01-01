# Making a disk: the installer

This page is for somebody who wants to try macOS on a Raspberry Pi 5 and does not write programs.
It takes a computer (a Mac, a Windows PC or Linux), a drive with nothing on it that you need, and an evening.

Choose your computer:

- **Mac** (Apple silicon, macOS 14 or later): [make the disk with the application](#make-the-disk-with-the-application), or
  [from the Terminal](#the-same-from-the-terminal).
- **Windows PC** (Windows 10 1903 or later, or Windows 11, 64-bit Intel or AMD): [make the disk on Windows](#on-a-windows-pc).
- **Linux** (and the command line on Windows): [from the command line](#on-linux-or-on-windows).

!!! warning "Read this first"

    - **It is a beta**, tried on one Pi 5 with 4 GB. Parts of macOS do not work, some fail, and nobody promises that it starts on your board.
      There is **no warranty** of any kind (`LICENSE`).
    - **It is less safe than a Mac.** Some of Apple's protections are lifted or answered for by stand-ins, one more in the
      *open* profile than in the *strict* one, and this macOS receives no security updates. Do not sign in to an Apple
      account, keep no private data on it, type no password that you use elsewhere
      ([the web on the Pi](web-access.md), [the list of what is lifted](security-debt.md)).
    - **The drive is erased**, all of it.
    - **macOS is Apple's.** Nothing of it is in this kit: the installer opens *your own* restore image, on your computer. Whether
      Apple's licence lets you do this is for you to read and decide. Never give away the disk, or an image of it: Apple's
      software and your account are on it.

## What works, and what does not

On the bench, a Pi 5 of 4 GB with a USB SSD, this version's kernel and drivers give the desktop, the keyboard and the mouse,
Ethernet, the graphics chip, video and sound by HDMI, restart and shut down ([the whole list](status.md)).

| | State |
|---|---|
| macOS from a **USB drive** (an SSD, on a blue port) | the way that is used every day on the bench, there with its start by network |
| The disk made by **this installer** | checked on the Mac by our own reading and by Apple's `fsck`; **started on one Pi 5 of 4 GB, from a USB SSD and without a network cable** (2026-12-27): the login window a minute after the power, the desktop, Wi-Fi in WPA3, Safari |
| macOS from an **NVMe disk** | the driver is on by itself; it was tried in an emulator only, never with a disk on a board |
| A **second screen** | off, and never tried with a real monitor: `image --second-screen` turns the other HDMI port on |
| macOS from an **SD card** | **no**: this kernel has no driver that gives macOS the card. A card can only hold the start partition |
| Pi 5 of 8 or 16 GB | prepared by reading and by calculation, **never run on such a board** ([what to look at](hardware/pi5-8gb.md)) |
| Pi 5 of 2 GB | not tried |
| Bluetooth | works in macOS's settings: a speaker was paired and plays, and Apple's Magic Mouse works; keyboards, headphones and microphones were not tried yet |
| The camera, the 40-pin header | not driven |
| Wi-Fi | a WPA2 or WPA3 network is joined from macOS's own Wi-Fi menu; it is joined again by itself after a restart; a network that takes both is joined as WPA2. Take it from the list: by "Other…" macOS may answer "incorrect security type" |
| USB sticks and `.dmg` files | FAT32, exFAT, APFS and HFS+ volumes open, are written and read back the same, and a `.dmg` opens by a double click (Beta 02; tried with disk images and with the start partition, not with a stick yet). Shared folders of Windows do not |
| Safari | public sites open. Apple's own servers are refused by the kernel, so what needs them (the App Store, iCloud, maps) does not work ([the web on the Pi](web-access.md)) |

## What you need

- A **computer** with about **100 GB free** (75 GB if the restore image is there already):
    - a **Mac with Apple silicon** (macOS 14 or later),
    - a **64-bit Windows PC** (Intel or AMD, Windows 10 1903 or later, or Windows 11; not tried on a PC with an ARM processor), on
      an internal NTFS disk (FAT32 and exFAT disks cannot hold the work folder), or
    - a **Linux computer** with Python 3.9 or later ([Linux](#on-linux-or-on-windows)).
- The **restore image** of macOS 27.2.1, `UniversalMac_27.2.1_26B131_Restore.ipsw`, 25.6 GB. If you do not have it, the installer
  takes it from Apple's public server when you say so.
- A **USB SSD of 64 GB or more** (a memory stick works in principle and is very slow).
- A **Raspberry Pi 5** with a good supply. Give it **5 A** (Raspberry Pi's own 27 W one): with a supply of 3 A the Pi 5 does not
  start from USB by default. If you have no other, press the power button once after it gave up, as
  [Raspberry Pi's documentation](https://www.raspberrypi.com/documentation/computers/raspberry-pi.html#boot-from-usb) says.
- A screen on the HDMI port nearest to the USB-C one, a USB keyboard and a USB mouse.

## On a Mac

### Make the disk with the application

Take **`darwin-pi5-Installer-mac.zip`** (about 30 MB) from the [page of the releases](https://github.com/elkir0/darwin-pi5/releases),
open it, and open **darwin-pi5 Installer**. It has all that it needs; nothing is installed on your Mac.

!!! note "macOS will not open it the first time"

    This beta is not registered with Apple, so macOS says that it cannot check it. Close that message, open System Settings,
    *Privacy & Security*, scroll down, and choose *Open Anyway*. It is asked once.

The window has five steps, in English or in French:

1. **Welcome**: what is needed, and whether this Mac has it.
2. **macOS**: download Apple's restore image (25.6 GB, from Apple), or choose the file if you have it. The switch *Wi-Fi and
   Bluetooth* takes the four small files of the radio chip from their public collections.
3. **Settings**: your account on the Pi, with a password that you choose, then its name, language, keyboard and time zone.
   *More options* has the second screen, a session that opens without a password, and a Pi kept on the local network.
4. **Destination**: the drives that can be used. The others are under *Drives that cannot be used*, each with the reason; the
   disk of your Mac is always among them. You can also make a file, to write later.
5. **Installation**: before anything is erased you tick that you have nothing to keep on that drive. Then macOS itself asks for
   the password of your Mac, because only an administrator may write to a whole drive; neither the window nor the installer
   sees it. The drive is written, read back, compared and ejected.

Making the disk takes some two to five minutes on a recent Mac, the writing five more on a fast SSD (hours on a memory stick), and the
download what your line gives. You can stop at any time: what was downloaded is kept.

Go on with [the Pi](#the-pi).

### The same from the Terminal

For who prefers it, or wants its options. It needs Python 3.9 or later: Apple's command line tools have one
(`xcode-select --install`).

#### 1. Take the kit and look

The kit is `darwin-pi5-installer-…zip`, about 14 MB, on the same page, with its SHA-256 beside it.
Unpack it, open Terminal, and go to its folder (type `cd`, a space, and drop the folder on the window):

```sh
./darwin-pi5-install doctor
```

It changes nothing. Each line says `ok` or `missing`. Every command also takes `--dry-run`, which says what it would do.

If macOS says that the program cannot be opened, start it with `python3 darwin-pi5-install doctor`.

#### 2. The restore image

```sh
./darwin-pi5-install ipsw               # finds it in this folder, Downloads or the Desktop, and checks it
./darwin-pi5-install ipsw --download    # or takes it from Apple: 25.6 GB
```

A download that stops goes on from there when you run the command again.

Two of the images inside are encrypted. Their keys are on a public server of Apple's, at an address that the restore image itself
gives; the next step reads each once. Nothing else is sent to Apple, and nothing about you or your Mac.

#### 3. The disk image

```sh
./darwin-pi5-install image
```

It asks for the account of the Pi's macOS (short name, full name, password), the name of the computer, the language, the
keyboard and the time zone. There is no default password: you choose one, and it is kept in no file of your Mac.

Then it works for two to forty minutes, as your Mac goes, without its administrator password. The result is `darwin-pi5-work/darwin-pi5.img`
in your home folder. If something stops it, run the same command again: it goes on where it was.

| Option | What it does |
|---|---|
| `--profile open` | starts with System Integrity Protection lifted: an administrator, or a program that he lets, may write among the system's own files. Apple's other protections stay on. When nothing is said the disk starts *strict*, with all of them, as on a Mac |
| `--size 120g` | the size of macOS's part, 56 GB when nothing is said |
| `--autologin` | opens the session without a password. Whoever holds the disk can then read the password back |
| `--local-network` | keeps the Pi on your local network: no web at all. Without it, public sites open and Apple's servers stay refused ([how](web-access.md)) |
| `--radio-firmware DIR`, `--no-radio` | the firmware of the Wi-Fi and Bluetooth chip is its maker's, not ours to give: the installer asks, and your Mac takes the four files (0.7 MB) from their public collections, [linux-firmware](https://gitlab.com/kernel-firmware/linux-firmware) and Raspberry Pi's [bluez-firmware](https://github.com/RPi-Distro/bluez-firmware), each checked by its SHA-256. Or give a folder with the same files of Raspberry Pi OS (`brcmfmac43455-sdio.bin`, `.txt`, `.clm_blob`, `BCM4345C0.hcd`); or say no, and the radio stays off |
| `--work DIR` | another folder, on another disk of the Mac for example (it must be APFS) |

`./darwin-pi5-install verify FILE` checks an image again at any time.

#### 4. The drive

Plug the drive into the Mac, then:

```sh
./darwin-pi5-install list-drives
./darwin-pi5-install write ~/darwin-pi5-work/darwin-pi5.img
```

Only external drives are offered, never the disk that your Mac runs from. The installer shows the model and the size, and **waits
for you to type the drive's name**. Then macOS asks for *your* password on this Mac (`sudo`): only the administrator may write to a
whole drive, and that is the only thing done with it. The drive is written, read back, compared, and ejected.

Count some 5 minutes on a fast SSD, and hours on a memory stick.

Go on with [the Pi](#the-pi).

## On a Windows PC

For a 64-bit PC (Intel or AMD) running Windows 10 (1903 or later) or Windows 11. Nothing has to be installed: Python and the kit are
inside the folder, and Windows has the rest (.NET Framework 4.8). The window is drawn by Microsoft Edge WebView2, which is already
in Windows 11 and in nearly all Windows 10; when it is not there, the program says so and offers Microsoft's page.

!!! warning "New: tried on one Windows, not yet with a real drive"

    - A whole installation was made on Windows 11, in a virtual machine, on a virtual USB drive. Apple's `fsck` found nothing to say
      about it on a Mac, and macOS did its whole first start from it in the emulator.
    - **Not tried yet**: a real PC, a real USB drive, Windows 10, a PC with an ARM processor, and a disk made on Windows started on a
      board. If you do one of these, [tell us how far it went](https://github.com/elkir0/darwin-pi5/issues/new).

### 1. Download and extract

Take **`darwin-pi5-Installer-windows.zip`** from the [page of the releases](https://github.com/elkir0/darwin-pi5/releases), with
`darwin-pi5-Installer-windows.zip.sha256` beside it.

Right-click the ZIP file and choose *Extract All…*. Do not open the program from inside the ZIP without extracting it first: it
says to extract it and ends.

### 2. Open the application

Open the new folder `darwin-pi5 Installer` and double-click **`darwin-pi5 Installer.exe`**.

!!! note "Two Windows prompts the first time"

    - The program is not signed, so Windows may show **"Windows protected your PC"**. Choose *More info*, then *Run anyway*.
    - Windows then asks once whether the application may make changes to the device. Choose ***Yes***: only an administrator
      may write to a whole drive. It asks nothing more afterwards.

### 3. Follow the five steps in the window

The window has five steps, in English or in French.

![The fourth step on Windows 11: a USB drive can be chosen, the drives inside the PC cannot, each with the reason](assets/readme/installer-windows.webp)

1. **Welcome**: what is needed, and whether this PC has it.
2. **macOS**: download Apple's restore image (25.6 GB, from Apple), or choose the file if you already have it. The switch *Wi-Fi
   and Bluetooth* takes the four small files of the radio chip from their public collections. The work folder is `darwin-pi5-work`
   in your user folder, or on another internal NTFS disk when that one has no room; about 100 GB free are needed (75 GB when
   Apple's restore image is there already). FAT32 and exFAT disks cannot hold it.
3. **Settings**: your account on the Pi, with a password that you choose, then its name, language, keyboard and time zone.
   *More options* has the second screen, a session that opens without a password, and a Pi kept on the local network.
4. **Destination**: the drives that can be used, named `PhysicalDrive1` (and so on) with their drive letters. Drives inside the
   PC, the drive of Windows, and virtual disks are shown under *Drives that cannot be used*, each with the reason. You can also
   make a file, to write later.
5. **Installation**: before anything is erased you tick that you have nothing to keep on that drive. No password is asked before
   the writing. The drive is written, read back, compared and ejected.

Keep the PC awake while it works: the program keeps it from sleeping while it works, though closing the lid of a laptop may still
put it to sleep. The antivirus of Windows may slow the work. You can stop at any time: what was downloaded is kept.

### 4. After the writing

!!! warning "Do not format the drive"

    After the writing, Windows may say **"You need to format the disk in drive … before you can use it"**, because it does not
    know macOS's partitions. Answer ***Cancel***. **Never *Format*.**

Go on with [the Pi](#the-pi).

### Messages you may see on Windows

| What you see | What to do |
|---|---|
| "Windows protected your PC" | the program is not signed: choose *More info*, then *Run anyway* |
| The program says to extract it and ends | you opened it from inside the ZIP: right-click `darwin-pi5-Installer-windows.zip`, choose *Extract All…*, and open `darwin-pi5 Installer.exe` from the folder `darwin-pi5 Installer` |
| The program says Microsoft Edge WebView2 is not there | install Microsoft Edge WebView2 from the Microsoft page it offers, then open the application again |
| "It is the drive that Windows runs from." | refused on purpose so Windows cannot be erased; plug in an external USB drive of 64 GB or more, or make a file |
| "Another application is using this drive." | close what uses it (File Explorer windows on that drive, a copy, or another program), then try again |
| "Windows did not allow the writing. Nothing was written." | close the application, open `darwin-pi5 Installer.exe` again, and choose *Yes* when Windows asks whether it may make changes to the device |
| "There is not enough room on this computer." | free space until you have about 100 GB free (75 GB when Apple's restore image is there already). When the disk of your user folder has no room, the installer takes another internal NTFS disk that has, by itself |
| "You need to format the disk in drive … before you can use it" | Windows does not know macOS's partitions: answer *Cancel*, never *Format* |

To remove everything on Windows later, delete the folder `darwin-pi5 Installer`, the work folder (`darwin-pi5-work`), and
`%LOCALAPPDATA%\darwin-pi5 Installer`.

If you prefer the command line on Windows, see [below](#on-linux-or-on-windows).

## On Linux or on Windows

No Mac is needed since Beta 06: the installer opens the restore image, writes the volumes of macOS and checks them by
itself, where on a Mac it uses Apple's own tools. On Windows, prefer [the application above](#on-a-windows-pc). On Linux there
is no window yet: use the Terminal and the same kit (`darwin-pi5-installer-…zip`). The command line stays available on Windows as
well.

!!! warning "Newer and less tried than the way of the Mac"

    - **Linux**: a disk image was made whole on Debian 13 (arm64, in a virtual machine), read again on a Mac, where Apple's `fsck` found
      nothing to say, and started in the emulator to the end of its first start. The writing of a drive was tried there on a virtual disk that the test called a
      USB one: written, read back and equal, partition by partition. **Not tried with a real stick or SSD.**
    - No disk made on Linux was started on a board yet.

What it takes: Python 3.9 or later, about 100 GB free on a disk of the computer (an internal NTFS disk on Windows: FAT32 and exFAT
disks cannot hold the work folder), and the restore image, as above. On Windows take Python from
[python.org](https://www.python.org/downloads/windows/).

| | Linux | Windows (command line) |
|---|---|---|
| The commands | the same: `python3 darwin-pi5-install doctor`, then `ipsw`, `image`, `write` | `py darwin-pi5-install doctor`, then `ipsw`, `image`, `write` |
| Writing the drive | it asks for your password by `sudo` | open the Terminal with *Run as administrator* for `write`; `doctor`, `ipsw` and `image` need no such right |
| The drives offered | USB drives and card readers; never the disk of the system, one in use, or one inside the computer | the same |

Go on with [the Pi](#the-pi).

## The Pi

1. Take out the SD card, put the drive on a **blue** USB port, plug the screen in before the power.
2. Power it on. Text goes by, then the login window comes, a minute or two later. Type the password that you chose.
   The first desktop is slow to come: macOS makes its caches and the graphics driver compiles.

The first start also asks which keyboard you have (macOS does so for each keyboard that it does not know): answer, or quit the window. The desktop
picture comes after a minute or two. Then choose your Wi-Fi at the top right of the screen, as on a Mac.

**To unplug the drive, shut the Pi down first (Apple menu), and wait half a minute after the screen goes dark**: macOS is still writing for some
ten seconds then. A drive that is pulled out while macOS runs stops the Pi, and what was not yet written is lost.

Pi Companion is in the Dock: it lets you wake or put back to rest the background macOS services that the installer disables to keep the Pi responsive.

The Pi 5 finds the drive with its factory settings. Its bootloader reads disks partitioned as GPT, tries the SD card, then USB
([`BOOT_ORDER`](https://www.raspberrypi.com/documentation/computers/raspberry-pi.html#BOOT_ORDER); a Pi 5 as sold has `0xf461`: card,
NVMe, USB, again). **The installer never writes to the board's own memory (EEPROM)**, and nor does the disk. If you changed that
order yourself, put USB (`4`) back in it.

### After a crash

When macOS itself stops (a *kernel panic*), the Pi starts again by itself about 15 seconds later.
Since Beta 06 macOS writes a **crash report** at the next start, as on a Mac, and says in a window that
your computer was restarted because of a problem. *Ignore* closes the window. *Report* offers to send the
report to Apple, whose servers this kernel refuses: use the file below instead. Until you chose one of
the two, the window comes back at each start; and after a power cut macOS may first ask whether to open your
applications again, and goes on by itself after a minute.

The report is a file in this folder of the disk:

```text
/Library/Logs/DiagnosticReports
```

The folder belongs to the administrator (`root`), so look in it from the Terminal:

```sh
sudo ls -lt /Library/Logs/DiagnosticReports
```

The newest file is the last report. To send it by hand, copy it to your desktop, then attach that copy
to your message:

```sh
sudo cp "/Library/Logs/DiagnosticReports/NAME" ~/Desktop/
```

**The report stays on the disk and nothing in this kit ever sends it.** With the network guard of the
*strict* and *everyday* ways to start (`dtvnet_open=2`, [boot profiles](boot-profiles.md)) the Pi
cannot reach Apple's networks and cannot look up Apple's domains.

Read the report before you show it to anybody. It holds what the kernel wrote when it stopped: the
version of macOS, the line that says why, the backtrace of the thread that panicked, the **name of the
program that panicked** with its process number, the list of the kernel's extensions, and a picture of
what was running at that moment (a *stackshot*), which names the other processes. So it can say which
programs you had open. If you do not want that in it, send only the first lines, up to the first
backtrace.

Only a kernel panic leaves such a report. If the power is cut, or the Pi freezes without a panic, there
is none.

The text of a panic is not on the screen: the last picture stays there until the Pi starts again.

### Strict or open

The disk has both ways to start, and *strict* is the one to use. *Open* is for who adds something among the system's own files, a
driver for example: System Integrity Protection is lifted, the rest is the same. Go back to *strict* when it is done.

To change, open the disk's partition `BOOT`, on the Pi itself or on another computer (on both: `diskutil list`, then
`sudo diskutil mount disk4s1` with your drive's number), edit `config.txt`, move the `#` from one of the two first lines to the
other, and restart:

```text
#ramfsfile=payload.bin
ramfsfile=payload-strict.bin
```

### The file `nvram.bin`

`BOOT` holds a small file, `nvram.bin` (32 KB), with the settings macOS keeps in NVRAM: Lockdown Mode, the
startup disk, what the `nvram` command sets. macOS writes it while it runs, as on a Mac it would write a memory
chip: **do not edit it, and leave it on the disk when you copy its files elsewhere.** The values belong to this
disk and move with it to another board. The password of your Wi-Fi, which macOS puts there too on a Mac, is **not** written in it.

The line `ramfsfile=` of `config.txt` loads it behind the payload: keep the `,nvram.bin` at the end of the line
that has no `#`, or the settings stop being kept.

**To reset these settings** (as "Reset NVRAM" does on a Mac): shut the Pi down, put the drive on another
computer, mount the partition `BOOT` (`sudo diskutil mount disk4s1`, with your drive's number), and replace
`nvram.bin` by an empty file of the same name:

```sh
python3 -c 'from tools.adt.nvram import nvram_file; open("/Volumes/BOOT/nvram.bin", "wb").write(nvram_file())'
```

Run it from the folder of the kit. The file it writes has one empty bank and one that was never used. Do not
simply delete the file: macOS would start without NVRAM and keep nothing, as before this version.

Beta 01 and Beta 02 had *everyday* in the place of *open*: stand-ins answered there for Apple's Sandbox, macOS kept the Wi-Fi off, and some
folders made then are refused to their own programs in *strict*, which end again and again. If you used it, make the disk again.

## When something goes wrong

For messages shown by the application on Windows, see [Messages you may see on Windows](#messages-you-may-see-on-windows).

| What you see | What to do |
|---|---|
| The application says that a drive cannot be used | the line under its name says why |
| macOS did not allow the writing | try again, with the password of an administrator of your Mac |
| `missing` in `doctor` | install what it names, or free some room |
| `the SHA-256 is …, not Apple's` | the restore image is damaged: delete it and take it again |
| `cannot be written: inside the Mac` and others | the drive is refused on purpose, and the line says why |
| `disk… is in use on this Mac` | the lines below it name the program: close its windows on the drive, then press Return |
| `the drive does not give back what was written` | write it again; a second time means a bad drive, cable or hub |
| The Pi's light blinks and nothing comes | the supply (5 A), the blue port, no SD card, another drive |
| It starts, then stops on text or on black | take a picture. The debug connector (3 pins, 115200 baud) tells the whole story ([test rig](hardware/test-rig.md)) |
| The screen freezes, then the Pi starts again | the kernel panicked. The report is on the disk after the start: [After a crash](#after-a-crash) |

A newer version of the kit means making the disk again, which erases what you kept on it: there is no command that updates a disk yet.

**Two disks on one Pi:** each disk that the installer makes has an identity of its own. Disks made with Beta 05 or before all have the same one: with
two of them connected the start may stop. And an image written to two drives makes twins too: make one image for each drive.

Reports are welcome, with the kit's version (in `BOOT/install.json`), the model of the Pi and of the drive.

## Taking everything away

- **On a Mac:** delete the folder `darwin-pi5-work` in your home folder and the application or the kit, and erase the drive with
  Disk Utility.
- **On Windows:** delete the folder of the application (`darwin-pi5 Installer`), the work folder (`darwin-pi5-work`), and
  `%LOCALAPPDATA%\darwin-pi5 Installer`.
- **On Linux:** delete the folder `darwin-pi5-work` in your home folder and the folder of the kit.

The installer leaves nothing else on your computer, and nothing at all on the Pi.

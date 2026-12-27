# What macOS 27 asks of a kernel it was not made for

Apple publishes the source of its kernel, XNU. It does not publish it on the day of a release: the newest tag, `xnu-12377.121.6`,
belongs to the generation of macOS 26. darwin-pi5 compiles that tag for a Raspberry Pi 5, and starts macOS 27.2.1 on it, whole, from
Apple's own restore image: the desktop, Safari, System Settings, with System Integrity Protection on.

It takes 237 patches. Most of them are drivers, because a Raspberry Pi has none of a Mac's devices. The interesting ones are the others:
the places where macOS sat on our kernel, asked for something, and got an iPhone's answer, or no answer at all. Here are six of them.

## A phone's kernel, asked to be a Mac's

XNU is one source for every Apple device. What makes it a Mac's kernel or an iPhone's is a file of options and a good number of `#if`.
The configurations that compile most easily for an unknown arm64 board are the embedded ones, so ours began as one of those. macOS starts on it. Then the
differences come out, one program at a time:

- **Memory for addresses.** An iPhone gives a program 39 bits of addresses. WebKit reserves more than that leaves. Our
  kernel now gives the 47 bits of a Mac (patch 0195).
- **Room for policies.** Each security module of macOS keeps its notes in numbered slots of the kernel's labels. A phone has three or four slots. When
  the module `AppleSystemPolicy` came to register, they were all taken. A Mac has seven (0216).
- **A question too many.** On a phone, `gethostuuid()` asks the Sandbox for permission. No profile of macOS grants it, since no Mac asks, and
  `apsd` died of the refusal (0212).
- **One line.** Notepad Next would not open, killed at once with `Bad system call`. It uses System V semaphores, which every Mac has
  and no phone needs. The whole repair is a word in the configuration, `sysv_sem` (0245).

None of this is written anywhere. Each was found the same way: a program that died, the kernel's own words on the serial port, then the source. With a binary
kernel the last step is the hard one. Here it is `grep`.

## The instructions that are not there

macOS 27 is compiled for Apple's processors. The Pi's four Cortex-A76 cores are a few years older in features, and two absences matter.

The first is **pointer authentication**. On a Mac, return addresses are signed, and the instructions that sign and check them are everywhere:
the end of nearly every function is a `retab`. The A76 does not know that instruction, and stops. Emulating each one in the kernel works, at the cost of an exception for every
return from a function.

So the kernel rewrites the code instead, `retab` into `ret`, as each page is read from the disk. The order is the whole point: **Apple's signature is checked
first, on Apple's bytes**, and only then is the program given its changed copy. The files on the disk stay Apple's, the signatures stay true, and
corecrypto, which checks its own code at the start, still finds it intact.

The second is a small one with a long name, `FJCVTZS`: convert a number to an integer the way JavaScript wants. Safari's engine uses it without asking whether it exists, because every Mac
since the M1 has it. A page that multiplied whole numbers set off **thirty million exceptions**. At about 230 nanoseconds each, a test that a
Mac ends in a fraction of a second took 6.8 seconds here. The conversion now happens in the first instructions of the exception vector, before the kernel proper is entered: 117 nanoseconds, and 3.4
seconds. It is still our slowest number.

## Two gigabytes, then silence

For a while, the machine had a strange way to fail. On a board of 4 GB, a program that touched 2 GB of memory stopped everything. No message, no
panic, no program killed. Nothing moved any more.

The explanation was the phone again. An iPhone does not swap: it kills applications. A Mac does not kill: it swaps. Our kernel
had kept the first half of the phone's rule, no swap, and macOS had removed the second, since on a Mac nobody expects to be killed. Memory was full, nobody was allowed to do anything about it,
and every thread that wanted a page waited politely for ever.

We gave it a Mac's rules: a swap file, and when that is full too, the end of the program that asks for too much (0242). The machine then
still froze now and then, for 10 to 40 seconds. That came from a variable in Apple's source, `compressor_is_thrashing`, which two `goto` statements can jump over before it has received its first value. On Apple's devices it cannot matter, since no product
has both the phone's memory manager and a swap file. Ours did, for one evening, and read whatever the register held before.

macOS then turned the encryption of the swap on by itself, as it does on a Mac, and the kernel stopped: nobody had given it AES-XTS. The Pi's
cores have the instructions for it, and that became one more patch (0245). Three gigabytes now fill in ten and a half seconds, and Calculator opens beside them.

## A list that Apple keeps

A Mac runs some forty services that can do nothing on this board: Siri, Find My, Wallet, the analysis of photos. There is no Apple account here,
no Neural Engine, and we never talk to Apple's servers. So we told macOS to leave them at rest, with its own command, `launchctl disable`, and the first
minutes after a login became quiet.

Then we turned System Integrity Protection on, and one evening noticed that they were all back. The command still said yes. The wish was written on
the disk. At the next start it was gone, and the services ran.

`launchd`, the first program, reads a list as it starts: the services that may be disabled on a protected Mac. There are 62 names in it, and none of ours. For any other, it ignores
the wish, says so in a log that nobody reads, and tidies its file. The choice is right for a Mac. Here it costs two minutes of four busy cores.

We did not want to turn the protection off, nor to touch Apple's file on the disk. The kernel does a small thing instead: before it starts `launchd`, it reads that file into
memory, and puts there a list with 43 more names, in exactly as many bytes (0248). Every other service stays as protected as it was. A little application, [Pi Companion](https://github.com/elkir0/darwin-pi5/blob/main/tools/companion/README.md),
lets the person choose which ones to wake.

## The second screen that wanted to be first

This one is about displays. We wrote a driver for the Pi's second HDMI port. The port came up at the first try (with no monitor on
it yet: that test is still to come), and macOS gave it the Dock and the menu bar. Nothing we declared made it the main one.

The answer was in how a program asks the kernel for "all the displays". The kernel puts the services that match in a set and hands them out from the **end** of it. The last
one published comes out first, and WindowServer takes the first display it receives for the main one.

With the source, the repair is a function of a few lines: once the second screen is published, the first is taken out of the set and put back, so that it is the last, and
therefore the first (0247). It took longer to believe than to write.

## The scroll that closed the window

On the day the Pi first started by itself from its own disk, System Settings closed as soon as its list was scrolled. So did the Finder. macOS had left its last words in the
log: `Failed to create performance regulator work interval (error 1)`. Error 1 means "not permitted".

A work interval tells the kernel that a thread is drawing one picture after another. In macOS 27, AppKit asks for one in every application, at the first live scroll,
and ends the application if the answer is no. The source that Apple publishes says no to every program without a private entitlement. The header beside it says
otherwise: for some kinds of interval, the check is skipped. So we looked at what the kernel of macOS 27.2.1 really does. It does what the header says.

The repair is a dozen lines (0251), and it was not enough. A small program now asks the same questions of a Mac and of our kernel. In an emulator, before the
Pi saw anything, it found a second refusal a little further on, behind an `#if` for macOS that our build did not take. The answers are the same since, and the windows stay open.

## What it gives

Apple's own Sandbox, AMFI, Quarantine, EndpointSecurity and AppleSystemPolicy run on this kernel, and System Integrity Protection is on. We wrote a test
that asks the system 59 things it should refuse or allow, ran it on a Mac and on the Pi, and 56 answers are the same. The three that differ, and the
protections that need Apple's silicon, are [listed](../security-debt.md).

What it does not give: a sealed system volume, the hardware's own protections, security updates, or an Apple account. It has run on one board with 4 GB.

If you want to use macOS on a Pi, look at [Pectin](https://github.com/Cosmo/pectin) and [Project Malum](https://github.com/Cam396/ProjectMalum) first: they adapt Apple's
own kernel, they have an installer, and we learned much of the hardware from them. If you would like to change a line of the kernel and see what macOS makes of it, the
patches are [here](https://github.com/elkir0/darwin-pi5/tree/main/patches), each with its reason, and [`docs/building-xnu.md`](../building-xnu.md) says how to compile them.

<sub>Most of the code and of these notes were written with AI assistants, directed and tested on a real board by the author. The numbers come from the
runs in [`HIL_JOURNAL.md`](https://github.com/elkir0/darwin-pi5/blob/main/HIL_JOURNAL.md), failures included.</sub>

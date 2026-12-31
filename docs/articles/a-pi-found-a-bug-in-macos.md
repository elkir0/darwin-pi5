# A Raspberry Pi found a bug in macOS

On macOS 27, a program can stop for ever through no fault of its own. It asks the kernel for a thread, the kernel sends one, and then sends it back with nothing to do.
Whoever was waiting for that work waits for ever.

We met it on a Raspberry Pi 5. Then we looked for it on real Macs, and it is there: **on a Mac with an M4 and macOS 27.0.1, a program of less than 90 lines that uses
only Apple's public functions loses up to seven of its nine groups of queues in one minute.**

## Does your Mac do it too?

You need macOS 27 and Apple's command line tools. The test takes about a minute, changes nothing on the Mac and sends nothing. It is short: read it first.

```sh
git clone --depth 1 https://github.com/elkir0/darwin-pi5
sh darwin-pi5/tests/mac/try.sh
```

This is what our Mac says:

```text
Mac:                 Apple M4, macOS 27.0.1 (26A434)
The direct test:     the request was lost 3 times out of 3
An ordinary program: 7 of 9 groups of queues stopped for ever
```

[Tell us what yours says](https://github.com/elkir0/darwin-pi5/discussions/19), above all if it says 0.

## What was measured

| Machine | The direct test | An ordinary program |
|---|---|---|
| Mac, M4, macOS 27.0.1 | lost every time | 5 and 7 groups of 9 stopped in 60 s; 1, 4 and 5 in 40 s |
| The same Mac, with the kernel's guess taken out | | **0 of 9**, twice, in 40 s |
| Mac, M1, macOS 27.4 beta ¹ | lost, 5 of 5 | an older test: 6 runs of 40 stopped |
| Raspberry Pi 5, Apple's kernel of macOS 27.2.1, adapted ¹ | lost, 5 of 5 | the same older test: 10 runs of 100 |
| The same Pi, with our correction in the kernel ¹ | right, 15 of 15 | **0 of 100** |

<sub>¹ Measured by [Cam396](https://github.com/Cam396), the author of Project Malum, [on their own machines](https://github.com/Cam396/ProjectMalum/pull/96).</sub>

The second line matters most. It names a guess, explained below, that macOS sends to its kernel. We put a filter between the program and the kernel, which takes out that guess
and touches nothing else. With the filter there but letting the guess through, 6 groups of 9 stopped. With the guess taken out, none did.

## What happens

A program gives its work to **queues** (Apple calls this Grand Central Dispatch). A queue does one thing at a time, and the kernel lends it a thread when there is something to do.

1. Somebody puts work on a queue and does not wait (`dispatch_async`). The kernel is asked for a thread. It is on its way.
2. Somebody else puts work on the same queue and waits for it (`dispatch_sync`). To help, macOS 27 tells the kernel who it *thinks* is running the queue. It is a guess, and
   sometimes an old one: that thread has just left.
3. The kernel believes the guess. So the queue has an owner, and needs nobody.
4. The thread of step 1 arrives. The queue has an owner: it is given nothing, and goes away.
5. The owner never comes, since it had left. Asking again changes nothing, because the kernel has already noted that request.

The steps must fall within a few microseconds, so most programs never see it. A program that does see it shows no error. It just stops answering.

<details>
<summary><b>The same, for people who read kernels</b></summary>

A waiter in `_dispatch_event_loop_wait_for_ownership()` sends `kevent_id()` an `EVFILT_WORKLOOP` change with `fflags` 0x388: `NOTE_WL_SYNC_WAKE`,
`NOTE_WL_DISCOVER_OWNER`, `NOTE_WL_IGNORE_ESTALE`, and 0x200, a bit that the XNU source published so far does not have. Its `ident` is the guessed thread.

`filt_wlupdate()` takes the guess as `kqwl_owner` when there is no owner and no servicer, without looking at whether a thread request is pending. While an owner is known,
`filt_wlprocess()` gives out no event, so the thread that comes finds an empty list. A second `NOTE_WL_THREAD_REQUEST` with the same QoS returns before the lock and calls nobody.

- [`tests/guest/lost_request_guest.c`](https://github.com/elkir0/darwin-pi5/blob/main/tests/guest/lost_request_guest.c) sends the request and the guess in one call, so it fails each time.
  It speaks to the kernel directly, with functions that are not public.
- [`tests/mac/queue_stop.c`](https://github.com/elkir0/darwin-pi5/blob/main/tests/mac/queue_stop.c) uses public functions only. In a stopped group, all five threads are in `kevent_id()`, under
  `dispatch_sync_f()`, and no block is running.
- The queues must stand on another queue. With one plain serial queue in each group, the same program ran 37 million blocks and nothing stopped.

**The correction** is one more condition: take the guess only when no thread has been asked for. In our kernel it is in
[patch 0257](https://github.com/elkir0/darwin-pi5/blob/main/patches/0257-bsd-kern-the-guess-of-a-queue-s-owner-as-macOS-27-s-libdispatch-gives-it.patch). In Project Malum, which runs
Apple's own kernel, it is four instructions. What it costs: beside a request, the guessed thread is not lent the priority of those who wait. The thread that was asked for is.
</details>

## How a small board saw it first

darwin-pi5 runs macOS 27 on a kernel compiled from the source that Apple publishes. That source is a little older than macOS 27, and did not know about the guess. On our Pi,
`locationd` crashed at 8 starts of 13. That one was our kernel's fault, not Apple's.

So we gave our kernel the rule that Apple's kernel follows. It was better, but about one run of twelve of our test stopped for ever. With a closed kernel you would go on
looking for your own mistake. Here the file was open, and the rule itself was wrong.

Then we asked a Mac the same question, and it gave the same answer.

## What we do not know

- **How often it happens in real applications.** We know of none that freezes because of it. Our program is made to run into it, and does nothing else.
- **Which other versions have it.** We tried 27.0.1; Cam396 tried 27.4 beta, on an M1, and 27.2.1's kernel, on a Pi. macOS 26 has not been tried.
- **When it will be corrected.** It has been reported to Apple.

We do not see a security hole in it: the queues belong to one program, and it is that program that stops.

<sub>Found, tested and written with AI assistants, directed by one person with one Raspberry Pi. The numbers come from runs on the machines named above, on 29 and 31 December 2026.
[darwin-pi5](https://github.com/elkir0/darwin-pi5) is the macOS desktop on a Raspberry Pi 5, over a kernel you can read, change and rebuild. It is not affiliated with Apple.</sub>

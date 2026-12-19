# ADR 0015 — The `EndpointSecurity` boot task neutralised locally on the macOS route, until the durable road is ready

- **Status:** accepted (2026-12-11, the author: "on autorise le workaround (c) tout en gardant bien ça
  consigné, et pourquoi pas une solution plus pérenne une fois le reste maîtrisé")
- **Date:** 2026-12-11
- **Deciders:** the author; written by Claude (Opus 5.5)

## Context

On the macOS 13.5 route, the multi-user boot runs twenty `launchd` boot tasks and stops at the one
named `EndpointSecurity`: `endpointsecurityd` waits thirty seconds for `EndpointSecurityDriver`, a
service of Apple's `com.apple.iokit.EndpointSecurity` kext that our kernel does not load, exits 242,
and `launchd` panics on a required boot task (`logs/uart_20261211-061256.log`, the same under QEMU).

Q107 named three roads. On 2026-12-10 the author chose road (1), Apple's kext prelinked, and forbade
road (2), a stand-in service that answers and enforces nothing. Missions M3 and M4 then showed what
road (1) costs: a kernel variant at macOS's kext ABI (patches 0095 to 0097), a prelinker of ours
(`tools/prelink`), and a closure of eleven kexts that brings AMFI, Sandbox, Quarantine, AppleImage4
and CoreTrust with it — and with them a code-signing wall for a userland that is rewritten and
signed ad hoc. M4's first gate, macOS's own HFS+ through that prelinker, is not passed yet.

Every wall after `EndpointSecurity` — the volume model of macOS, `WindowServer` on our Metal device,
the first setup — is unmeasured, because nothing gets past it. Which of those walls decides whether
a desktop is reachable cannot be known while the boot stops there.

## Decision

1. **Road (c) is allowed as a local workaround**: on the macOS route, the `EndpointSecurity` boot
   task may be neutralised so that its failure no longer ends the boot. It is done on the author's
   own hardware and images, for his own use; no Apple server is contacted.
2. **Its scope is that boot task and nothing else.**
   - No stand-in: nothing answers as `EndpointSecurityDriver` or pretends to be an Endpoint
     Security client or provider. Road (2) stays forbidden.
   - AMFI, Sandbox and the rest of the kext's closure are not loaded, exactly as today, and none of
     them is made permissive. Making a loaded AMFI or Sandbox permissive is another decision, not
     taken here.
   - The FIPS self-test and every other boot task stay as they are.
3. **How it is done** is left to the mission that applies it, under four conditions:
   - the least invasive mechanism that works, chosen with `launchd`'s checks in mind (the program of
     a boot task must be a platform binary with the expected identity, `docs/facts.md`);
   - applied to the macOS image by its recipe (`tools/rootimage`, `scripts/mkcard-macos.sh`) outside
     the repository, never as Apple bytes committed;
   - reversible by the same recipe, with one switch to build the image without it;
   - visible: the image's fingerprint, the note of the mission and every bench log that runs it say
     that the task is neutralised.
4. **The durable road stays road (a′)**: Apple's kext closure prelinked on the kernel variant at
   macOS's kext ABI, with the code-signing question answered without switching a subsystem off (for
   example by translating Apple's signed pages in the kernel after their validation, which is itself
   a decision for the author). **Exit criterion:** once the rest of the boot to a desktop is
   understood, the neutralisation is removed and the closure takes its place; Q107 tracks it.

## Consequences

- The macOS route can be measured past twenty boot tasks: the volume model, `WindowServer` and our
  Metal device, the first setup.
- Endpoint Security clients on that root get no service while the workaround stands. Which of
  Apple's daemons are such clients, and what they do without it, is measured, not assumed.
- The security posture of the booted system does not change: no Endpoint Security and no AMFI before
  this decision (the kernel loads neither), none after it.
- The tvOS route is untouched.

## Alternatives considered

- **Wait for road (a′) to boot the closure:** the durable answer, kept as the exit, but it puts every
  later wall behind M4's unfinished gate and behind the AMFI question.
- **A stand-in service (road 2):** forbidden by the author's decision of 2026-12-10.
- **Stop the macOS route at twenty boot tasks (road b):** gives up the question the route exists to
  answer.

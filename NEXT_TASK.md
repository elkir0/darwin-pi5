# Next task — darwin-pi5 (2026-12-29, night)

> ## Where things stand
>
> Beta 05 is out (kernel `w124`, prelink `g1-sb92`, module `u103`, strict profile; `m27-ssd-22` to `-25`). After it, in this tree and in no
> release yet: each disk that the installer makes has an identity of its own (`CHANGELOG.md`, "After Beta 05"). The board is turned off.
>
> ## Next actions
>
> 1. **Beta 06.** The identity of the disks is the reason for it: two disks of Beta 05 or before on one Pi may stop the start. Before it goes
>    out: a kit from the public commit, a new disk in the emulator to `first boot: done`, and **the board started from a disk made by this
>    application**: the last one that did was made by Beta 03's.
> 2. **Never tried on the board, and somebody's hands are needed:** two disks at once (USB and NVMe), Photo Booth with a camera, a real USB
>    stick, a board of 8 or 16 GB, an NVMe disk, a second monitor, a Mac set to a wrong date in front of the installer.
> 3. **Known faults:** a restart takes 16 s before the kernel's end and macOS writes a `shutdown_stall` report each time (Q195); a mounted disk
>    image has no icon on the desktop (Q193); a desktop that freezes while the kernel goes on is not started again; shared folders of Windows.
> 4. **Ideas with a measure behind them:** what the Wi-Fi sends is held by some 145 µs a packet, so send several at a time; after a few failed
>    starts go back to the start files of before (the firmware's `tryboot`), for a payload that stops early is mended on a Mac only today.
> 5. **The bench:** `tools/bench/soak/soak.sh` counts the connections to the relay, which a board on Wi-Fi does not use, so every site is
>    `site-fail`: count Safari's own. The restarts are to be judged from the order to stop on, not from the next start on: Q198 escaped us
>    that way. The emulator's virtio driver sees one disk only: a second one goes on `--nvme-disk`.
> 6. **The installer:** a command that updates a disk without erasing it; then Windows and Linux.
> 7. **The neighbours**, read until the evening of 2026-12-29. Not looked into yet, at Project Malum: HDR films (#88), the view of a film's
>    texture (#93), the other drives shown only once the startup drive is mounted (#100).
>
> ## The list of 2026-12-27, for the record (`ROADMAP.md`, `HIL_JOURNAL.md`)
>
> 0. **By hand, first:** plug a monitor on HDMI0 (the micro-HDMI port beside the USB-C power) while `m27-hw-297` runs, and read `dtv screen2:`; click in Pi Companion, its restart included; Then pair a Bluetooth keyboard and a mouse (a speaker is paired and plays, `m27-hw-289`); plug what is at hand on the USB ports with `dtvusb=apple sbc=0x800` (`m27-hw-251`: the whole desktop runs on Apple's own stack), a hub, a second disk, a sound card, then decide whether the everyday profile takes it: it reads as fast in large blocks and slower in small ones than ours. Then start a Pi from a disk made by the installer (`docs/install.md`). The next free numbers: patch 0246, lot `m27-hw-291`, update `u96`, trust cache `pi93`, prelink `g1-sb67`, kernel `w106`, Mesa patch 0033.
> 1. **The strict profile is the usual start** (`strict.conf`, `m27-hw-281`): `set.sh` renders it with System Integrity Protection on. A new driver or module goes in by one start of the everyday profile first (`PROFILE=daily set.sh …`, `docs/boot-profiles.md`), for SIP refuses it. Left: the installer still starts *everyday* unless `--profile strict` is said; make *strict* its default once a disk that it made has started on a Pi in both (`docs/installer-factory.md`). As before: the relay and its list (`docs/web-access.md`), no account, no password.
> 2. **The GPU:** Chrome draws a page's animation at 30 images a second with it and 60 without (`m27-hw-280`): some 107 GPU jobs a frame, where Safari has 9; see what ends a job (`--disable-gpu-sandbox` lets the driver print its counters, and is slower still). WebGPU has no adapter in Safari. `dtvgpu_quick=3` is in the `daily` profile since `m27-hw-143` (21 to 24 % more on Toroid in two trials, nothing lost). Next: Toroid's 4,096 compute jobs a frame grouped in fewer; one job's binning over another's render is written and gains nothing to see (`dtvgpu_overlap=1`, `m27-hw-213` against `-214`). A film at 60 images a second stops at 54 to 56: a frame of WindowServer is 5 to 6 GPU jobs of about 3 ms, so fewer jobs a frame, or the surface shown without a copy, through the IOMMU of the display.
> 3. **Small faults seen:** the round buttons of an inactive window are drawn as thin arcs at times (with and without `dtvfbring`, `m27-hw-167`); the login window's background is green after the window server's death. (`locationd`, which crashed at one start in three and later at more, was the kernel's fault and not Apple's: patch 0257, Q194, `m27-ssd-18`.)
> 4. **USB:** the recovery of a command without an answer (patch 0209) has not been seen at work on the board: provoke one (a Stop Endpoint and a Command Abort on the real controller). The bound on the time of a recovery is in the lots from `m27-hw-123` on, not in `m27-hw-122`.
> 5. **From Pectin and Malum**, first what [the note of 2026-12-26](docs/research/2026-12-26-pectin-and-malum.md) keeps for later: raw pointers in argument buffers (Weather), compressed textures, `read()` of a cube texture, several NVMe commands at once, the facts macOS's Wi-Fi menu asks for. Then, from [the note of 2026-12-22](docs/research/2026-12-22-pectin-and-malum.md), in this order: the end of a frame by interrupt and a flip in its own frame (the ring of screen buffers is in since `m27-hw-165`; the GPU draws beside the copy since `m27-hw-203`); several NVMe commands at once. **The Wi-Fi** joined its first real networks on 2026-12-26 (`m27-hw-287`, `-289`); left: **join one from macOS's own menu** (`dtvwifi=2`, `m27-hw-290` lists them; its owner types the passphrase on the board; read `dtv air:` in the log: which key macOS gives, a PMK, cipher 6, or a passphrase, cipher 9, which is refused; a network with both WPA2 and WPA3 may be asked for as WPA3, refused too), then make it the usual one in `daily.conf`; with our tool a network of two bands is joined on the strongest access point, so 2.4 GHz at -26 dBm was taken before 5 GHz at -28: prefer 5 GHz when it is strong enough (`dtv_cyw43455.c`, the choice of `best`), then measure the speed again; an hour of use, and a join tried again after a loss. The fan's smoothing and the hardware watchdog, on request, are in too (`33c0275`). Our four pull requests of 2026-12-22 (Malum 47 and 48, Pectin 35 and 36) are merged, and Malum 50 since 2026-12-23; Pectin 42 (the vertical sync's type) and 43 (barriers in partial groups, and groups of more than 256 threads) are open.
> 6. **The boot line** is cut in two since kernel `w87` (patch 0238): 493 of the 1,023 bytes are in use, the rest is in the device tree (`docs/boot-profiles.md`).
> 7. **The Underscan slider** is in the `daily` profile since `m27-hw-230` (`dtvfbmodes=2`), and its value comes back at boot since `m27-hw-231` (`tools/guest-update/display-keep`, in the update `u86`): macOS itself does not save it here (`docs/facts.md`). A value moved less than about 5 s before a restart can be lost, since the program hears of a move when WindowServer writes its file. After a move the picture is a little soft until the next restart, for WindowServer keeps the buffers it has (`docs/facts.md`). Two things are not tried: a second display, and a television unplugged and plugged in again.
> 8. **A kernel with a barrier in a partial group** no longer stops the GPU (`m27-hw-226`). What a SIMD-group or a quad is numbered in such a group still leaves holes where an Apple GPU packs its threads.
> 9. Still open from before: a real television for the sound and for the Underscan slider, HiDPI modes and the list in System Settings by hand.
>
> A group of more than 256 threads is refused by our driver, which says so (`maxTotalThreadsPerThreadgroup` = 256); Apple's GPUs, Pectin and Malum take 1,024.
> 10. **The installer, before it is given to others** (`docs/installer-factory.md`, its list): a whole run from a restore image, with a kit that was unpacked elsewhere; the login window without the automatic login; three more starts and an evening of use; a second person; a real `update` command, from what brought `u96` and `u97` to the disk (`m27-ssd-07`); what the screen says while macOS shuts down, so that nobody unplugs the drive too soon.
>
> Done on 2026-12-27: the first starts of a board from a disk of the installer, macOS's Wi-Fi menu, a USB disk that goes away stays away (`m27-ssd-01` to `m27-ssd-06`).
>
> Done in the night of 2026-12-26: the services at rest under System Integrity Protection, Pi Companion, the second screen, hidden Wi-Fi networks, a halted Wi-Fi card started again, whole Bluetooth packets (`m27-hw-291` to `m27-hw-297`).
>
> Done in the night of 2026-12-25: the swap, what dyld may load, System V IPC, the clock, the order of command buffers, occlusion queries, the GPU out of its four-sample mode, Chromium's programs on the GPU (`m27-hw-261` to `m27-hw-280`).
>
> Done in the night of 2026-12-24: the loader in 0.6 s, the start of applications without the 5 s wait, the disk at 299 MB/s, the web without a list of sites, the Bluetooth chip, the ground for a board of 8 GB, the installer factory (`CHANGELOG.md`, `m27-hw-233` and after).
>
> Done in the night of 2026-12-23: the chip's HEVC decoder, the film's pace, partial copies, the shaders on disk, the Underscan slider, the surfaces of a screen recording (`m27-hw-173` to `m27-hw-220`).
>
> Done on 2026-12-22 in the evening: `PerfPowerServices`, the widgets (Q189) and the icons composed anew (`m27-hw-150` to `m27-hw-162`); the images flipped between three buffers (`m27-hw-165` to `m27-hw-172`).
>
> A lead not opened yet: Pectin's issue 44, Weather's particle shaders take argument buffers (`air.indirect_buffer`); see whether our translator takes them.
>
> The older notes below are kept for the record.


> ## Le premier bureau de macOS 27.2.1 sur notre noyau (2026-12-17, Q168 répondue, branche `macos-27`, QEMU seul)
>
> - **Atteint et mesuré (`m27-mu-37`, base `base-27.2.1-gpt-gpu3.img`, noyau `w20` = patchs jusqu'à 0159,
>   prelink `g1-x`, `--max-vnodes 132096`, 1280×800, un cœur, 3600 s) :** à T+55 min le framebuffer porte la barre
>   de menus du Finder, l'étiquette « Macintosh HD » et le Dock avec le Finder et la Corbeille, sur fond noir
>   (capture `work/m27-mu-37-t055.png`, arbre de banc hors dépôt). Premier contenu de bureau vers T+30 min sous
>   QEMU. **La recette complète et reproductible est dans `configs/macos-27/lab/README.md`** (base `gpu3`, noyau,
>   prelink `g1-x` et ses arguments, ligne de démarrage, `--max-vnodes`, durée, lecture du framebuffer à
>   `0x23f000000 − 0x40000000`) ; la chaîne des causes corrigées une à une est dans `docs/open-questions.md`
>   (Q168) et `docs/facts.md` : vnodes `xsmall` 1024 + jetsam (`m27-mu-30` → `m27-mu-31`), `UserAccountUpdater`
>   attendu sans fin (`reports/q168b`/`q168c`/`q168d`, patch 0159 `dtvhidepath`, `m27-mu-34`), boucle de
>   WindowServer sur la matrice de couleur (slot 343, prelink `g1-x`, `m27-mu-35`), plantages de `loginwindow`
>   avec Metal → `dtvmetal_procs=WindowServer` (`m27-mu-36`), veille de l'écran → préférences du labo sur Data
>   (base `gpu3`, `m27-mu-37`).
> - **Patchs 0158 et 0159 exportés** (`darwintv-12377` `285c896` et `5478bd0`, non commités ici) ; ligne de dette
>   `dtvhidepath` dans `docs/security-debt.md` (ADR 0019).
> - **Suite, dans l'ordre :** **Q179** le fond d'écran (les extensions `WallpaperAerials`/`Dynamic`/`Gradient`
>   meurent en `SIGTRAP` dans `libxpc _xpc_main+0x450`, `reports/q168f`) ; **Q180** le fond du Dock et l'icône du
>   disque sur la trame de `m27-mu-37` ; **Q181** plusieurs cœurs (le DTB du loader ne décrit qu'un `cpu@0` alors
>   que QEMU en lance quatre, `reports/q168e`) ; puis le **HID jusqu'à la fenêtre de connexion** (décision du
>   2026-12-16 au soir, toujours valable). Q178 reste à surveiller (`sched_prim.c:813` de `m27-mu-24`).
> - **Commandes exactes (labo, hors dépôt) :** `work/run-mu37.sh` (boot `m27-mu-37`) ; base : `work/mubootgpt.sh
>   m27-mu-37 --base $W/apfs/base-27.2.1-gpt-gpu3.img --kernel $W/prelink/g1-x.macho --fb 1280x800
>   --max-vnodes 132096 --seconds 3600` avec `EXTRA_LINE="dtvmetal_software=1 dtvmetal_generic=1 dtvmetal_fc=1
>   dtvhidepath=/System/Library/CoreServices/UserAccountUpdater dtvmetal_procs=WindowServer"` ; captures
>   `work/fbsnap.py m27-mu-37 300`.

> ## Recentrage du 2026-12-16 au soir : l'écran d'abord
>
> - **Décision d'the author :** G3 est mis de côté pour plus tard (son état est prouvé et commité, voir plus bas).
>   La priorité est un résultat visible, une recette même imparfaite pour rallier d'autres développeurs :
>   d'abord que `WindowServer` compose sur le framebuffer (**Q168**, écran noir), puis le HID jusqu'à la
>   fenêtre de connexion.
> - **Où en est Q168 (mesures du soir, sans G3, noyau `w18`) :** le chemin des pixels marche
>   (`swap_begin_gated` → `dtvPresent` recopie la surface vers `0x23f000000`, 16 020 trames dans `m27-mu-22`) ;
>   le mode `16383 x 16383` lu par WindowServer est sans effet (le même sur la route HFS qui dessinait). Un boot
>   de 35 min (`m27-mu-28`) finit noir, sans session ; `SecurityAgent` (la fenêtre de connexion) démarre vers
>   T+7 min mais WindowServer lui refuse le premier plan (`not in the list of permittedFrontASNs`). Avec la
>   mesure de `dtvPresent` (prelink `g1-u`), `m27-mu-29` présente 11 160 trames, **toutes `nonblack 0/1024`**,
>   et `DtvMetal` confirme une surface rendue noire opaque : le noir est dans ce que CoreAnimation rend.
> - **Prochaine étape :** savoir si CoreAnimation a des couches à dessiner (la fenêtre de `SecurityAgent`
>   tenue hors du premier plan) ou si `DtvMetal` perd ses tracés ; rapport d'enquête
>   `work/mission-apfs/reports/q168/RAPPORT.md` (banc, hors dépôt).

> ## La relance du 2026-12-16 : conteneur iSC sur disque GPT — M2, M3, G3 noyau par bit, M4 (ADR 0023)
>
> - **Atteint et prouvé :** **I1** (`m27-isc-01`) — le noyau lit le GPT (`IOGUIDPartitionScheme`,
>   `Container@2`), voit le conteneur iSC et le rôle xART posé hors ligne par `tools.rootimage.apfsrole`
>   (`"Role" = ("xART")`, `RoleValue` 256) ; **M2** (`m27-mu-06`) — boot multi-utilisateur sans panique en
>   12 min, Data monté sur `/System/Volumes/Data`, `loginwindow` (pid 105), `opendirectoryd`, `configd`, `logd`
>   vivants, sonde récoltée dans `/private/var/tmp/dtv-probe/` ; **M3** (`m27-mu-04`) —
>   `fipspost_post:229: all tests PASSED (1313 ms)` sous `dtvpacpager=1`. **G3, moitié noyau, par bit** : bit 2
>   franchi avec `/options` + l'image NVRAM dans l'ADT (`m27-g3-09`, Q171 répondue) ; bit 8 —
>   `__PLK_DATA_CONST`/`__DATA_CONST` gardés inscriptibles jusqu'à juste avant `launchd`, la politique AMFI
>   d'Apple s'enregistre (`registered before launchd: yes after 0 ms`, `m27-g3-11`, Q172 à cet état) ; bit 4
>   déplacé après l'AMFI d'Apple, le runtime du trust cache monte (`m27-g3-14`) puis faute de l'AMFI dans
>   notre trust cache xnu-8796 (Q173, répondue le soir même, voir ci-dessous). **M4 prouvé et reproduit** (`m27-mu-12`, `m27-mu-13`, noyau `w12`,
>   `base-27.2.1-gpt-gpu2.img`, Q175 répondue) — sous `dtv_permissive_on()`, `mac_dtv_rootless.c` approuve
>   `/Library/GPUBundles` pour `KernelExtensionManagement` (ADR 0019, patch 0151) ; Metal charge
>   `DtvMetal` dans `WindowServer`, qui compile sur softpipe les pipelines CoreAnimation
>   (`com.apple.coreanimation.PBGRA_…`) ; `WindowServer[206]` vit 11 min 05 s et `loginwindow[105]` 13 min 32 s
>   dans `m27-mu-12`, `WindowServer[233]` 12 min 22 s et `loginwindow[104]` 15 min 32 s dans `m27-mu-13` (sonde
>   `20261216T182428Z` : `loginwindow` 104 `07:07`, `WindowServer` 233 `03:59`), sans sortie ni `dtv crash`.
>   L'écran reste **noir** (framebuffer tout à zéro à l'offset `0x1ff000000` : rien de composé, Q168 ouverte).
> - **G3 complet (soir du 2026-12-16) :** **Q173 répondue** (w13 + w15, patch 0156 : types de
>   requête 0 à 3 passés à l'AMFI d'Apple dans `bsd/kern/kern_trustcache.c` et `osfmk/arm/pmap/pmap.c` —
>   l'AMFI 27.2.1 demande un type 3 que l'en-tête du KDK ignore, ligne `dtv: trust cache query type 3 passed to
>   Apple's AMFI (ADR 0023)` ; `m27-g3-22` (w16, masque 14) : `loaded external trust cache module: 0`,
>   `__PLK_DATA_CONST and __DATA_CONST read-only now`, plus `invalid query type` dans `m27-g3-19` à `m27-g3-21`).
>   **Q174 répondue** (`reports/q174`) : `libignition` est liée dans `/usr/lib/dyld` ; avant sa première étape
>   elle fait un seul `sysctlbyname("security.mac.img4.ignition_blob")` ; AppleImage4 enregistre cet OID mais ne
>   publie le blob de 132 octets qu'avec un manifeste iBoot, son `start` s'arrête à `root power domain not yet
>   available: 19`, et son handler attend sans fin (`lck_mtx_gate_wait` sans échéance, puis
>   `while (!flag) IOSleep(1)`). Assouplissement ADR 0019 (w16, `bsd/kern/kern_newsysctl.c`, `name2oid()`, patch
>   0154, ligne de dette dans `docs/security-debt.md`) : sous `dtv_permissive` et `dtvignitionblob=0`
>   (défaut), ce seul nom répond `ENOENT` comme sur le boot qui passe, ligne
>   `dtv: security.mac.img4.ignition_blob hidden: …`. **G3 noyau complet en mono-utilisateur** (`m27-g3-22`, w16,
>   masque 14) : montage racine, trust cache, libignition (`ignition blob not available`, étapes `hello`, `preboot`,
>   `cryptex1 sniff: ignition failed: 8` comme sans G3), `launchd`, `*** Single-user boot ***`. **G3 multi-utilisateur
>   `dtvapplesec=15` prouvé jusqu'à `loginwindow`** (`m27-mu-17`, w17) : `loginwindow[106]` lancé 11:37:52,
>   vivant à la dernière ligne de `launchd` 11:51:25 (13 min 33 s), sonde `etime 08:27`. Sous G3, `WindowServer`
>   (uid 88) plantait en boucle (`m27-mu-16` : 9 fois en 200 s, SIGSEGV `far 0x10` dans
>   `_work_interval_instance_alloc+0x4c` ← `SkyLight _SLXServer+0x440`, `priv_check_cred(PRIV_WORK_INTERVAL)`) :
>   l'AMFI d'Apple 27.2.1 n'a **aucun** `mpo_priv_grant` — sur macOS c'est le Sandbox d'Apple qui accorde
>   `com.apple.private.kernel.work-interval` (`reports/g3-privgrant`) — et notre octroi vivait dans notre
>   politique AMFI, éteinte par le bit 8. Correctif (w18, `bsd/kern/amfi_static.c`, patch 0155) :
>   `mpo_priv_grant` porté par notre politique Sandbox, entitlement lu par `IOCurrentTaskHasEntitlement`.
>   **Prouvé et reproduit :** `m27-mu-18` (w18, masque 15) imprime
>   `dtv: privilege 1008 granted to WindowServer by com.apple.private.kernel.work-interval`, puis
>   `dtvmetal[WindowServer 108]` et `[208]` ; sonde : `loginwindow` pid 105 `etime 11:22`, `WindowServer` pid 208
>   `etime 08:56`, aucune sortie ni plantage. Reproduction `m27-mu-22` : `WindowServer[210]` lancé 12:27:03, vivant
>   à la dernière ligne de `launchd` 12:41:48 (14 min 45 s), `loginwindow[105]` 17 min 18 s, 247 lignes `dtvmetal`.
>   Non-régression sans G3 avec w18 : `m27-mu-20` (octroi et Metal présents). **WindowServer sous G3 complet, avec
>   Metal : prouvé.**
> - **Ce qu'il a fallu :** une vraie base GPT (`isc-xart.img` par `newfs_apfs` + `apfsrole set` + `gptdisk build`
>   → `base-27.2.1-gpt.img` : p1 iSC, p2 notre conteneur `m27-isc-01`/`m27-mu-04`) ; les passages dans l'invité
>   `pass-isc.sh`, `pass-tpl2.sh` (`pax -rw -pe -k` du gabarit `/System/Library/Templates/Data`, `cp -Rpn` tué
>   sur SIGSYS par l'appel système 214 `fchflagsat`, `nosys` dans `xnu-12377`, `m27-tpl-01` — cause mesurée sur
>   `chflags` dans `m27-gpu-02`, la ligne `dtv quarantine: cp op 82` était une coïncidence ; patch 0152
>   dans `w12`, **exercé et prouvé dans l'invité** (`m27-fcf-01`, noyau `w14` : `chflags uchg` → 0 et `uchg` dans
>   `ls -lO`, `chflags nouchg` → 0, `cp -Rpn` de `/Library/GPUBundles` → 0, `chflags -R restricted` → 0 et
>   `restricted` sur `DtvMetal.bundle`, aucun SIGSYS)), `owners-data-dirs.tsv` (21 répertoires aux propriétaires
>   du gabarit d'Apple) ; les bases nommées `base-27.2.1-gpt{,-xart,-tpl,-own,-gpu,-gpu2}.img` dans `work/apfs/` ;
>   `/options` + NVRAM dans l'ADT (`tools/adt/adt.py`, `tools/adt/nvram.py`) ; les noyaux `work/kernel.variant-w7`
>   à `w18` et les prelinks `g1-h` à `g1-t` (patchs 0148-0157).
> - **Commandes exactes :** boot multi-utilisateur : `work/mubootgpt.sh m27-mu-04 --base
>   work/apfs/base-27.2.1-gpt-xart.img --kernel work/prelink/g1-g.macho` (clone frais `cp -c`, `--multiuser
>   --mem 8`, ligne `dtvcrash=1 dtvsha3=1 dtvtrap=1 dtv_permissive=1 ipc_control_port_options=0 rootauth=0
>   dtvpacpager=1`, tags `multiuser=APFS-GPT-ISC security=PERMISSIVE-ADR0019`) ; boot G3 :
>   `work/g3bootgpt.sh m27-g3-11 8 work/prelink/g1-j.macho` (clone de `base-27.2.1-gpt-own.img`, mono-utilisateur,
>   `dtvapplesec=8`, tags `g3=APPLESEC-8 applesec=0x8`) ; passages : `work/mission-apfs/boot-isc-01.sh`,
>   `boot-tpl-02.sh`, `boot-own-01.sh`, `boot-gpu-01.sh`.
> - **Q177 répondue (soir du 2026-12-16) — un interblocage dans la passe `IOBSD`.** Le dump de `dtvpanicall=1`
>   (`m27-mu-19`, 50 threads, patch 0153 dans w17 ; `reports/q177/RAPPORT.md` dans l'arbre de banc) : APFS
>   `is_arv_enabled()`, au démarrage du conteneur iSC, attend `resourceMatching("IOBSD")` **sans délai** en tenant
>   **le mutex global d'APFS** ; la passe de correspondance `IOResources` déclenchée par `IOBSD` démarre ses
>   candidats (tous de score nul, donc dans l'ordre du catalogue) `AppleMobileFileIntegrity`, puis
>   `com_apple_filesystems_apfs` (dont le `start` → `apfs_sysctl_register` prend ce mutex), `IOSurfaceRoot`,
>   `AppleImage4`… Sous G3, l'AMFI d'Apple (et AppleImage4) allongent la passe ; si le conteneur prend le mutex
>   avant le `start` d'APFS, le cycle se ferme : `!BSD`, `Still waiting for root device`, panique.
>   `DtvMobileFramebuffer` (via `IOMobileFramebufferLegacy::start`) attend `IOSurfaceRoot`, de la même passe :
>   conséquence, pas cause. Sans G3, la passe est rapide : jamais vu. **Correctif : l'ordre de la passe, sans
>   toucher au kext d'Apple** — nouvelle option `tools/prelink --probe-score BUNDLE_ID:IOClass=N` (pose
>   `IOProbeScore` dans une personnalité ; IOKit trie les candidats par score décroissant) ; prelink `g1-t` =
>   `g1-s` + `--probe-score com.apple.filesystems.apfs:com_apple_filesystems_apfs=1000`. **Mesuré :** avant,
>   4 boots G3 multi-utilisateur sur 8 bloquaient (`m27-mu-14`, `15`, `19`, `21` ; passaient `16`, `17`, `18`,
>   `22`) ; après, `m27-mu-23` à `27` : **montage racine 5 sur 5**, `apfs_sysctl_register` avant `is_arv_enabled`
>   dans les cinq ; 4 atteignent `loginwindow` avec l'octroi et `DtvMetal`. Le cinquième (`m27-mu-24`) a paniqué
>   **après** le montage sur `Non-monotonic time: last_dispatch … @sched_prim.c:813`, une première dans tous les
>   journaux du labo, pendant que l'hôte faisait tourner un prelink et des tests : **Q178 ouverte** (à surveiller ;
>   hypothèse : charge de l'hôte avec `-smp 4`).
> - **Prochaine étape :** **Q168** (rien n'est composé sur le simple-framebuffer malgré `DtvMetal` actif dans
>   `WindowServer`, framebuffer tout à zéro à l'offset `0x1ff000000`) ; **Q178** (la panique `sched_prim.c:813` de
>   `m27-mu-24` : rejouer le boot `g1-t` hôte au repos, puis `-smp 2`, compter sur dix boots) ; côté outillage,
>   Q176 (le bon décalage est `fb − 0x40000000`, `qemufb read` pas encore corrigé) ; **Q153** (la sortie 0 de
>   `WindowServer` dans les premières minutes, plus vue que sans G3) ; puis la **réécriture PAC** et la **carte**
>   (ADR 0023, P4 puis P8).
> - **Commité le 2026-12-16 (sur la demande d'the author, non poussé) :** les patchs 0148-0157
>   (`darwintv-12377` `c78b2a9..77f95f6`, aller-retour de la série vérifié) et les outils de la relance
>   (`gptdisk`, `apfsrole`, `adt/nvram`, `prelink --probe-score`, la mesure de `dtvPresent`) ; rien ne demande
>   de `sudo` ni de changement de disque hôte.

> ## Le groupe de volumes APFS et le mur de `mount-phase-1` (ADR 0023, 2026-12-16)
>
> - **Gagné (M1, `work/m27-vg-08`) :** les volumes System et Data de l'image de restauration 27.2.1 forment un
>   groupe de volumes APFS, lié dans l'invité par notre client utilisateur (`methodContainerVolumeGroupAdd`,
>   sélecteur 41, `kr=0x0`) ; `scripts/apfs-guest-pass.sh` clone l'image (`cp -c`), dépose `dtv-apfsvg` dans
>   `Preboot/<GROUPE>/dtv/`, lance le pass (`getrole`, `vgadd`, les 36 `chown` du manifeste), puis `halt` — le
>   volume Data est un montage système, `umount` est refusé (`MNTK_SYSTEM`) et seul `vfs_unmountall(system)` du
>   chemin d'arrêt valide les écritures. Vérification côté hôte avec `diskutil mount readOnly -mountOptions owners`
>   (sans `-mountOptions owners`, APFS monte `noowners` et tout paraît appartenir à l'utilisateur du montage) :
>   36 entrées sur 36 conformes. Le groupe prend l'UUID du volume Data (`2729E29D-DF02-4E4B-89CF-6E5159EA36B6`).
> - **Bloqué (M2) :** la tâche de boot `mount-phase-1` de `launchd` (`/sbin/mount -P 1`, `apfs_boot_mount`
>   d'Apple) monte Preboot, échoue sur le volume de rôle `c0` (`volcnt = 0`, ignoré), puis meurt sur l'étape xART :
>   `get_apfs_node:351: Timed out waiting for node with role 5 on 69646961-6700-11AA-AA11-00306543ECAC`,
>   `mount_by_role:409: failed to get path for role 256 on iSC`, `mount_phase_one:1924: xART volume mount failed`,
>   `SIGABRT`, puis panique du noyau sur l'échec de la tâche de boot (`m27-mu-01` à `m27-mu-03`). Le registre d'un
>   boot dit pourtant que les volumes publient bien leurs rôles (`Role` `("System")`/`("Data")`, `RoleValue` `1`/`64`,
>   `m27-mp-04`) : l'étape demande donc le conteneur APFS « iBoot System Container » (iSC, partition GPT de type
>   `69646961-6700-11AA-AA11-00306543ECAC`), pas le disque racine. Questions Q169 et Q170.
> - **Mesuré sur la moitié de G3 (`dtvapplesec=`, patch 0147) :** bit 1 (`m27-g3-01`) — le kext de
>   corecrypto démarre, son autotest FIPS tourne dans l'image préliée et le boot va jusqu'au shell, sans le `-2074`
>   de Q110 (`tools.prelink --fips-reseal`) ; bit 2 (`m27-g3-02`) — AppleImage4 démarre, enregistre sa politique puis
>   prend une lecture nulle (`pc 0xfffffff008fdd6a0`, `far 0x0`) ; bit 8 (`m27-g3-03`) — nos deux remplaçants AMFI
>   s'effacent (`amfi: stand-in off …`, `amfi: the policy of ours is off …`) et le démarrage d'Apple échoue dans la
>   région statique du noyau (`pc 0xfffffff0091b32c0`, Q172) ; bit 4 seul (`m27-g3-04`) — panique
>   `image4 interface not available @kern_trustcache.c:584` (Q173). **G3 entier reste ouvert** : il demande le boot
>   multi-utilisateur que M2 bloque, donc M3 et M4 aussi.
> - **État du dépôt :** la branche `macos-27` est poussée jusqu'à `0389a94` (la mention « non poussé » des
>   encadrés ci-dessous est périmée) ; le travail du 2026-12-16 est commité sur l'accord d'the author, avec les patchs
>   0146 (`CONFIG_FIRMLINKS=1`, variante macOS seulement) et 0147 (le masque `dtvapplesec=`, bits 1/2/4/8) exportés ;
>   non poussé.
> - **Prochaine action exacte :** désosser `apfs_boot_mount` depuis la cache dyld partagée autour de ses chaînes
>   `Role`, `roles`, `xART` et `on iSC` (`tools/dyldcache` : `DyldCache(dir).image_named(…)`, `image.text_size`,
>   `cache.read(addr, size)`), puis décider entre une seconde partition du type `69646961-6700-11AA-AA11-00306543ECAC`
>   dans l'image (un volume de rôle `0x100` par `newfs_apfs -s xart`) et un constat que l'étape ne peut pas être
>   satisfaite sur cette carte. (Dépassé le jour même : le code est dans l'exécutable `apfs_boot_util`, qui monte
>   xART sans condition ; la relance donne au disque un vrai conteneur iSC.)


> ## Le virage APFS (ADR 0023, 2026-12-15) — remplace la mission de la racine minimale ci-dessous
>
> - **Décision d'the author :** tout le système d'Apple sur APFS (le conteneur OS de l'image de restauration, Data,
>   Preboot avec les cryptex, VM), les kexts de sécurité d'Apple sur notre noyau (APFS, Sandbox, AMFI,
>   AppleImage4, Quarantine), notre propre réécriture PAC *après validation* dans le noyau (un pager sur le
>   modèle d'apple_protect), et le code des voisins repris et crédité (Malum, MIT ; le portage OnePlus Pad,
>   BSD-2-Clause-Patent / APSL-2.0). Voir [ADR 0023](docs/decisions/0023-whole-system-on-apfs-apple-security-pac-after-validation.md)
>   et les trois études `docs/research/2026-12-15-pivot-*.md`.
> - **Ne plus faire grandir la racine minimale** (listes de fermeture, `include-trees`, polices, éditions du labo) :
>   elle reste telle quelle jusqu'à G1, puis elle est retirée. `b0440f4` (les îlots de stubs du cache) n'est pas
>   mesuré au boot ; il sert tant que la réécriture hors ligne vit.
> - **Phases et barrières** (tableau de l'ADR) : P1 prelinker (FIPS re-seal, `--rebind`, pointeurs intérieurs,
>   racines) ; P2 couche KPI du noyau ; P3 disque virtio-mmio, recette APFS par clone, données de boot et trust
>   cache → **G1** : APFS monte le System depuis le disque virtio, `launchd` jusqu'au shell ; P4 pager PAC →
>   **G2** : pièges PAC −95 % ; P5 AMFI/Image4/trust caches réels → **G3** ; P6 Sandbox et Quarantine → **G4** ;
>   P7 le bureau sous QEMU ; P8 la carte.
> - **Première vague : intégrée le 2026-12-15 au soir** (six workers, relus et rejoués, au ledger) :
>   P1 prelinker `3ecedfc` (FIPS re-seal, `--rebind`, `--allow-interior-pointers`) ; P2 couche KPI = patches
>   0137-0140 (OnePlus #26, #31, #33, #43) ; pager PAC = patches 0141-0143 (`dtvpacpager=1`, éteint par défaut) ;
>   données de boot + trust cache fusionné `74f04d4` ; recette APFS par clone `f360523` ; pilote virtio
>   `DtvVirtioBlock` (merge `f25b9e9`, deux bogues corrigés à la relecture). Noyau combiné
>   `work/kernel.variant-w1` : 0 avertissement dans notre code, 0 symbole indéfini ; la fermeture à 15 racines
>   (apfs, sandbox, quarantine, dataless) se prélie **sans aucun nom non résolu** et corecrypto re-scellé
>   (`work/prelink/w1-check.macho`). Base APFS construite : `work/apfs/base-27.2.1.img` (64 Gio creux, 21,5 Go
>   utilisés), UUID dans `base-27.2.1.json`. Rien n'est encore booté.
> - **G1 et G2 passés le 2026-12-15 au soir, en mono-utilisateur** (`work/m27-g1-07.log`, `work/m27-g2-01.log`) :
>   l'APFS d'Apple monte le System (`/dev/disk1s1`, UUID `368C57E1…`, lecture seule) depuis notre disque virtio,
>   `launchd` monte Preboot, dyld mappe le cache partagé du cryptex OS, shell `-sh-3.2#` ; `sw_vers` 27.2.1
>   (26B131), `kern.bootuuid` = l'UUID de Data. Le shell arrive en quelques secondes d'horloge. **G2** : au premier
>   rapport des compteurs (T+30 s, mêmes commandes), 1 925 072 pièges PAC sans le pager, 5 402 avec `dtvpacpager=1`
>   (**−99,7 %**) ; `kern.dtv_pac_pager` : 5 064 pages, 120 165 mots réécrits, 108 mappings, corecrypto laissé vierge.
> - **Ce qu'il a fallu (commité le 2026-12-15 sur l'accord d'the author, non poussé) :** (1) `DtvVirtioBlock` : la table des registres
>   virtio-mmio était fausse après `DeviceID` (Features/FeaturesSel inversés, QueueReady 0x44, Notify 0x50, Status
>   0x70, adresses 0x80/0x90/0xa0) — « slot 31 refused the negotiated features » (`m27-g1-02`) ; capacité lue en deux
>   mots sous `ConfigGeneration`. (2) Patch 0144 : `rootauth=0` + `lp-sip1` excusent le refus d'APFS d'authentifier le
>   System non scellé (sa ligne dans `docs/security-debt.md`). (3) Patch 0145 : notre noyau est compilé pour une cible
>   embarquée, son chemin de Preboot était `/private/preboot/Cryptexes` ; la variante macOS prend
>   `/System/Volumes/Preboot/Cryptexes`. (4) Un dossier de groupe vide `Preboot/<UUID de Data>/` et
>   `--volume-group-uuid` = cet UUID : sans lui libignition échoue (ENOENT) ; avec lui son étape cryptex1 échoue sans
>   gravité (« ignition disabled »). La recette le crée désormais (`scripts/mkapfs-macos.sh`, clé `preboot_group_uuid` du JSON ; worker `vibe-large`, relu et rejoué).
> - **Appris :** la Sandbox d'Apple ne peut pas être une racine tant que nos remplaçants tournent : son démarrage
>   appelle l'AMFI d'Apple, qui réenregistre l'interface AMFI déjà tenue par le remplaçant → panique « AppleMobileFileIntegrity
>   interface already set » (`m27-g1-01`). Prelink de G1 : `work/prelink/g1-e.macho` (14 racines, sans Sandbox ni
>   Quarantine), noyau `work/kernel.variant-w3`. La chaîne de version du noyau est figée au 13/12 (`6fa2f29`) : à
>   régénérer.
> - **Commande de G1 (labo) :** clone de la base + dossier de groupe, puis `python -m tools.qemuboot disk NAME --kernel
>   work/prelink/g1-e.macho --disk work/apfs/NAME.img --root-volume-uuid 368C57E1-2C56-4EE3-8238-AA5CA2E8187D
>   --preboot-volume-uuid 36B21AB1-145C-410F-8D8C-3A834AC510E6 --volume-group-uuid 2729E29D-DF02-4E4B-89CF-6E5159EA36B6
>   --apfs-route --mem 6 --machine-identifier --sleep-disabled --host-time --loader …/loader8-qemu-virt-dtb-payload128M.img
>   --line-append "dtvcrash=1 dtvsha3=1 dtvtrap=1 dtv_permissive=1 ipc_control_port_options=0 rootauth=0 [dtvpacpager=1]"`.
> - **Prochaine étape :** le multi-utilisateur sur APFS (sans `-s`) : Data n'est pas monté (pas de groupe de volumes,
>   `/Applications` vide) ; soit la liaison du groupe (étape root), soit le montage de Data par `apfs_boot_util`/notre
>   noyau comme chez OnePlus (#39, #38, #134). Puis vague 2 (trust cache, garde des remplaçants, Sandbox d'Apple).
> - **Étapes root pour the author (pas avant la session, pas pour G1) :** `scripts/mkapfs-macos.sh --print-privileged
>   --out work/apfs/base-27.2.1.img` imprime les `chown` des fichiers du compte et la liaison du groupe de volumes
>   System+Data (sélecteur 41 d'AppleAPFSUserClient, outil à construire d'après `malum-xlate/apfs_grow.c`).
> - **Vague 2 (après G1) :** runtime du trust cache (patch 0018 à lever) — et alors la ligne de
>   `docs/security-debt.md` pour les catégories de contrainte effacées (ADR 0019) ; garde des remplaçants
>   (0131-0136) quand les kexts d'Apple s'enregistrent ; ordre de démarrage d'AMFI ; retrait de la racine minimale.
>   Les traces de Apple (trust caches, BuildManifest) sont dans `darwintv-apple/macos27/apple-local/26B131/`,
>   jamais dans le dépôt.
> - **Disque du labo :** 123 Gio libres le 2026-12-15 au soir (images de banc du 13/12 supprimées sur l'accord d'the author) ; la base APFS se fait par clone (`cp -c`) de l'image déchiffrée, chaque
>   boot par clone de la base : la place n'est plus le mur. `grown.dmg` (8,4 Gio, `$TMPDIR/dtv-overlay.h56xamv3/`)
>   attend toujours la décision d'the author.

## Archive du matin — la racine minimale

> ## Reprise — route macOS 27, branche `macos-27` (2026-12-15, après `m27-b87` ; travail en pause demandée par the author)
>
> - **Atteint (mesuré, `m27-b87` : racine v14y, noyau b65 / prelink `gfx-q142f`, patches 0001 à 0136, 2100 s) :** la
>   session de l'uid 501 s'ouvre à T+15 min et vit jusqu'à la fin sans plantage : `Dock`, `Finder`, `SystemUIServer`,
>   `ControlCenter`, `WallpaperAgent` un seul pid chacun, un seul `WindowServer`, aucun crash record de ces processus
>   ni de `loginwindow`, `dmd`, `iconservicesagent` (**B2 tenu, B3 tenu pour ses processus nommés**).
>   **B1 (le bureau dessiné) n'est pas atteint** : image finale noire, vérificateur `not-desktop` ; sous TCG la session
>   de `m27-b87` a été plus lente que celle de `m27-b86` (le Dock n'avait demandé aucune icône à T+23, WallpaperAgent
>   n'avait pas résolu son magasin à T+27). B4 sans objet. Jamais vu par the author. Plage de commits :
>   `git log --oneline ef94a47..HEAD`.
> - **Preuves :** `~/dev/darwintv-apple/macos27/work/m27-b87.log` (série), `m27-b87.harvest/log.txt` (journal unifié,
>   84 890 lignes), `m27-b87.png` et `m27-b87.watch/` (verdict `not-desktop`). Tags de plus que la ligne de référence :
>   `wallpaperagent=RUNATLOAD-LAB designlib=TREES-LAB agents=LINKD-USERACTIVITYD-DMD-FILEPROVIDER-FONTD-LAB
>   fonts=LATIN-33-LAB appexpt=TREES-LAB dmd=TREES-LAB icons=TREES-LAB` (détail dans `b87.sh`).
> - **Appris de `m27-b84` à `m27-b87` (Q168, `docs/facts.md`, L9) :** la fermeture suit le code, pas les données ;
>   chaque manque se voyait dans le journal. `m27-b85` : RunAtLoad lance WallpaperAgent, qui meurt sur le service de
>   découverte d'ExtensionFoundation (bundle absent). `m27-b86` : les cinq services répondent, l'agent vit, bande du
>   Dock à T+27 ; mais **aucune police** (fontd lancé → Finder meurt 4 fois), **aucun `.appexpt`** (« Found 0 Wallpaper
>   extensions »), modèles de `dmd` et dossiers des frameworks d'icônes absents. `m27-b87` : ces quatre manques
>   comblés, plus aucun plantage, mais rien de dessiné (session plus lente). **Non mesuré :** si les `.appexpt`
>   permettent à WallpaperAgent de lancer `WallpaperImageExtension` ; si le Dock dessine texte et icônes avec les
>   polices et RenderBox ; le verdict du vérificateur sur un bureau.
> - **Prochain boot conseillé (une hypothèse : « seulement plus lent ») :** même racine v14y, même noyau, même ligne,
>   `3000 s` (copier `boots/b87.sh` en `b88.sh`, tag `b88` jamais utilisé, `SECS 3000`, observateur 3060 s). Puis, si
>   le bureau sort : B4 = `b89` identique à `b88`.
> - **Commandes exactes (labo, hors dépôt ; `W=~/dev/darwintv-apple/macos27/work`, `B=$W/mission-bureau/boots`) :**
>   ```sh
>   bash $B/closure-v14y.sh   # fermeture ≈ 16 s (paths-core, include-trees, fonts) → $W/closure-v14y.*
>   bash $B/mklists-v14y.sh   # $W/root-sys7/paths-v14y.txt (16 340), dirs-v14y.txt (9 068)
>   bash $B/mkroot-v14y.sh    # ≈ 6 min → $W/root-sys7/root-sys-v14y.img (10 400 Mo ; supprimer le cache après)
>   bash $B/build-kernel-b65.sh  # ≈ 2 min → $W/kernel.variant-b65, $W/prelink/gfx-q142f.macho
>   bash $B/b87.sh && bash $B/watch-b87.sh   # détachés (Popen start_new_session), jamais deux QEMU
>   ```
>   Avant tout boot : `df -g` ≥ 31 Gio au repos ; rien de lourd pendant le boot ; `HARVEST=1`.
> - **Gardé dans le labo :** `root-sys7/root-sys-v14y.img` (racine de b87), `root-sys-v11.img`, `root-sys-v13f.img`,
>   `root-sys/root-sys-v6.img`, `kernel.variant-b65` (+ `.unstripped`), `prelink/gfx-q142f.macho`, récoltes
>   `m27-b81` à `m27-b87`, scripts de `boots/`. État vivant : `$W/mission-bureau/ETAT.md`.
>
> ### Liste de contrôle avant le test réel sur le Raspberry Pi 5
>
> | Sujet | Sous QEMU (le labo) | À faire sur le Pi 5 | Réf. |
> |---|---|---|---|
> | Graphismes | `dtvmetal_software=1 dtvmetal_generic=1 dtvmetal_fc=1` (softpipe, tag `metal=SOFTPIPE-QEMU`) | pilote `v3d` (Mesa) ; retirer ces options quand il rend | Q144 |
> | Racine | disque RAM `dtvdisk=ramdisk`, `dtv_mock_rw=1` (écrits simulés, perdus), `MEM=13` | racine sur carte SD, `dtv_mock_rw` off ; la racine RAM est câblée entière (10,5 Gio) : impossible en 4 ou 8 Gio | `disk=MOCK-RW-0130`, Q130 |
> | Taille de la racine | 10 400 Mo, 666 Mio libres ; le journal unifié est coupé sous ~370 Mio libres | prévoir au moins 700 Mio libres | `rootsize=10400M-LAB` |
> | Polices | 33 fichiers (`fonts.txt`, 48 Mio) | l'arbre entier `/System/Library/Fonts/` (564 Mio) devient possible | `fonts=LATIN-33-LAB` |
> | Chargeur | `BOOTSIZE=134217728` (plafond 128 Mio, payload 75 Mo) | vérifier le plafond du chargeur sur carte | Q135 |
> | Écran | `--fb 1280x800` | HDMI : résolution et stride réels | — |
> | Entrées | ni souris ni clavier | USB (balayage des touches, G3) | — |
> | Réseau | `DtvNullEthernet` (kext factice, aucun réseau réel) | RP1 Ethernet plus tard ; **avant de le brancher : aucun client ne doit joindre les serveurs d'Apple** (`apsd`, `mobileactivationd` restent hors racine, `push=OFF-LAB`) | AGENTS.md |
> | Horloge | `clocksyncd` hors racine, `--host-time` | remettre la synchronisation | `clocksyncd=OFF-LAB` |
> | Profil permissif | patches 0131 à 0136 sous `dtv_permissive=1` : check-ins de launchd, exit 0 tracé, SHA-3 émulé, exigence de code AMFI, remplaçant Sandbox et ses jetons | dette de sécurité : à remplacer un par un | ADR 0019, `docs/security-debt.md` |
> | Garde de Q157 | `sepguard.edits` : trois mots du module PlistFile (Open Directory) | à garder tant que la racine est HFS+ | Q157 |
> | Démons laissés hors racine ou bridés | `push-off.edits`, `loops-off.edits`, `xprotectd` sans KeepAlive, `nsurlsessiond` throttlé, `clocksyncd` | à rétablir un par un et mesurer | `docs/open-questions.md` Q141, Q165 |
> | Sommeil de l'écran, veille | désactivés (`prefs/`) | idem tant qu'il n'y a pas d'entrée | `displaysleep=OFF-LAB` |
> | Fond d'écran | agent lancé par `RunAtLoad` | sur un Mac il est à la demande | `wallpaperagent=RUNATLOAD-LAB` |
> | Compte et dossier | compte local en fichiers, connexion automatique, dossiers du labo | `account=DTV-AUTOLOGIN-ADR0019`, `homes=DATA-HOMES-LAB` | — |
> | Identifiants de boot | `MACHID=1`, `BOOTUUID=1`, `--boot-uuid` | valeurs de la carte | — |
> | Sondeurs du labo | logread, sync, csprobe, session | à retirer ou à garder à dessein | `probes=LAB-…` |
>
> ### À savoir avant de reprendre
>
> - Parenthèse inexacte sur `m27-b73` dans `3c317af` (non réécrite) ; `823f532` et `3d648b5` : sans DCO, tests rouges
>   à ces commits ; le message de `93bc7c2` (0135) nomme à l'envers les appels 6 et 3 de `__mac_syscall("Sandbox")`
>   (corrigé par 0136) ; `m27-b82` : panic noyau, mon `NULL` passé à `copyinstr` ; `m27-b79` lancé à 29 Gio libres ;
>   la sonde de session ne montre qu'une passe par boot ; récoltes `m27-b65` à `m27-b80` et `root-sys-v14e.img`
>   supprimées pour le plancher de disque (reconstructibles) ; `m27-b87` : journal unifié arrêté à T+29 (cause non
>   cherchée).
> - Jamais : pousser, réécrire l'historique, deux QEMU à la fois, supprimer `root-sys-v6/v11/v13f.img`, toucher au Pi.

# Prochaine tâche — darwin-pi5 (2026-12-14)

> ## Reprise — route macOS 27, branche `macos-27` (lot L9, 2026-12-14, après `m27-b64`)
>
> - **Atteint (mesuré, `m27-b61` à `m27-b64`) : les premières frames de la route.** Q144 est répondue : les aborts de
>   `WindowServer` (`m27-b59`, `m27-b60`) venaient de QuartzCore (`__assert_rtn` « metallib_url != nil »,
>   `ogl_metal.mm`:4076, enregistrement `dtv crash` placé dans le cache), pas de BoardServices ; le `default.metallib`
>   de QuartzCore n'était pas dans la racine. Avec `QuartzCore.framework/` et `MetalPerformanceShaders.framework/`
>   dans `configs/macos-27/include-trees.txt` et la ligne Metal de la route 13.5 (`dtvmetal_software=1
>   dtvmetal_generic=1 dtvmetal_fc=1`, tag `metal=SOFTPIPE-QEMU`), un seul `WindowServer` vit tout le boot et
>   `DtvMobileFramebuffer` présente #1 à #18900 (`m27-b61`). Le cadre est noir : aucun client ne dessine. Avec
>   `SystemAppearance.bundle` (même fichier de la recette), `loginwindow` ne meurt plus (16 SIGABRT → 0, `m27-b63`)
>   mais se tait après sa mise en route (**Q145**). Q141 est répondue : `DtvNullEthernet`, troisième classe de
>   `kexts/DtvGraphics` (un `IOEthernetController` sans matériel, `kIONetworkFeatureNoBSDWait` — sans ce bit le boot
>   s'arrête sur « cannot mount root », `m27-b62`), fait s'enregistrer `IOTimeSyncClockManager` (`m27-b64`). Note :
>   [docs/research/2026-12-13-macos-27-first-kernel.md](docs/research/2026-12-13-macos-27-first-kernel.md), L9.
> - **Pesée de la note OnePlus Pad (`docs/research/2026-12-14-oneplus-pad-series-map.md`) contre cet ordre :** sa
>   priorité (2), l'Ethernet nul, était déjà le point 2 de NEXT_TASK et est faite (Q141). Sa priorité (1), les kexts
>   de sécurité d'Apple (Sandbox, AMFI, Image4, Quarantine), reste un lot à part, après la première frame dessinée :
>   aucun mur du chemin vers l'écran ne vient aujourd'hui du patch 0131 ; la remplacer demande d'adapter au moins
>   les entrées #31, #32, #33, #40, #43 et #110 de leur série, des trust caches tirés de l'image, et rencontre les
>   murs connus (l'écriture d'AMFI dans son `__DATA_CONST` de 0106, l'auto-test FIPS de corecrypto Q110, la taille du
>   prelink face au plafond Q135) ; et le vrai Sandbox appliquerait les profils de 27 à une racine qui n'a pas tous
>   leurs chemins. Ordre dans ce lot, le jour venu : Sandbox d'abord (ce que 0131 remplace), une ligne d'ADR 0019
>   levée à la fois. Licences : leur code est BSD-2-Clause-Patent, leurs patches XNU APSL-2.0 ; tout code adapté
>   porte une ligne `Upstream:` (projet, commit `5c7882b`, licence), comme `DtvNullEthernet.cpp`.
> - **Ordre de travail de la session suivante :**
>   1. **Q145** : ce que `loginwindow` attend après « giving up waiting for match » de libMobileGestalt (SysCfg) —
>      un échantillon de ses fils (`dtvsample=loginwindow`), puis le stand-in `AppleDiagnosticDataSysCfg` de la
>      note OnePlus (PA-159 proposé) si l'attente est celle de MobileGestalt, ou les fichiers de compte et de
>      setup (PA-140) si c'est le chemin du setup ; puis la première frame dessinée.
>   2. **Lever `clocksyncd=OFF-LAB`** : la racine sans `configs/macos-27/lab/clocksyncd-off.edits`, sur le noyau
>      `gfx-q141c` — `clocksyncd` répond-il, ou attend-il le gestionnaire gPTP ?
>   3. Ensuite seulement, le lot des kexts de sécurité d'Apple (ci-dessus).
> - **Contraintes connues :** disque — une racine fait 8,4 Go ; `m27-b61` a booté à 33 Go libres sans déclencher le
>   garde-fou de 12 Go (le host swappait déjà 11,8 Go avant le boot). Les racines `root-sys-v6.img`,
>   `root-sys-v11.img` et `root-sys-v13f.img` (23,6 Go), remplacées par v14c/v14e, sont gardées (décision d'the author,
>   2026-12-14) : ne pas les supprimer ; libérer de la place autrement si un boot en manque. L'étape de signature de la recette échoue de façon
>   intermittente sur un ou deux binaires de plus que `Dock` (`authorizationhost`, `NetAuthAgent`,
>   `SystemUIServer`, selon la construction). Le reste comme avant : chargeur QEMU à 128 Mio
>   (`loader=payload-cap-128MiB-LAB`, image de 75 Mo, Q135), ADR 0015, ADR 0017, `dtv_permissive=1`,
>   `ipc_control_port_options=0` (ADR 0019, `security=PERMISSIVE-ADR0019`), `dtv_mock_rw=1` (patch 0130).
> - **Pour rejouer `m27-b64`** (la référence : racine v14e, noyau `gfx-q141c`). La racine v14e se refait par la
>   recette (`configs/macos-27/lab/README.md` : la clôture de `configs/macos-27` avec `include-trees.txt` — QuartzCore,
>   MPS et `SystemAppearance.bundle` compris —, plus `lab/paths.txt`, `lab/dirs.txt`, `lab/windowserver-dirs.txt`,
>   `--extra` des données (`work/dt11/extra`), logread, sync, la sortie de `lab/csprobe/build.sh` et les fichiers
>   Metal, `--plist-edit lab/clocksyncd-off.edits`, `--owners lab/windowserver-owners.tsv`). Le noyau `gfx-q141c` :
>   `scripts/build-kext.sh` avec la clôture de `kexts/README.md` (avec `--root com.apple.iokit.IONetworkingFamily`)
>   sur `kernel.variant-b59` (xnu de `darwintv-12377`, patches jusqu'à 0131) :
>
>   ```sh
>   W=~/dev/darwintv-apple/macos27/work
>   HARVEST=1 UNTIL=DTV-NO-MARKER POSTPANIC=25 MEM=13 MACHID=1 BOOTSIZE=134217728 \
>     ~/dev/darwintv-apple/macos27/bin/boot-card.sh b64 $W/prelink/gfx-q141c.macho $W/root-sys7/root-sys-v14e.img 660 \
>     "dtvcrash=1 dtvexit=WindowServer dtv_permissive=1 ipc_control_port_options=0 dtv_mock_rw=1 dtvmetal_software=1 dtvmetal_generic=1 dtvmetal_fc=1" \
>     --fb 1280x800 --sleep-disabled --host-time --loader ~/dev/darwintv-apple/m5/loader8-qemu-virt-dtb-payload128M.img \
>     --tag endpointsecurity=NEUTRALISED --tag rootless=SF_RESTRICTED-ADR0017 --tag disk=MOCK-RW-0130 \
>     --tag xpc-checkin=NO-FILTER-0131-ADR0019 --tag probes=LAB-LOGREAD-SYNC-CSPROBE --tag clocksyncd=OFF-LAB \
>     --tag user-folder=LAB-WINDOWSERVER --tag kexts=PLUS-IOgPTPPlugin-DtvNullEthernet --tag metal=SOFTPIPE-QEMU
>   ```
>
>   Les journaux décodés sont dans `work/m27-b6x.harvest/log.txt`.

> ## État au gel de la route 13.5 (2026-12-13)
>
> - **Atteint sous QEMU, sur notre propre noyau :** la fenêtre de login et une session ouverte de
>   macOS 13.5 — l'utilisateur `dtv` connecté, `WindowServer`, le Dock, le Finder, la barre de menus
>   et le fond d'écran dessinés (`m5-v24n`, `m5-v25u` à `m5-v26z`) ; les murs Q120 à Q129 répondus.
> - **Pas atteint (la carte) :** aucune frame sur le HDMI de la carte par macOS, pas de chemin GPU
>   par le `v3d` de Mesa, pas d'entrée USB, et l'image (`root-mac-v54.img`) finie à la main plutôt
>   que par la recette de bout en bout. Sur la carte : racine de macOS 13.5 sortie de la carte vers
>   un shell (2026-12-11, 05:52), puis vingt tâches de boot jusqu'à `EndpointSecurity` (06:13).
> - **Gel :** la route 13.5 est gelée à cet état QEMU, taggée `macos-13.5-frozen`
>   ([ADR 0022](docs/decisions/0022-macos-27-on-xnu-12377-on-a-branch.md), 2026-12-13) ; patches
>   jusqu'à 0119 (0119 annule 0112) ; la dette de sécurité est le tableau
>   [`docs/security-debt.md`](docs/security-debt.md) (ADR 0019).
> - **Encore ouvert :** Q130, la pression mémoire (jetsam tue les démons et le Dock en boucle).
>
> ## Prochaine étape : la route macOS 27
>
> - **Branche `macos-27`** (l'arbre noyau `third_party/xnu` sur la branche `darwintv-12377`, coupée du tag
>   `xnu-12377.121.6`) : macOS 27.2.1 (26B131) sur `xnu-12377.121.6`, sur notre noyau patché —
>   [ADR 0022](docs/decisions/0022-macos-27-on-xnu-12377-on-a-branch.md) ; sur la branche, la
>   variante macOS est le seul noyau. Les critères de preuve de concept d'ADR 0021 et la publication
>   y passent.
> - **Premières étapes (les Conséquences d'ADR 0022, dans l'ordre) :** 1. mesurer le cache de
>   macOS 27 (celui de ce Mac en 27.0.1, puis celui de 27.2.1) — région partagée contre les 6 GiB
>   de `xnu-12377`, sous-caches et slide info v5, instructions manquantes au A76 (`fcmla`,
>   `fjcvtzs`, `pacga`, `CNTVCTSS_EL0`/`CNTPCTSS_EL0`, `SB`, SHA3 `EOR3`/`BCAX`/`RAX1`/`XAR`, SME) ;
>   2. builder `xnu-12377.121.6` d'Apple sans nos patches, dans la configuration VMAPPLE d'Apple
>   (celle de la carte vient de nos patches), et compter ce qui casse ; 3. rebaser les patches en trois groupes (boot et carte, mémoire et VM, politiques de la
>   variante macOS), les patches dormants ou remplacés supprimés ; 4. apprendre à
>   `tools.pacstrip.cache` la nouvelle mise en page et au prelinker la collection de kexts de macOS
>   27 ; 5. booter sous QEMU jusqu'au shell puis jusqu'à `WindowServer`, la recette portant les
>   changements d'image faits à la main sur la route 13.5 (liste de chemins, répertoires du modèle
>   Data, LaunchAgents, réglages power et jetsam, `--sleep-disabled` et `--host-time`).
> - **Analyse derrière :** [la note de la prochaine route](docs/research/2026-12-13-next-route-macos-27.md).
> - **Prompt de session :** `~/.fleet/runs/briefs/macos27-session.md`.

Les encadrés précédents (missions M5 et M6, 2026-12-11 à 2026-12-13) sont archivés dans
[docs/archive/next-task-2026-12-11-to-13.md](docs/archive/next-task-2026-12-11-to-13.md).

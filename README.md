<p align="center">
  <img src="assets/idroid-logo.svg" alt="iDroid PF3" width="96" height="96">
</p>

<h1 align="center">iDroid PF3</h1>

<p align="center">
  Run unmodified iOS natively on a POCO F3, inside an ordinary app.<br>
  No flashing. No root. No bootloader unlock. No CPU emulation.
</p>

<p align="center">
  <a href="https://idroid.run/">Website</a> ·
  <a href="https://github.com/Gabicnt/idroid-project-PF3/releases/latest">Download APK</a> ·
  <a href="https://youtube.com/shorts/Af5EwiU-crM">Demo Video (upstream)</a> ·
  <a href="KNOWN-ISSUES.md">Known Issues</a> ·
  <a href="https://github.com/tiann/iDroid/discussions">Discussions (upstream)</a>
</p>

---

iDroid PF3 is a port of [tiann/iDroid](https://github.com/tiann/iDroid) to the
**POCO F3 (Snapdragon 870 / Kryo 585, ARMv8.2-A, 8 GB RAM, Linux kernel
4.19.157)**. Like upstream, it runs an unmodified iOS system on Android — up to
the Home Screen and apps — natively on your phone's arm64 CPU, inside an
ordinary app, without root or flashing. There is no CPU emulation and no
hypervisor: a small program, `ikernel`, stands in for Apple's XNU kernel.

This fork is based on **upstream v0.3** (`ae57c0a`) plus the PF3 work described
below, released as tag **`v0.3-pf3`**. The firmware is **iOS 27.2.1**
(build `24B156`, iPhone 14, `iPhone14,7`).

> **Work in progress.** Expect rough edges and missing features. iDroid PF3
> contains no Apple software: the app downloads the firmware directly from
> Apple's servers onto your device, or you can point it at a local IPSW file.
> **The first boot on the POCO F3 has not been validated yet** — see
> [What does not work yet](#what-does-not-work-yet).

## Demo

<p align="center">
  <a href="https://youtube.com/shorts/Af5EwiU-crM">
    <img src="https://img.youtube.com/vi/Af5EwiU-crM/maxresdefault.jpg" alt="iOS 27.2 running on Android in an ordinary app" width="600">
  </a>
</p>

<p align="center">
  <a href="https://youtube.com/shorts/Af5EwiU-crM">Watch on YouTube Shorts: iOS 27.2 running on Android in an ordinary app</a>
  (upstream project, different phone)
  · Interactive preview at <a href="https://idroid.run/">idroid.run</a>
</p>

## What it can do

- **Ordinary app, no flashing, no root, no bootloader unlock, no custom ROM.**
  Your Android system and data stay untouched. Switching away keeps iOS
  running in the background; force-stopping or uninstalling the app shuts it
  down cleanly.
- **Native speed.** iOS code runs directly on your phone's CPU with no
  instruction translation. (See [Performance](#performance) for the honest
  numbers.)
- **Hardware-accelerated graphics.** Metal runs on the Adreno 650 GPU via
  Vulkan through the Mesa Turnip driver bundled inside the app (see
  [What PF3 changes](#what-pf3-changes)); otherwise iOS falls back to CPU
  rendering.
- **Full-screen touch, gestures, keys, and sound.** Displays edge-to-edge
  around camera cutouts, supports iOS edge swipes (Home, Control Center) and
  Android volume keys, and plays iOS audio through your speaker.
- **Internet access.** iOS apps share your Android device's outbound network
  connection (via `bsd_net.cpp` and the `idroid-dns` daemon), while internal
  listening services stay confined to loopback.
- **Install `.ipa` apps.** Share an `.ipa` file to iDroid PF3 or open it with
  *"Install in iOS"* to install unencrypted builds onto the Home Screen.
  (App Store downloads are encrypted and will not run.)
- **Local IPSW install.** Pick an IPSW file already on the phone instead of
  downloading ~11 GB — needs only about **39 GB** free instead of 50 GB.

## What PF3 changes

Upstream iDroid v0.3 targets phones with Linux 5.10+ and a Vulkan 1.3 driver.
The POCO F3 has neither, so PF3 adapts the project to it — and keeps
everything upstream does well:

| Area | Upstream v0.3 | PF3 |
| --- | --- | --- |
| **Kernel floor** | Linux 5.13 (5.10 without PAuth) | **Linux 4.19** — the POCO F3 ships 4.19.157; `pidfd_getfd` with a `/proc` fallback, and the setup guide accepts 4.19 |
| **GPU driver** | Stock Vulkan driver, Vulkan 1.3 floor | **Mesa Turnip bundled inside the app** via `libadrenotools` — no root, no system changes. The stock Adreno 650 driver only exposes Vulkan 1.1 |
| **Vulkan floor** | Device must pass the runtime's Vulkan 1.3 feature floor | **Floor relaxed** — Turnip on the Adreno 650 is accepted. Validated on the phone: `Turnip Adreno (TM) 650, Vulkan 1.3, 3.50 GiB device-local` (2026-12-10) |
| **Missing ARMv8.3 instructions** | Emulated on every execution via SIGILL trap (`isa_compat.cpp`: `fjcvtzs`, PACGA, LDRAA, LDAPR) | **Patch-on-first-trap + inline fast path**: the first trap patches the site once, later executions run natively; `fjcvtzs` has a 4-instruction inline fast path. `emulate()` stays as the fallback for what cannot be patched. PF3 also rewrites **LDAPUR/STLUR** (118,088 sites in the shared cache), which upstream does not cover |
| **Firmware preparation** | `fwprep` rewrites PAC/BRAA/LDRAA/LDAPR in instruction sections, skipping `libcorecrypto` (`codeKeep`) | Same skeleton, plus PF3's extra rewrite classes (LDAPUR/STLUR 1:1, `fjcvtzs` stubs with gap placement), parallel scan in 64 MiB chunks, and a bounds-checked cursor. `codeKeep` is kept: rewriting `libcorecrypto` would fail its FIPS self-test and stop the boot |
| **GPU batching** | Per-call cost reductions | **kBatch call batching** (~26× fewer IPC round-trips), complementary to upstream's per-call work |
| **Internet** | `bsd_net.cpp` + `idroid-dns` daemon | Taken from upstream as-is |
| **Safari on the GPU** | WebKit IPC, JIT aliases, IOSurface lifetimes, XR10 pipelines | Taken from upstream as-is |
| **IPSW local** | Picker + `fwprep -local-ipsw` | Taken from upstream as-is |
| **Panel / display** | `DisplayLink` with owner tracking | PF3's two-slot panel protocol (`PanelView`, memfd-backed frames), updated to upstream's `DisplayLink`/`PanelLink` signatures |
| **Guest daemons** | `assets/daemons/` layout (`idroid-installd`, `idroid-dns`), audio driver in `assets/audio/` | Same layout; both guest binaries are extracted from the official v0.3 APK (see below) |

Everything else — `ikernel` standing in for XNU, Mach IPC/MIG, IOSurface,
the app, the setup guide — is the upstream v0.3 code, with the PF3
hardening on top (guest-pointer validation, MIG argument checks, IOSurface
stride validation, `fsync` that really syncs, copy-on-write VM handling,
and the host test suite).

## How it works

Android phones and iPhones share the arm64 architecture, so iDroid replaces only the kernel:

- **`ikernel` plays XNU.** Every system call iOS makes is intercepted via `seccomp` and
  answered by `ikernel` (BSD calls, Mach IPC, IOKit, and more).
- **Real processes.** Each iOS process runs as a Linux process inside the app's sandbox,
  sharing kernel state through shared memory.
- **Metal on your GPU.** Metal is translated to Vulkan through
  [reims-vgpu](https://github.com/steelbrain/reims-vgpu) and `metal2vulkan`, with CPU
  rendering as fallback. On the POCO F3 the Vulkan driver is Turnip, bundled in the app.
- **Hardware described, not emulated.** The display, touch, volume keys, and speaker are
  exposed directly to iOS as its own devices.
- **Missing instructions, patched once.** Where the Kryo 585 lacks an ARMv8.3
  instruction the firmware uses, the first trap rewrites the call site (or
  installs a tiny stub) and later executions run at native speed instead of
  trapping every time.

For technical details, see [docs/architecture.md](docs/architecture.md) and
[gpu/README.md](gpu/README.md).

## What works (validated)

- **`ikernel` builds and the host test suite passes** (`scripts/test-host.sh`).
- **Turnip on the POCO F3, validated on the device (2026-12-10):** the
  harness exits 0 with zero failures, and `gpu-host` reports
  `Turnip Adreno (TM) 650, Vulkan 1.3, 3.50 GiB device-local` (Mesa
  27.0.0-devel) — no "below the runtime's floor" rejection.
- **Panel protocol (two slots):** the display relay between `gpu-host` and
  the app works with the PF3 two-slot memfd frame protocol.
- **Guest daemons extracted from the official v0.3 APK:** `idroid-installd`
  (IPA installer) and the `iDroidAudio` speaker driver are verified Mach-O
  arm64e iOS binaries, packaged in `assets/daemons/` and `assets/audio/`
  (the `idroid-dns` daemon comes from upstream the same way).
- **APK update in place:** a new build installs over the previous one and
  keeps the installed iOS system and firmware — as long as it is signed
  with the **same key** as the installed APK and has a **higher
  `versionCode`**. Do not uninstall the old APK first: uninstalling wipes
  the system and firmware with it.

## What does not work yet

- **First boot on the phone: not validated yet.** The device link (`adb`)
  was down when this README was written, so no boot has been run on the
  POCO F3. Everything above was validated on the host or on the GPU path
  alone — the full boot is the next step.
- **No AOT for IPAs (issue #5), deferred until after the first boot.**
  Apps install and run through patch-on-first-trap; there is no ahead-of-time
  rewrite of IPA code yet, so the first run of a patched code path pays a trap.
- **No Touch ID.** The POCO F3 fingerprint sensor is not Apple's Secure
  Enclave, and no Touch ID implementation exists in this port.
- **Performance is not 1:1 with an iPhone.** Expect roughly **~2:1** against
  an equivalent iPhone by hardware — the translation layer, the older
  kernel, and the Adreno 650 all cost something. Android native apps on the
  same phone will be faster than iOS apps running through iDroid PF3; the
  value here is running iOS apps, interface, and ecosystem, not speed.
- **YouTube video playback is a follow-up.** Watching video in YouTube
  needs GStreamer/MSE work that is not in this release.
- **iOS 16 is plan B only.** This port targets iOS 27.2.1. Falling back to
  iOS 16 would only be considered if performance turns out genuinely bad —
  it would not fix the GPU or Touch ID, and it would require redoing the
  audit and revalidating everything.

## Performance

Honest numbers, measured or estimated on the POCO F3 — not marketing:

- The compatibility layer's extra CPU cost is small next to the app itself
  (roughly 0.2–1% of one core with iOS idle, 1–3% for a light app, 4–11%
  for a heavy app, 3.5–9% for a light game, estimated under QEMU on the
  build VM — to be recalibrated on the phone).
- The dominant cost is Mach IPC + syscalls, not instruction translation:
  most app code runs natively, and only the small pieces using instructions
  the Kryo 585 lacks get patched.
- GPU batching (kBatch) cuts IPC round-trips ~26× versus one call at a time.

## Requirements

The in-app setup guide checks your device automatically. See
[KNOWN-ISSUES.md](KNOWN-ISSUES.md) for current device and GPU compatibility.

| Requirement | Details |
| --- | --- |
| **Device** | POCO F3 (Snapdragon 870 / Kryo 585, ARMv8.2-A). Other phones are not supported by this fork — use upstream iDroid for those |
| **Processor** | arm64 with LSE atomics; PAuth, RCpc, and JSCVT are **not** required (handled in software, see above) |
| **Kernel** | Linux **4.19** or later (the POCO F3 ships 4.19.157) |
| **Memory** | 8 GB RAM |
| **Free storage** | **~39 GB free** when using a local IPSW file; ~50 GB free when downloading the firmware in the app |
| **GPU** | Adreno 650 via the bundled Turnip driver (Vulkan 1.3 through Turnip; the stock driver only exposes 1.1); falls back to CPU rendering otherwise |
| **Firmware** | iOS 27.2.1 for iPhone 14 (`24B156`, `iPhone14,7`), downloaded from Apple's servers during setup or supplied as a local IPSW (Apple's software, under Apple's license; complying with that license is up to you) |

## Getting started

1. Download the latest `iDroid-*.apk` from
   [Releases](https://github.com/Gabicnt/idroid-project-PF3/releases/latest),
   install it **over any previous iDroid PF3 install — do not uninstall first**,
   and open it.
2. Follow the first-run setup guide:
   - **Check device:** checks processor, kernel, memory, storage, and GPU.
   - **Allow processes:** lifts Android's child-process ("phantom process") limit
     (Developer options on Android 13+, ADB on Android 12) and allows background running.
   - **Get firmware:** downloads the required firmware (~11 GB, resumable) from Apple's
     servers, or lets you pick a local IPSW file already on your phone (the file must be
     exactly 11,435,790,353 bytes — the iOS 27.2.1 IPSW for iPhone 14 — and reachable
     from the file picker, e.g. in Downloads).
   - **Prepare:** unpacks and prepares the firmware on the phone (about two minutes).
3. **Boot iOS.** The first boot takes a few minutes at the Apple logo, like setting up a
   newly restored iPhone. Later boots take under a minute and go straight to the Home Screen
   (there is no lock screen, and the side button does not lock).

### Troubleshooting & bug reports

Read [KNOWN-ISSUES.md](KNOWN-ISSUES.md) before opening an issue. To share logs for a bug
report, long-press iDroid's icon → **Settings** → **Share logs** right after the problem
(before reopening the app, as each boot overwrites the log) and attach the ZIP to a
[bug report](https://github.com/Gabicnt/idroid-project-PF3/issues/new/choose).

## Building from source

Prerequisites: **Android SDK (platform 36, build-tools) and NDK 29**, a **JDK**,
**Go** (see `tools/fwprep/go.mod`), **CMake** and **Ninja**, Python 3. For the
GPU stack: **Rust** via `rustup` (nightly toolchain pinned by `reims-vgpu`,
target `aarch64-linux-android`). The components that run inside iOS
(`guest/audio`, `guest/dns`, `guest/installer`, `tests/guest`, Metal bundle)
need **macOS with Xcode** and the iOS SDK — on Linux, use the guest binaries
extracted from the official v0.3 APK instead (see
`research/` notes in the project workspace). Full details:
[docs/building.md](docs/building.md) and [gpu/README.md](gpu/README.md).

```sh
scripts/build.sh            # ikernel                   -> build/android/ikernel
scripts/build-gpu.sh        # GPU stack (Turnip, bundle, gpu-host) -> build/gpu/
scripts/build-audio.sh      # the speaker's driver      -> build/guest-audio
scripts/build-dns.sh        # DNS for Network.framework -> build/guest-dns
scripts/build-installer.sh  # the IPA installer         -> build/guest-installer
scripts/build-apk.sh        # the Android app           -> build/apk/idroid.apk
```

`scripts/build-apk.sh` also compiles `tools/fwprep` for Android (with Go) and
packs whatever has been built of the other components; if a piece is missing,
it prints what the APK will lack.

> **Signing note (important):** an update APK must be signed with the **same
> key** as the APK already installed on the phone, and its `versionCode`
> (from `git rev-list --count HEAD`) must be **higher** than the installed
> one, or Android refuses the update and the installed system is lost. Create
> the release tag (e.g. `v0.3-pf3`) **before** running `scripts/build-apk.sh`,
> so the `versionName` comes out right (the script uses
> `git describe --tags`). If you distribute a modified build, change the app
> name, package name, and icon as required by
> [TRADEMARKS.md](TRADEMARKS.md).

## Documentation

Want to build iDroid PF3 from source, inspect how it works, or contribute?

| Document | Contents |
| --- | --- |
| [docs/building.md](docs/building.md) | Building from source, deploying from a computer, and host-side firmware setup |
| [docs/development.md](docs/development.md) | Running tests, `ikernel` options, remote panel/audio tools, and debugging |
| [docs/architecture.md](docs/architecture.md) | System internals, Android app details, host links, and repository layout |
| [gpu/README.md](gpu/README.md) | Hardware rendering, GPU build, tests, and frame-rate benchmarks |
| [docs/gpu/README.md](docs/gpu/README.md) | GPU engineering notes and driver workarounds |
| [KNOWN-ISSUES.md](KNOWN-ISSUES.md) | Known issues, device requirements, and GPU support status |
| [CONTRIBUTING.md](CONTRIBUTING.md) | Licensing rules, DCO sign-off, and clean-room policy |

## Credits

iDroid PF3 is a port of **[iDroid](https://github.com/tiann/iDroid)** by
[tiann](https://github.com/tiann) and contributors — the upstream project did
the hard work this fork builds on: `ikernel`, the firmware preparation, the
GPU stack, internet in iOS, and the app. PF3 adds the POCO F3 adaptation
(kernel 4.19 support, bundled Turnip driver, relaxed Vulkan floor,
patch-on-first-trap ISA handling, LDAPUR/STLUR rewriting, GPU batching, and
the panel protocol). Upstream links: website
[https://idroid.run/](https://idroid.run/), releases
[https://github.com/tiann/iDroid/releases](https://github.com/tiann/iDroid/releases).

## Legal

iDroid PF3 is an independent project, not affiliated with or endorsed by Apple
or Google. iOS and iPhone are trademarks of Apple Inc.; Android is a trademark
of Google LLC.

This repository contains no firmware and no code of Apple's. `kernel/gen/` holds names of
system calls and MIG routines taken from the tables in Apple's open-source XNU;
`gpu/bundle/compat/` declares a few calls and records as those sources give them, and names
one class of the firmware's IOGPU framework, for the link.

The Android robot in the app's icon and boot picture is reproduced or modified from work
created and shared by Google and used according to terms described in the
[Creative Commons 3.0 Attribution License](https://creativecommons.org/licenses/by/3.0/).
The apple is the project's own drawing.

## License

Copyright (C) 2026 the iDroid authors (each commit's author, in the git history).

iDroid is free software: you can redistribute it and/or modify it under the terms of the
GNU General Public License as published by the Free Software Foundation, either version 3
of the License, or (at your option) any later version ([LICENSE](LICENSE)). It is
distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the
implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. Each source file
names its license on its first line (`SPDX-License-Identifier`).

As section 7(e) of the GPL allows, the license grants no rights under trademark law to the
name "iDroid" or to the project's picture: a changed version takes a name and an icon of its
own ([TRADEMARKS.md](TRADEMARKS.md)).

Other people's work in the repository and in the app stays under its own license:

- `gpu/patches/` holds changes to `reims-vgpu` and `metal2vulkan`, which are their authors'
  under the GNU GPL (version 2 or later) or LGPL (version 3 or later); the patches, and
  `gpu/bundle/compat/` that the bundle's build uses, carry those licenses
  (`GPL-2.0-or-later OR LGPL-3.0-or-later`). The app carries the two built from their
  sources at the commits `scripts/gpu-sources.sh` pins, with these patches.
- `tools/fwprep/aea/` is blacktop's, under the MIT license
  ([its LICENSE](tools/fwprep/aea/LICENSE)).

Contributions are under the license of the files they change, signed off under the
Developer Certificate of Origin: [CONTRIBUTING.md](CONTRIBUTING.md).

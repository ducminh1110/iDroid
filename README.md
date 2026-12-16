<p align="center">
  <img src="assets/idroid-logo.svg" alt="iDroid" width="96" height="96">
</p>

<h1 align="center">iDroid</h1>

<p align="center">
  Run unmodified iOS natively on Android, inside an ordinary app.<br>
  No flashing. No root. No CPU emulation.
</p>

<p align="center">
  <a href="https://idroid.run/">Website</a> ·
  <a href="https://github.com/tiann/iDroid/releases/latest">Download APK</a> ·
  <a href="https://youtube.com/shorts/Af5EwiU-crM">Demo Video</a> ·
  <a href="KNOWN-ISSUES.md">Known Issues</a> ·
  <a href="https://github.com/tiann/iDroid/discussions">Discussions</a>
</p>

---

iDroid runs an unmodified iOS system on Android — up to the Home Screen and apps — natively
on your phone's arm64 CPU, inside an ordinary app, without root or flashing. There is no CPU
emulation and no hypervisor: a small program, `ikernel`, stands in for Apple's XNU kernel.

> **Work in progress.** Expect rough edges and missing features. iDroid contains no Apple
> software: the app downloads the firmware directly from Apple's servers onto your device.

## Demo

<p align="center">
  <a href="https://youtube.com/shorts/Af5EwiU-crM">
    <img src="https://img.youtube.com/vi/Af5EwiU-crM/maxresdefault.jpg" alt="iOS 27.2 running on Android in an ordinary app" width="600">
  </a>
</p>

<p align="center">
  <a href="https://youtube.com/shorts/Af5EwiU-crM">Watch on YouTube Shorts: iOS 27.2 running on Android in an ordinary app</a>
  · Interactive preview at <a href="https://idroid.run/">idroid.run</a>
</p>

## What it can do

- **Ordinary app, no flashing or root.** Your Android system and data stay untouched.
  Switching away keeps iOS running in the background; force-stopping or uninstalling the app
  shuts it down cleanly.
- **Native speed.** iOS code runs directly on your phone's CPU with no instruction
  translation. After initial setup, iOS boots to the Home Screen in under a minute.
- **Hardware-accelerated graphics (up to 120 FPS).** Metal runs on your phone's GPU via
  Vulkan at up to your screen's refresh rate. Devices without a supported GPU are not
  supported; CPU rendering can be chosen there, and is slow.
- **Full-screen touch, gestures, keys, and sound.** Displays edge-to-edge around camera
  cutouts, supports iOS edge swipes (Home, Control Center) and Android volume keys, and
  plays iOS audio through your speaker.
- **Internet access.** iOS apps share your Android device's outbound network connection,
  while internal listening services stay confined to loopback.
- **Install `.ipa` apps.** Share an `.ipa` file to iDroid or open it with *"Install in
  iOS"* to install unencrypted builds onto the Home Screen. (App Store downloads are
  encrypted and will not run.) The same installer accepts IPA-format `.tipa` files.
  For downloads inside iOS, install **iDroid Assistant** in Android settings
  within iDroid, then share a file from Files to iDroid and confirm in iOS.
  This does not provide TrollStore privileges.
- **Browse an Android folder in Files (experimental).** Choose *Shared Android folder*
  in iDroid settings and grant read access to one folder. In the iOS assistant, tap
  *Connect or refresh Android folder*, then enable *iDroid* in *Files → Browse → … → Edit*.
  Update the assistant in iDroid settings after upgrading the bundled provider.
  Refresh from the assistant after changes. Stopping sharing blocks new reads but
  does not erase copies already downloaded to iOS.

## How it works

Android phones and iPhones share the arm64 architecture, so iDroid replaces only the kernel:

- **`ikernel` plays XNU.** Every system call iOS makes is intercepted via `seccomp` and
  answered by `ikernel` (BSD calls, Mach IPC, IOKit, and more).
- **Real processes.** Each iOS process runs as a Linux process inside the app's sandbox,
  sharing kernel state through shared memory.
- **Metal on your GPU.** On supported GPUs, Metal is translated to Vulkan through
  [reims-vgpu](https://github.com/steelbrain/reims-vgpu) and `metal2vulkan`, with CPU
  rendering as fallback.
- **Hardware described, not emulated.** The display, touch, volume keys, speaker, and motion
  sensors (accelerometer, gyroscope, magnetometer, with device motion and which way up the
  phone is held, so the screen turns with it) are exposed directly to iOS as its own devices.

For technical details, see [docs/architecture.md](docs/architecture.md) and
[gpu/README.md](gpu/README.md).

## Requirements

The in-app setup guide checks your device automatically. See
[KNOWN-ISSUES.md](KNOWN-ISSUES.md) for current device and GPU compatibility.

| Requirement | Details |
| --- | --- |
| **Processor** | arm64 with LSE atomics |
| **Kernel** | Linux 4.19+ without pointer authentication. With it, Linux 5.13+ or a kernel with PAC key control backported (e.g. Android 5.10 GKI). |
| **Memory** | 6 GB RAM for iOS, 8 GB recommended. Support for 4 GB is experimental. Enable memory expansion if available. |
| **Free storage** | 50 GB free (less when using a local IPSW file) |
| **GPU** | Android 11 or later and a supported GPU ([KNOWN-ISSUES.md](KNOWN-ISSUES.md#gpu)). Other devices are not supported: iOS starts there only once you choose CPU rendering, which is slow. |
| **Firmware** | iOS 27.2.1 for iPhone 14, downloaded from Apple's servers during setup (Apple's software, under Apple's license; complying with that license is up to you) |

## Getting started

1. Download the latest `iDroid-*.apk` from
   [Releases](https://github.com/tiann/iDroid/releases/latest), install it, and open it.
   Untested builds of the latest code, made at every change, are the
   [beta](https://github.com/tiann/iDroid/releases/tag/beta) pre-release; turn on
   **Settings → Beta builds** to be offered them in the app.
2. Follow the first-run setup guide:
   - **Check device:** checks processor, kernel, memory, storage, and GPU.
   - **Allow processes:** lifts Android's child-process ("phantom process") limit
     (Developer options on Android 13+, ADB on Android 12) and allows background running.
   - **Get firmware:** downloads the required firmware (~11 GB, resumable) from Apple's
     servers, or lets you pick a local IPSW file already on your phone.
   - **Prepare:** unpacks and prepares the firmware on the phone (about two minutes).
3. **Boot iOS.** The first boot takes a few minutes at the Apple logo, like setting up a
   newly restored iPhone. Later boots take under a minute and go straight to the Home Screen
   (there is no lock screen, and the side button does not lock).

### Running in Docker

You can also run iDroid on an `arm64` Linux host (Linux 5.13+) or an Apple Silicon Mac
(via OrbStack, Docker Desktop, or Colima) with at least 8 GB of RAM available to Docker
(on macOS, allocate at least 8 GB to the Docker VM) and ~40 GB free disk:

```sh
docker run --rm -it \
  --platform linux/arm64 \
  --security-opt seccomp=unconfined \
  -p 127.0.0.1:8080:8080 \
  -v idroid-data:/data \
  ghcr.io/ducminh1110/idroid:latest
```

The image contains no Apple firmware: on first start, it downloads the required iOS
firmware (~11 GB) from Apple's servers into the `idroid-data` volume and prepares the
rootfs; subsequent runs reuse that volume. Once booted, open http://127.0.0.1:8080 for the
interactive web viewer. See [Dockerfile](Dockerfile) and
[docker-compose.yml](docker-compose.yml) to build locally or mount optional guest
components.

#### macOS (experiment)

The same image can boot the macOS 27.2.1 guest (MacBook Air M1, as in the app's macOS
experiment) by choosing its device. It needs ~14 GB of downloads and ~65 GB of free disk, and
keeps its own root in `/data/mac`, so the iPhone's files in the same volume stay as they are:

```sh
docker run --rm -it \
  --platform linux/arm64 \
  --security-opt seccomp=unconfined \
  -p 127.0.0.1:8080:8080 \
  -v idroid-data:/data \
  -e IDROID_DEVICE=MacBookAir10,1 \
  ghcr.io/ducminh1110/idroid:latest
```

macOS's WindowServer needs a Metal device and, unlike iOS, has no CPU fallback. As in the app,
it comes from reims-vgpu: the guest's Metal driver (`reims-graphics.bundle`, which only Xcode
builds, so the Docker workflow builds it on a macOS runner and puts it in the image) and
`gpu-host`, which the image carries (`scripts/build-gpu-linux.sh`) and which carries the
commands out on Vulkan. With no GPU in the container that is Mesa's llvmpipe, on the CPU: slow.
Pass a GPU's device (`--device /dev/dri`) to use its driver. `IDROID_GPU=0` starts no GPU host;
the host's log is `/data/mac/gpu-host.log`. An image built locally with `docker build` has no
bundle: mount one built with `scripts/build-gpu.sh bundle-mac` on a Mac at
`/opt/idroid/guest/reims-graphics.bundle`.

**Verified on an 8-core arm64 Linux VM with no GPU** (Vulkan is Mesa's llvmpipe; the VM's
virtio-gpu has no 3D, so there is no driver to pass in): the macOS install completes, the
login window appears and the desktop draws at 1280x720 in the web viewer. The account is
`darwin`, password `darwin` (the login window shows the hint). Run it with a terminal
(`-t`, as above): with `docker run -d` and no `-t` the guest stops early in boot. In Compose
set `tty: true`.

Safari opens google.com: macOS reaches the internet through the host, because the guest's
sockets are the host's. For that macOS needs a network service, which the `idroid-dns` helper
publishes (`guest/dns/idroid-dns.c`; Xcode builds it, so the Docker workflow takes the one
in tiann/iDroid's v0.9 release APK, checks its SHA-256 and puts it in the image). Without it
Safari says "You Are Not Connected to the Internet".

Speed is the limit (8 arm64 cores, Mesa llvmpipe, 1280x720; `frames` in `/api/status`). The
numbers are from a script that moves the pointer round a closed loop for 10 s with the button
down, so the window it holds ends where it began (a loop that does not close walks the window
off the pointer's starting point, and the later runs then drag the desktop instead):

| | frames a second |
| --- | --- |
| video wallpaper (Golden Gate Sunset), animating | about 1 |
| still wallpaper, animating | 8 to 9 |
| dragging Safari's window, Reduce Transparency off | 2 |
| dragging Safari's window, Reduce Transparency on | 4 to 6 |
| dragging the desktop (nothing under the pointer) | 24 to 25 |
| scrolling a page in Safari | 8 |

Choose a still picture for the wallpaper (the *Landscape* and *Dynamic* ones in Settings
decode 4K HEVC video on the CPU). `fwprep` turns Reduce Transparency on once per root, which
makes the menu bar and Dock opaque and cuts WindowServer's blurs; a later choice in System
Settings is kept.

Why it is slow: the GPU is the CPU. While Safari's window is dragged WindowServer posts about
13 command buffers a second, each of 30 to 35 render passes and 80 to 100 draws, and
`gpu-host`'s completions say the GPU ran 700 to 870 ms of every second. A profile puts three
quarters of `gpu-host`'s samples in llvmpipe's generated shader code. A frame costs about 0.33
core-seconds with `LP_NUM_THREADS=0` or `1`, and the 8 threads of the default do not divide
that: 5.4 frames a second with 2.7 cores busy (0.5 core-seconds a frame) against 5.1 with
`LP_NUM_THREADS=2` and 1.9 cores, and 3.6 to 3.8 with 0 or 1. So `LP_NUM_THREADS=2` gives the
same speed for far less of the host's CPU. Pinning `gpu-host` or the guest's processes to
fewer cores, keeping every core busy, `IDROID_REFRESH=120` and a symbolized build changed
nothing; a 960x540 panel gave 7 to 7.7 with a Terminal window dragged (not comparable with the
Safari numbers). A drag of the desktop at 24 to 25 frames a second shows the guest and the
panel link can go faster: it is the full-window compositing that costs. Only a real GPU
(`--device /dev/dri`) or fewer pixels would change that much; this VM has none.
`IDROID_GPU_ARGS="--trace-draws"` makes `gpu-host` log every command buffer's passes, textures
and fragment functions (`gpu-host.log`). A boot to the login window takes about 22 s on a clean
start.

Guest code that needs an Armv8.5 instruction the host lacks is emulated by `ikernel`
(`kernel/isa_compat.cpp`): on a Neoverse-N1 host macOS 27's WebKit WebContent executes
FRINT32Z and its relatives (FEAT_FRINTTS) and died with SIGILL without it.

**Without Docker.** `scripts/linux-native.sh extract IMAGE` copies the executables out of
the image and `scripts/linux-native.sh start` runs `docker/entrypoint.sh` straight on the
host (as root, with the volume in `~/idroid-native/data`); `stop` ends it. The web viewer
listens on every address and has no authentication.

(With Compose: `IDROID_DEVICE=MacBookAir10,1 docker compose up --build`.) The web viewer
then shows a landscape desktop: the mouse (left, right and middle buttons), the scroll
wheel and your keyboard (⌘ is the browser's Meta key) go to macOS; click the screen first
so it has the keyboard focus. `IDROID_MAC_PANEL=WxH[@PPI]` changes the desktop's size
(default `1920x1080@166` with a `/dev/dri` render node, `1280x720@166` without). macOS is young: expect daemons and apps that do not run.
Local IPSWs work too: put the *universal macOS* `*.ipsw` in `/data/mac/firmware`.

### Troubleshooting & bug reports

Read [KNOWN-ISSUES.md](KNOWN-ISSUES.md) before opening an issue. To share logs for a bug
report, long-press iDroid's icon → **Settings** → **Share logs** right after the problem
(before reopening the app, as each boot overwrites the log) and attach the ZIP to a
[bug report](https://github.com/tiann/iDroid/issues/new/choose).

## Documentation

Want to build iDroid from source, inspect how it works, or contribute?

| Document | Contents |
| --- | --- |
| [docs/building.md](docs/building.md) | Building from source, deploying from a computer, and host-side firmware setup |
| [docs/development.md](docs/development.md) | Running tests, `ikernel` options, remote panel/audio tools, and debugging |
| [docs/architecture.md](docs/architecture.md) | System internals, Android app details, host links, and repository layout |
| [gpu/README.md](gpu/README.md) | Hardware rendering, GPU build, tests, and frame-rate benchmarks |
| [docs/gpu/README.md](docs/gpu/README.md) | GPU engineering notes and driver workarounds |
| [KNOWN-ISSUES.md](KNOWN-ISSUES.md) | Known issues, device requirements, and GPU support status |
| [CONTRIBUTING.md](CONTRIBUTING.md) | Licensing rules, DCO sign-off, and clean-room policy |

## Legal

iDroid is an independent project, not affiliated with or endorsed by Apple or Google.
iOS and iPhone are trademarks of Apple Inc.; Android is a trademark of Google LLC.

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
  sources at the commits `gpu/sources.lock` pins, with these patches.
- `tools/fwprep/aea/` is blacktop's, under the MIT license
  ([its LICENSE](tools/fwprep/aea/LICENSE)).

Contributions are under the license of the files they change, signed off under the
Developer Certificate of Origin: [CONTRIBUTING.md](CONTRIBUTING.md).

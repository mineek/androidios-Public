# Androidios

Android GSIs as an iOS app, for stock iPhones without JIT. Based on
[linuxios](https://github.com/mineek/linuxios-Public). **Work in progress**; see Status.

> [!IMPORTANT]
> **Free Apple developer accounts do not work with Androidios.** You need a paid
> Apple Developer Program membership, an **Apple Development** certificate,
> and a development provisioning profile that grants both **Extended Virtual
> Addressing** and **Increased Memory Limit**. See [Install](#install).

## How it works

iPhones and Android use the same instruction set, so nothing is emulated: at build
time `tools/elfpack` rewrites the few instructions that cannot run in an iOS app
(system calls, the thread pointer, x18, ...) in every program and library of the
GSI and puts the result in signed dylibs. The app maps that code into the
Android processes. `runtime/` is the Linux kernel's side of it.

What Android needs on top of what linuxios does:

- **Memory.** All processes share the address space of one app. `image/malloc`
  puts an allocator in bionic that does not reserve 8 GB per process, and
  `app/Gsi.c` takes out what else reserves gigabytes. ART reserves
  896 MB per process, not gigabytes, and the linker leaves no random gaps between
  libraries: an app takes 1.2 GB of the 64.
- **Mounts.** There is one mount namespace. Bind mounts of the system are another name
  for a path (`runtime/fs/mount.c`); those an app makes for itself are left out.
- **Binder** is in `runtime/android/binder.c`, written for this: a message is copied
  once, into the buffer of the process that receives it.
- **APEXes** are unpacked at build time (`image/unpack.sh`); there is no apexd.
- **ART** has 32-bit references, but iOS has no memory below 4 GB. `image/art` builds
  ART from source with a heap base: a reference is the distance from the start of a
  896 MB window that each process has, and compiled code keeps that start in x20.
  There is no JIT and the collector moves nothing. All Java of the image is compiled
  at build time (`image/art/aot.sh`) and packed like the native code.
- **Zygote** usually forks. Our `image/zygote` starts each app with exec so it
  can run native code. It keeps a spare process ready while resources allow.
  When many apps start at once it spaces out background launches to let earlier
  ones finish. A top-app request skips the pacing delay.
- **Hardware services** are one small process, `image/hal`: keys, battery and what
  is left of apexd.

- **APKs** are compiled completely by ART's dex2oat when they are installed, and there is
  no JIT afterwards. The first time a compiled file or a library of an app is loaded,
  `runtime/native/late.c` translates it and signs it with the certificate that the app
  itself was signed with (put the `.p12` in the app's folder in Files). Libraries for
  systems with 4K pages, which most older games have, are converted: iOS pages have 16K,
  so the data moves away from the code (`tools/elfpack/align.h`, `tests/align`).

### Performance and memory

For a lighter graphics workload, touch and hold the app icon and choose
*Android System → Display Performance → Use Performance Mode*. This renders
Android at 75% of native width and height, adjusts the density to keep the
layout similar, and caps refresh at 60 Hz. It draws about 44% fewer pixels.
Text can look softer. Choose *Use Native Resolution* to return to the default.
Changes apply the next time Android starts.

On iOS, Android sees two cores to keep thread pools small. iOS can schedule
the work across all physical cores. Regular apps get up to two additional
Binder workers and load framework resources as needed. System services
keep their Binder limits and the system server still preloads resources.

When iOS gives the app up to 4 GiB, Android sees three quarters of that
memory budget and the display runs at up to 60 Hz even at native resolution.
With less than 4 GiB of reported Android RAM, Android uses low-RAM mode.

Android threads and iOS frameworks share one process limit. When threads or
memory run low, the runtime uses Android's `oom_score_adj` priorities to close
cached apps first, then background services. Switching back to an app can
require reloading it. Look for `DEVICE` and `MEMORY` in `android.log` to see
the budget and which processes were closed.

For development, launch with `LX_FRAME_TIMING=1`. Each `FRAME` line logs
the start of Metal submission, layer count, submission cost and live threads.
On a physical display, `PRESENT` logs the drawable's presentation time
in microseconds, or zero for a skipped frame. Compare successive nonzero
presentation times during motion to measure visible frame spacing. The two
timestamps use different clocks. On the Mac CLI,
`LX_HZ` sets the guest refresh rate (default 60). Use
`LX_SIZE=990x2014@2.15625 LX_REDUCED_RESOLUTION=1 LX_HZ=60` to reproduce
the 17 Pro Max performance-mode configuration. The reduced-resolution flag
sets the logical density and `LX_SIZE` sets the dimensions.

## Install

Androidios requires iOS 26 on an A14 or newer. Download the IPA from
[Releases](https://github.com/mineek/androidios-Public/releases) or [build it yourself](#build).

**Free accounts do not work.** Use an **Apple Development** certificate from
a paid developer team. The development provisioning profile for your device
and the signed app must include both entitlements from
[`app/androidios.entitlements`](app/androidios.entitlements).

| Capability | Required entitlement |
| --- | --- |
| Extended Virtual Addressing | `com.apple.developer.kernel.extended-virtual-addressing` |
| Increased Memory Limit | `com.apple.developer.kernel.increased-memory-limit` |

1. Sign the app and every library in `Frameworks/*.dylib` with the same
   development certificate. Make sure your signing tool preserves both entitlements.
2. Enable Developer Mode on the iPhone and install the signed IPA.
3. To install APKs or use another system image, export the same certificate
   and private key as a password-protected `.p12`. Open it with Androidios
   or put it in the app’s folder in Files, then enter the password in the app.
   Never share the `.p12` or the signed IPA.

Open APKs (including `.apks`, `.xapk` and `.apkm`) with Androidios from Files
or the share sheet. Updating Androidios preserves `/data`. If something goes
wrong, check `android.log` in the app’s folder in Files.

## Build

Needs an Apple silicon Mac with Xcode, Docker, JDK 21, and
`brew install meson ninja lld llvm libarchive libclc spirv-llvm-translator spirv-tools bison pkgconf`.

    image/build.sh     # downloads the GSI (Android 16 QPR2), the NDK and sources
    tools/build.sh     # build/Androidios.ipa, for iOS 26 and an A14 or newer
    tools/build.sh mac # the same app for the Mac (Catalyst), for tests

Run `image/build.sh` again after changing `image/zygote`. It rebuilds
`app_process64` even when the compiled Java framework is cached.

## Another system, root, starting over

Touch and hold the app's icon and choose *Android System*. If the app is not running, the menu
comes before Android starts, so it also helps if Android does not start any more. It can

- erase all data, and keep the system;
- install another system image (GSI): Android 16 for arm64 with an ext4 file system, as `.img`
  (also sparse), `.7z`, `.zip`, `.xz` or `.gz`. `app/Gsi.c` unpacks it and changes it for iOS.
  This needs the [signing certificate](#install), as all of its machine code is signed on the device. The first
  start compiles its Java code. Tested with LineageOS 23.2. Images with an EROFS file system are not supported yet;
- go back to the system in the app;
- root the system with [Magisk](https://github.com/topjohnwu/Magisk), which comes with the app
  (`image/overlay/vendor/etc/ios/root.sh`). Allow apps on the Superuser page of the Magisk app: since version 31.1 it
  does not ask. Modules work; Zygisk does not, and is switched off at each start.

## Status

- [x] bionic, toybox and the shell run as native code (on the Mac)
- [x] Android's own init boots with a vendor partition of ours
- [x] ART runs precompiled Java, as fast as the original does on Linux
- [x] binder; servicemanager and the native services talk to each other
- [x] system_server starts all of its services, and apps start
- [x] it boots to the home screen (on the Mac, in about 25 seconds the first time)
- [x] storage for apps: FUSE, served by MediaProvider, with passthrough
- [x] network: Android gets one that looks like the one iOS uses (Wi-Fi, cellular), and its own resolver asks iOS's DNS servers
- [x] the app: screen, touch, hardware keyboards and sound (on the Mac and on an iPhone)
- [x] WebView: pages are shown by iOS's WebKit behind Android's screen (app/Web.m, image/webview), since Chromium
  wants 16 GB of addresses per process and JIT. Typing is with Android's keyboard; each app has its own cookies.
- [ ] WebView: intercepting requests over https, message ports, printing, find, camera and microphone
- [x] display and GPU: SurfaceFlinger, ANGLE and Skia on Metal, on the Mac and on an iPhone 17 Pro Max
- [x] APKs from F-Droid, unchanged: apps, and 3D games at full speed (SuperTuxKart on the Mac, Subway Surfers on the iPhone)
- [x] another GSI (LineageOS 23.2), Magisk, factory reset

## Licence

GPL version 3, as linuxios and [iSH](https://github.com/ish-app/ish), which
`runtime/` comes from; see `runtime/LICENSE.md` and `runtime/THIRD_PARTY_NOTICES.md`.
The build puts an unchanged Magisk, also GPL version 3, in the app; `image/fetch.sh` says from where.

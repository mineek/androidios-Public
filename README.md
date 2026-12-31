# Androidios

Run Android 16 arm64 GSIs on Apple silicon Macs and stock iPhones. Based on
[linuxios](https://github.com/mineek/linuxios-Public). **Work in progress**. See [Status](#status).

## macOS

Build on an Apple silicon Mac with Metal 4, macOS 26 or later and the
[build dependencies](#build). The local Mac build signs itself ad hoc.
It needs no iPhone provisioning profile or exported signing key. A prebuilt
graphics driver can raise the minimum macOS version to its own deployment target.

    tools/build.sh mac
    open build/mac/Androidios.app

Choose **Android 16 · AOSP** and click **Start Android**, or use **Import System
Image…** to install an Android 16 arm64 ext4 GSI (raw or sparse `.img`, `.7z`,
`.zip`, `.xz` or `.gz`). EROFS is unsupported. The first boot of a new GSI
compiles its Java framework and apps. Quit and reopen to select another system.
Each import gets its own apps, data and WebKit storage. Use the existing entry
on subsequent launches to keep your data.

- Click and drag to touch, scroll to swipe and use the physical keyboard to type.
  Escape or right-click goes back. The **Android** menu has Home (⌘1),
  Recent Apps (⌘2), power and **Install APK…** (⌘O).
- Android always plays at its full volume. Set how loud it is on the Mac or iPhone.
- Choose **Desktop** for an imported system such as LineageOS 23.2 to get
  Android’s desktop mode: apps in windows, on the full screen in its own
  resolution. The mouse and trackpad then work as a mouse, with hover, right
  click and scrolling. Leave or enter full screen with ⌃⌘F. **Phone** gives the
  same system, apps and data back as a phone at the next start. The AOSP image
  has no desktop mode on its own screen, and One UI’s DeX is not supported.
- Choose 1080 × 2160 for detail or 810 × 1620 for 44% fewer pixels.
  Resizing the window scales the presentation and input without restarting
  SurfaceFlinger. Refresh rate is set from the screen at launch.
- The sandbox keeps systems and `android.log` in
  `~/Library/Containers/com.androidios.mac/Data/Library/Application Support/`.
  Shader and translation caches live under the container’s `Library/Caches`.

### Galaxy S25 Ultra One UI 9 on the Mac

The optional importer targets Android Runner's **S938BXXSEDZL1** ext4 image
for the SM-S938B. It needs both converted APEX payloads inside that image.
It cannot import a raw Samsung firmware download or other Android 17 releases.
Allow at least 30 GB of additional disk space for installation, compilation and caches.

After preparing the normal Android 16 system with `image/build.sh`, install
`e2fsprogs` for `debugfs` and run the following from the repository root.

    tools/oneui.sh /path/to/OneUI9-S25Ultra-S938BXXSEDZL1.img
    tools/build.sh mac
    open build/mac/Androidios.app

Choose **Import System Image…** and select that same image. Leave Magisk off
for the first boot. Samsung setup can take several minutes while Android
compiles hundreds of packages. On subsequent launches select the installed
One UI entry. Keep the generated `build/oneui.lxar` for local rebuilds. It
contains firmware components from your image and should stay private.

The port follows Android Runner commits `b0d81c2`, `080c28e`, `3e1db1e` and
`653208c` for the installer, Samsung services and offline modem. The Mac uses
Samsung's linker and bionic with the Androidios allocator. The modified ART
compiler requires matching `core-oj` and ART service jars from Android 16.
This combination is experimental. The guest has no phone modem, Bluetooth
controller, fingerprint sensor or Knox hardware. Services that depend on
these can fail. Samsung attestation requests can restart the guest keystore.
Chrome and Android WebView are currently unavailable on this image.
The same [host security limitations](mac/SECURITY.md) apply.

To check the setup screen on a logged-in Mac, use
`python3 tests/oneui.py --image /path/to/OneUI9-S25Ultra-S938BXXSEDZL1.img`.
This replaces only the One UI test installation. Omit `--image` to test a
second boot. The test stops before accepting any terms.

### One UI 9 on iPhone

Run `tools/oneui.sh` as above, then `tools/build.sh ipa`. The IPA then holds
Samsung firmware components: keep it to yourself. Copy the image into the app's
folder in Files and choose it as the system image. This replaces the installed
system. On an iPhone 14 Pro the installation takes about 18 minutes.

It is slower and less complete than LineageOS. One UI runs about 60 processes, so
background apps are closed and started again often, to stay within iOS's limits on
memory and address space. Services that need Samsung's KeyMint extension fail, and
can restart the guest keystore. The importer leaves out services for the modem, for Qualcomm's chip
and for diagnostics (`skip_oneui` in `app/Gsi.c`).

### Magisk on the Mac

Select an installed system, check **Enable Magisk for this system**, click
**Start Android** and confirm. New imports start with Magisk off. Quit and
reopen the app to change the setting for that installation.

The bundled Magisk 31.1 app installs after Android boots. Give it time to
appear in the app drawer. Use its **Superuser** tab to grant root to
individual apps. Zygisk is unsupported. This runtime has no guest kernel or
boot image, so modules that depend on those features may fail.

To remove Magisk, clear the checkbox and start that system again.
This uninstalls the manager and stops Magisk.
Its settings and modules remain on disk and can be active again if you
re-enable it.

**Only use trusted systems and modules.** Android root gives extensive
access to guest data. All systems run within one Mac app sandbox. Read
[what a compromised system could do on your Mac](mac/SECURITY.md) before
using sensitive accounts or files.

### ADB from the Mac

1. In Android **Settings → About phone**, tap **Build number** seven times
   to unlock Developer options. The device name can vary by image.
2. Under **System → Developer options**, enable **USB debugging** and
   confirm. Repeat this step after each boot on AOSP and LineageOS.
   No cable or wireless pairing is needed.
3. Choose **Android → Copy ADB Connect Command** in the Mac menu bar.
   Paste it into Terminal with [Android Platform Tools](https://developer.android.com/tools/adb)
   installed, or run `adb connect 127.0.0.1:15555`.
4. Approve the Mac in Android’s **Allow USB debugging?** dialog. The first
   connect may report `failed to authenticate` while the dialog is open.
   Check for `device` in `adb devices`, then open a shell with
   `adb -s 127.0.0.1:15555 shell`.

The Mac app configures Android’s own ADB daemon to listen on loopback.
Turn off USB debugging or Developer options to stop it. To disconnect just
the Mac client, use `adb disconnect 127.0.0.1:15555`. The runtime sends
Android logs to `android.log` and does not provide the usual `adb logcat` buffers.

### Mac architecture and limits

The AppKit host uses a CAMetalLayer, a display link, AVAudioEngine and WebKit.
It reuses the ARM64 runtime, Binder, ART, Android HALs and Vulkan-to-Metal driver.
Android sees up to eight cores and 8 GiB. The Mac host leaves the phone-specific
thread ceiling and background reclaim policy off.

Bundled native code maps directly from signed packs. For imported systems and
APKs the runtime translates ARM64 code on demand. It reads a translation into
writable memory once, changes it to read/execute, then maps the same pages
copy-on-write at each guest’s ELF addresses. The writable cache files are
never mapped executable by the AppKit host. App Sandbox stays enabled.
The bundle includes the graphics driver and its SPIRV-Tools dependency.

Only run trusted images and apps. Android processes share one native macOS
process, its sandbox, network permissions and data. Separate systems preserve
state but provide no security isolation from one another. There is no guest
Linux kernel. Some system calls, hardware integrations and Google services
can behave differently from a physical device. This is a local development
build using the existing code signer, without Hardened Runtime or notarization.

### Testing on a Mac

Run in a logged-in desktop session with the app closed. The tests verify signing,
the sandbox entitlement and linked libraries. They wait for Android boot completion
and Quickstep Launcher, send a drag to the app window, and measure nonzero Metal
presentation timestamps. LineageOS checks also look for Google Play services and
the Play Store in Android logs. They do not authenticate a Google account.

    python3 tests/mac.py --fresh --image /path/to/LineageOS-GAPPS-EXT4-GSI.img
    python3 tests/mac.py --reuse
    python3 tests/mac.py --reuse --reduced
    python3 tests/mac.py --reuse --desktop
    python3 tests/mac.py --reuse --magisk
    python3 tests/mac.py --reuse --no-magisk

The first command resets the dedicated AOSP test system, imports the GSI through
a temporary signed bundle, and replaces the LineageOS test system. The other
commands reuse the installed test systems. They live under `Application Support/Tests`,
separate from normal launches. The app shares its translation cache across runs.
Logs are in `build/mac/{aosp,lineage}.log`. The timing sample covers one launcher
gesture and can include idle gaps. It does not predict sustained game performance.
The Magisk tests check the daemon startup stages, manager installation or
removal and the guest `su` command's presence or absence.

## iOS requirements

> [!IMPORTANT]
> **Free Apple developer accounts do not work on iPhone.** You need a paid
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

Both display modes request the screen’s maximum refresh rate, including
**120 Hz on iPhone 14 Pro**. On high-refresh displays, Androidios turns off
SurfaceFlinger’s frame rate override so it can render at the full display rate.
Actual frame rates depend on the Android app, iOS and the workload.
Performance Mode renders Android at 75% of native width and height, drawing
about 44% fewer pixels. Android density, touch and WebView scale together.

On high-refresh displays with an app memory budget of 4 GiB or less, Performance
Mode is the default unless you already chose a resolution. For sharper text,
touch and hold the app icon and choose *Android System → Display Performance
→ Use Native Resolution*. Changes apply the next time Android starts.

On iOS, Android sees two cores to keep thread pools small. iOS can schedule
the work across all physical cores. Regular apps get up to two additional
Binder workers and load framework resources as needed. System services
keep their Binder limits and the system server still preloads resources.

When iOS gives the app up to 4 GiB, Android sees three quarters of that
memory budget. Below 4 GiB of reported RAM, Android uses low-RAM mode and
limits app compilation to two threads in the foreground and one in the
background. At first boot or after an update, it compiles up to two packages
at a time with two workers each. Android runs one normal broadcast queue and keeps a
separate queue for urgent broadcasts. On custom images such as LineageOS with
GApps, the first launch also translates large compiled files. Androidios
caches the result.

Android threads and iOS frameworks share one process limit. When threads or
memory run low, the runtime uses Android's `oom_score_adj` priorities to close
cached apps first, then background services. Switching back to an app can
require reloading it. Above 300 threads, one that has waited for a few seconds in
epoll, a futex or binder gives its iOS thread back until something arrives
(`runtime/kernel/rest.c`). Look for `DISPLAY`, `DEVICE` and `MEMORY` in
`android.log` to see the requested refresh rate, the memory budget and which
processes were closed. After a restart, the previous log is `android.log.old`.

All Android processes also share the address space of one iOS app. iOS never frees
the addresses of signed code, so each library stays where it is for the next process
that loads it. About 64 GB can hold code. Stacks, native heaps and files that are only
read go to another 50 GB behind iOS's own shared libraries, where iOS runs no code.
`SPACE` lines in the log tell when it gets full (`runtime/native/native_mem.c`).

`tests/create` checks that threads can create one file at once.
To test this on a Mac, build `tests/rest`, `tests/group`, `tests/mapstress` and `tests/artload`
with their `build.sh` and run them with `build/host/ish -r "$PWD/build/tests" /rest`. `LX_REST=0`
makes threads rest however few there are. With `LX_PACKS=build/system/packs` and an
unpacked Android root (`-f`), the CLI runs native code like the app, and `LX_ROOM=48`
gives it a separate range of 48 GB for data.

For development, launch with `LX_FRAME_TIMING=1`. On iOS, `DISPLAY` reports
the display link’s measured callback rate every 240 ticks. Each `FRAME` line logs
the start of Metal submission, layer count, submission cost and live threads.
On a physical display, `PRESENT` logs the drawable's presentation time
in microseconds, or zero for a skipped frame. Compare successive nonzero
presentation times during motion to measure visible frame spacing. The two
timestamps use different clocks. On the Mac CLI,
`LX_HZ` sets the guest refresh rate (default 60). Use
`LX_SIZE=884x1784@2.15625 LX_REDUCED_RESOLUTION=1 LX_HZ=120` to reproduce
a reduced-resolution 14 Pro display. The reduced-resolution flag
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
    tools/build.sh mac      # native sandboxed AppKit app for Apple silicon
    tools/build.sh catalyst # iOS interface on macOS, for comparison

Run `image/build.sh` again after changing `image/zygote`. It rebuilds
`app_process64` even when the compiled Java framework is cached.
After changing `image/overlay`, `image/java/overlay` or `image/java/desktop`, `tools/update.sh`
puts them into the image that is built already.

## Another system, root, starting over on iOS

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

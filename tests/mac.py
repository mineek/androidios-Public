#!/usr/bin/env python3
"""Boot the signed AppKit app in its test directory on a logged-in Mac."""
import argparse
import os
from pathlib import Path
import plistlib
import re
import statistics
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
APP = ROOT / "build/mac/Androidios.app"
TESTS = Path.home() / "Library/Containers/com.androidios.mac/Data/Library/Application Support/Tests"


def has_magisk(system, enabled):
    packages = system / "data/system/packages.list"
    if not packages.exists():
        return False
    installed = any(line.startswith("com.topjohnwu.magisk ") for line in packages.read_text().splitlines())
    return all(state == enabled for state in (
        installed, (system / "data/adb/.ios-app").exists(), (system / "system/bin/su").exists()))


def check_app(app):
    subprocess.run(["codesign", "--verify", "--deep", "--strict", app], check=True)
    data = subprocess.check_output(["codesign", "-d", "--entitlements", ":-", app], stderr=subprocess.DEVNULL)
    expected = {"com.apple.security." + name: True for name in (
        "app-sandbox", "network.client", "network.server", "files.user-selected.read-only")}
    if plistlib.loads(data) != expected:
        raise RuntimeError("Unexpected Mac sandbox entitlements. Review the host security assessment.")
    binary = app / "Contents/MacOS/Androidios"
    libs = list((app / "Contents/Frameworks").glob("lib*.dylib"))
    for path in [binary, *libs]:
        links = subprocess.check_output(["otool", "-L", path], text=True)
        for link in links.splitlines()[1:]:
            if not link.strip().startswith(("/System/", "/usr/lib/", "@loader_path/", "@rpath/")):
                raise RuntimeError(f"Unbundled dependency in {path.name}: {link}")
        if "UIKit" in links:
            raise RuntimeError("Expected AppKit host")
    return binary


def boot(app, lineage, fresh, reduced, magisk, desktop=False):
    cmd = [check_app(app), "--smoke"]
    name = "lineage" if lineage else "aosp"
    if lineage:
        cmd.append("--lineage")
    if fresh:
        cmd.append("--fresh")
    if reduced:
        cmd.append("--reduced")
    if desktop:
        cmd.append("--desktop")
    if magisk is not None:
        cmd.append("--magisk" if magisk else "--no-magisk")
    system = TESTS / ("custom" if lineage else "stock") / "data"
    path = ROOT / f"build/mac/{name}.log"
    print(f"Starting {name}, logging to {path}", flush=True)
    start = time.monotonic()
    ready = None
    sent = False
    markers = ["DISPLAY: " if desktop else "DISPLAY: 810x1620" if reduced else "DISPLAY: 1080x2160",
               "processing action (early-init) from (/vendor/etc/init/mac-adb.rc:",
               "precompiled images in", "Vulkan commands", "processing action (sys.boot_completed=1)",
               "Displayed com.android.launcher3/",
               "ro.system.build.fingerprint=" if lineage else "ro.system.build.fingerprint=Android/aosp_arm64/"]
    if desktop:
        markers.append("iOS mouse")
    if lineage:
        markers.extend(["com.google.android.gms", "com.android.vending"])
        if fresh:
            markers.extend(["SYSTEM: test.img: ok", "DEXOPT: done"])
    if magisk:
        markers.extend(["Magisk: ** post-fs-data mode running", "Magisk: ** late_start service mode running",
                        "Magisk: ** boot-complete triggered"])
    with path.open("wb") as out, subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=out, stderr=out) as proc:
        try:
            with path.open("rb") as stream:
                while proc.poll() is None:
                    now = time.monotonic()
                    batch = stream.read()
                    if batch:
                        # Keep a partial line across reads.
                        stream.seek(-(len(batch) - batch.rfind(b"\n") - 1), os.SEEK_CUR)
                        markers = [m for m in markers if m.encode() not in batch]
                    if not markers and not ready and (magisk is None or has_magisk(system, magisk)):
                        ready = now
                    if ready and not sent and now - ready > 10:
                        proc.stdin.write(b"s")
                        proc.stdin.flush()
                        sent = True
                    if now - start > 300 or (ready and now - ready > 35):
                        step = "swipe and exit" if ready else "Magisk package state"
                        raise RuntimeError(f"{name} timed out waiting for {markers or step}")
                    time.sleep(.1)
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
    log = path.read_text(errors="replace")
    if fresh and "starting service 'adbd'" in log:
        raise RuntimeError(f"{name} enabled ADB on a fresh install. See {path}")
    if (magisk is False or (fresh and magisk is None)) and "Magisk: ** post-fs-data" in log:
        raise RuntimeError(f"{name} started Magisk unexpectedly. See {path}")
    if proc.returncode or markers or not sent or "TEST: home" not in log:
        raise RuntimeError(f"{name} failed ({proc.returncode}), missing {markers}. See {path}")
    if lineage and not re.search(r"^TEST: ro.system.build.fingerprint=.*lineage", log, re.M | re.I):
        raise RuntimeError(f"Unexpected system fingerprint. See {path}")
    if re.search(r"START FAILED|NATIVE: .*failed|FATAL EXCEPTION|Fatal signal|ANR in |^LATE: .*refused", log, re.M):
        raise RuntimeError(f"{name} reported errors. See {path}")
    swipe = log.split("TEST: swipe")[1].split("TEST: home")[0]
    times = [int(x) for x in re.findall(r"PRESENT: ([1-9][0-9]*) us", swipe)]
    gaps = [b - a for a, b in zip(times, times[1:]) if b > a]
    if "BaseDragLayer" not in swipe and not desktop:
        raise RuntimeError(f"{name} launcher did not acknowledge the drag")
    if len(gaps) < 10:
        raise RuntimeError(f"{name} did not present enough frames during the drag")
    print(f"{name} ready in {ready - start:.1f}s, {len(times)} swipe frames, "
          f"median spacing {statistics.median(gaps)/1000:.2f} ms, "
          f"p95 {sorted(gaps)[int(len(gaps)*.95)]/1000:.2f} ms", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    source = parser.add_mutually_exclusive_group()
    source.add_argument("--image", type=Path, help="LineageOS with GApps ext4 .img to import into the test system")
    source.add_argument("--reuse", action="store_true", help="boot the previously imported LineageOS test image")
    parser.add_argument("--fresh", action="store_true", help="reset the AOSP test system")
    parser.add_argument("--reduced", action="store_true")
    parser.add_argument("--desktop", action="store_true", help="start LineageOS in desktop mode, with --reuse")
    parser.add_argument("--magisk", action=argparse.BooleanOptionalAction,
                        help="enable or remove Magisk in the selected test systems")
    args = parser.parse_args()
    boot(APP, False, args.fresh, args.reduced, args.magisk)
    if args.reuse:
        boot(APP, True, False, args.reduced, args.magisk, args.desktop)
    if args.image:
        # Use a private test bundle so the app never needs Downloads access.
        with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
            app = Path(directory) / APP.name
            subprocess.run(["cp", "-Rc", APP, app], check=True)
            subprocess.run(["cp", "-c", args.image, app / "Contents/Resources/test.img"], check=True)
            subprocess.run(["codesign", "-f", "-s", "-", "--timestamp=none", "--entitlements",
                            ROOT / "mac/App.entitlements", app], check=True)
            boot(app, True, True, args.reduced, args.magisk)

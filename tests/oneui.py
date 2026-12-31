#!/usr/bin/env python3
"""Verify One UI setup in the signed Mac app without accepting any agreements."""
import argparse
from pathlib import Path
import re
import subprocess
import tempfile
import time

from mac import APP, ROOT, check_app


def verify(app, fresh):
    path = ROOT / "build/mac/oneui.log"
    required = [
        b"ro.system.build.fingerprint=samsung/", b"/S938BXXSEDZL1:",
        b"Reading permissions from /system/etc/permissions/platform.xml",
        b"Reading permissions from /system/etc/permissions/rcsopenapi_library.xml",
        b"processing action (sys.boot_completed=1)",
        b"Displayed com.sec.android.app.SecSetupWizard/.UI.TermsAndConditionActivity",
        b"PRESENT: ",
    ]
    if fresh:
        required += [b"SYSTEM: test.img: ok", b"DEXOPT: done"]
    fatal = re.compile(rb"START FAILED|FATAL EXCEPTION IN SYSTEM|ANR in com\.sec\.android\.app\.SecSetupWizard"
                       rb"|AndroidRuntime: Process: (com\.android\.(systemui|networkstack\.process|phone)"
                       rb"|com\.sec\.(imsservice|android\.app\.SecSetupWizard)),"
                       rb"|starting service 'adbd'|Magisk: \*\* post-fs-data")
    cmd = [check_app(app), "--smoke", "--oneui"]
    start = time.monotonic()
    ready = None
    with path.open("wb") as out, subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=out, stderr=out) as proc:
        try:
            with path.open("rb") as stream:
                pending = b""
                while proc.poll() is None:
                    batch = pending + stream.read()
                    complete, _, pending = batch.rpartition(b"\n")
                    if fatal.search(complete):
                        raise RuntimeError(f"Boot failed or a development service started unexpectedly. See {path}")
                    required = [m for m in required if m not in complete]
                    now = time.monotonic()
                    if not required and ready is None:
                        ready = now
                    if ready and now - ready > 15:
                        proc.stdin.write(b"q")
                        proc.stdin.flush()
                        if proc.wait(timeout=10):
                            raise RuntimeError(f"Abnormal shutdown. See {path}")
                        print(f"One UI setup displayed in {ready - start:.1f}s")
                        return
                    if now - start > 900:
                        break
                    time.sleep(.25)
            raise RuntimeError(f"One UI stopped or timed out waiting for {required}. See {path}")
        finally:
            if proc.poll() is None:
                proc.kill()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, help="Replace the dedicated One UI test system from this raw image")
    args = parser.parse_args()
    if args.image:
        if not (APP / "Contents/Resources/oneui.lxar").is_file():
            parser.error("Build with tools/oneui.sh and tools/build.sh mac first")
        with tempfile.TemporaryDirectory(dir=ROOT / "build") as directory:
            app = Path(directory) / APP.name
            subprocess.run(["cp", "-Rc", APP, app], check=True)
            subprocess.run(["cp", "-c", args.image, app / "Contents/Resources/test.img"], check=True)
            subprocess.run(["codesign", "-f", "-s", "-", "--timestamp=none", "--entitlements",
                            ROOT / "mac/App.entitlements", app], check=True)
            verify(app, True)
    else:
        verify(APP, False)

#!/usr/bin/env python3
# SPDX-FileCopyrightText: MunkiCast contributors
# SPDX-License-Identifier: GPL-3.0-or-later
"""Re-sign the output of `package-macos` with Developer ID, notarize it and rebuild the DMG.

Usage: SIGN_IDENTITY=<sha1> python3 tools/sign-macos.py build/macos
Notarization reads APPLE_ID and APPLE_APP_PASSWORD (and optional APPLE_TEAM_ID).
Set SKIP_NOTARIZE=1 to only sign.
"""
import json
import os
import plistlib
import subprocess
import sys
import tempfile
import time
from pathlib import Path

TEAM_ID = os.environ.get("APPLE_TEAM_ID") or "AA84EYZAND"
MAGIC = {bytes.fromhex(v) for v in ("cffaedfe", "feedfacf", "cafebabe", "cafebabf")}

CAPTURE = ["com.apple.security.device.camera", "com.apple.security.device.audio-input"]
# Third-party VST plugins are signed by other teams, so the host must relax library validation.
PLUGINS = ["com.apple.security.cs.disable-library-validation"]
WEBENGINE = [
    "com.apple.security.cs.allow-jit",
    "com.apple.security.cs.allow-unsigned-executable-memory",
    "com.apple.security.cs.disable-library-validation",
    "com.apple.security.cs.disable-executable-page-protection",
]
WORKERS = {"munkicast-render": CAPTURE, "munkicast-source": CAPTURE, "munkicast-vst": PLUGINS}


def run(*cmd):
    print("+", " ".join(map(str, cmd)), flush=True)
    subprocess.run([str(c) for c in cmd], check=True)


def is_macho(path):
    if path.is_symlink() or not path.is_file():
        return False
    with path.open("rb") as f:
        return f.read(4) in MAGIC


def main_executable(bundle):
    with (bundle / "Contents/Info.plist").open("rb") as f:
        return bundle / "Contents/MacOS" / plistlib.load(f)["CFBundleExecutable"]


def plan(app):
    """Return (path, entitlements) pairs, innermost code first and the app itself last."""
    bundles = [p for p in app.rglob("*.app") if p.is_dir() and not p.is_symlink()]
    mains = {main_executable(b) for b in bundles + [app]}
    targets = [p for p in app.rglob("*") if is_macho(p) and p not in mains] + bundles
    targets.sort(key=lambda p: (-len(p.parts), str(p)))
    out = []
    for t in targets:
        ent = None
        if t.name == "QtWebEngineProcess.app":
            shipped = t / "Contents/Resources/QtWebEngineProcess.entitlements"
            ent = shipped if shipped.is_file() else WEBENGINE
        elif t.parent == app / "Contents/MacOS":
            ent = WORKERS.get(t.name)
        out.append((t, ent))
    out.append((app, CAPTURE))
    return out


def notarize(path):
    creds = ["--apple-id", os.environ["APPLE_ID"], "--team-id", TEAM_ID,
             "--password", os.environ["APPLE_APP_PASSWORD"]]
    print(f"Notarizing {path.name}...", flush=True)
    res = subprocess.run(["xcrun", "notarytool", "submit", str(path), *creds,
                          "--wait", "--timeout", "90m", "--output-format", "json"],
                         capture_output=True, text=True)
    try:
        info = json.loads(res.stdout)
    except ValueError:
        sys.exit(f"notarytool failed:\n{res.stdout}\n{res.stderr}")
    print(f"Notarization {info.get('id')}: {info.get('status')}", flush=True)
    if info.get("status") != "Accepted":
        if info.get("id"):
            subprocess.run(["xcrun", "notarytool", "log", info["id"], *creds])
        sys.exit("Notarization was not accepted")


def staple(path):
    for attempt in range(5):
        if subprocess.run(["xcrun", "stapler", "staple", str(path)]).returncode == 0:
            return
        time.sleep(10 * (attempt + 1))
    sys.exit(f"Could not staple {path}")


def main():
    build = Path(sys.argv[1]).resolve()
    identity = os.environ["SIGN_IDENTITY"]
    do_notarize = os.environ.get("SKIP_NOTARIZE") != "1"
    stage = build / "package"
    app = stage / "MunkiCast.app"
    dmg = build / "MunkiCast-arm64.dmg"
    base = ["/usr/bin/codesign", "--force", "--timestamp", "--sign", identity]
    if os.environ.get("SIGN_KEYCHAIN"):
        base += ["--keychain", os.environ["SIGN_KEYCHAIN"]]

    run("/bin/chmod", "-R", "u+w", app)
    with tempfile.TemporaryDirectory() as tmp:
        for i, (target, ent) in enumerate(plan(app)):
            cmd = base + ["--options", "runtime"]
            if isinstance(ent, list):
                f = Path(tmp) / f"{i}.plist"
                f.write_bytes(plistlib.dumps({k: True for k in ent}))
                ent = f
            if ent:
                cmd += ["--entitlements", ent]
            run(*cmd, target)
        run("/usr/bin/codesign", "--verify", "--deep", "--strict", "--verbose=2", app)

        if do_notarize:
            archive = Path(tmp) / "MunkiCast.zip"
            run("/usr/bin/ditto", "-c", "-k", "--keepParent", app, archive)
            notarize(archive)
            staple(app)

    for attempt in range(5):
        dmg.unlink(missing_ok=True)
        res = subprocess.run(["/usr/bin/hdiutil", "create", "-volname", "MunkiCast",
                              "-srcfolder", str(stage), "-format", "UDZO", str(dmg)])
        if res.returncode == 0:
            break
        time.sleep(5 * (attempt + 1))
    else:
        sys.exit("Could not create the DMG")
    run(*base, dmg)

    if do_notarize:
        notarize(dmg)
        staple(dmg)
        run("/usr/sbin/spctl", "--assess", "--type", "execute", "--verbose=2", app)
    print(f"Done: {dmg}")


if __name__ == "__main__":
    main()

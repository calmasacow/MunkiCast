#!/usr/bin/env python3
# SPDX-FileCopyrightText: MunkiCast contributors
# SPDX-License-Identifier: GPL-3.0-or-later
"""Reject missing or host-dependent libraries in a macdeployqt bundle."""
import concurrent.futures
from pathlib import Path
import subprocess
import sys

app = Path(sys.argv[1]).resolve()
frameworks = app / "Contents/Frameworks"
executables = app / "Contents/MacOS"
magic = {bytes.fromhex(value) for value in
         ("cffaedfe", "feedfacf", "cafebabe", "bebafeca", "cafebabf", "bfbafeca")}
binaries = []
for path in app.rglob("*"):
    if path.is_symlink() or not path.is_file():
        continue
    with path.open("rb") as file:
        if file.read(4) in magic:
            binaries.append(path)


def check(path):
    def otool(option):
        return subprocess.check_output(["/usr/bin/otool", option, str(path)], text=True)

    ids = set(otool("-D").splitlines()[1:])
    errors = []
    for line in otool("-L").splitlines():
        if not line.startswith("\t"):
            continue
        dependency = line.strip().split(" (", 1)[0]
        if dependency in ids or dependency.startswith(("/System/Library/", "/usr/lib/")):
            continue
        locations = {
            "@rpath/": [frameworks],
            "@loader_path/": [path.parent],
            "@executable_path/": [executables, path.parent],
        }
        candidates = [base / dependency[len(prefix):]
                      for prefix, bases in locations.items() if dependency.startswith(prefix)
                      for base in bases]
        if not any(candidate.is_file() and candidate.resolve().is_relative_to(app)
                   for candidate in candidates):
            errors.append(f"{path.relative_to(app)}: {dependency}")
    return errors


with concurrent.futures.ThreadPoolExecutor(max_workers=6) as pool:
    errors = [error for result in pool.map(check, binaries) for error in result]
if not binaries or errors:
    sys.exit("Bundle dependency check failed:\n" + "\n".join(errors))
print(f"Bundle dependency check passed: {len(binaries)} Mach-O files")

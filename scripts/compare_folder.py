#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compares a dump that is a folder of loose files with an NSD, file by file: compare_folder.py <folder> <file.nsd>

The folder has base/, updates/<version>/, switch2/updates/<version>/ and dlc/<title ID>/<version>/, each with any of exefs, romfs, logo,
control, legal, manual and meta in it. Nothing is changed. It ends with 0 if every file in the folder is in the NSD and the same."""
import hashlib, os, re, subprocess, sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

TOOL = Path(__file__).resolve().parent.parent / "build/nsdtool"
SECTIONS = {"exefs": ("Program", 0), "romfs": ("Program", 1), "logo": ("Program", 2), "control": ("Control", 0),
            "legal": ("LegalInformation", 0), "manual": ("HtmlDocument", 0), "meta": ("Meta", 0)}


def contents(nsd):
    """{(title ID, version, type, ID offset): content ID}, and the title ID of the base."""
    out, title, base = {}, None, None
    for line in subprocess.run([TOOL, "info", nsd], capture_output=True, text=True, check=True).stdout.splitlines():
        if m := re.match(r"(\w+) ([0-9a-f]{16}) v(\d+) for", line):
            title = int(m[2], 16), int(m[3])
            base = title[0] - 0x800 if m[1] == "Patch" else base
            base = title[0] if m[1] == "Application" else base
        elif m := re.match(r"  ([0-9a-f]{32}) (\w+?)(?:, ID offset (\d+))?, \d+ bytes", line):
            out[(*title, m[2], int(m[3] or 0))] = m[1]
    return out, base


def folder_parts(folder, base):
    """(folder, title ID, version or None for any, ID offset) of each title in the folder."""
    yield folder / "base", base, None, 0
    for p in folder.glob("updates/*/"):
        yield p, base + 0x800, int(p.name), 0
    for p in folder.glob("switch2/updates/*/"):
        yield p, base + 0x800, int(p.name), 1
    for p in folder.glob("dlc/*/*/"):
        yield p, int(p.parent.name, 16), int(p.name), 0


def sha(path):
    with open(path, "rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def main(folder, nsd):
    have, base = contents(nsd)
    wanted, covered = [], set()
    for part, title, version, offset in folder_parts(folder, base):
        for name in sorted(p.name for p in part.iterdir() if p.is_dir()) if part.is_dir() else ():
            kind, index = SECTIONS.get(name, (None, 0))
            if title != base and title != base + 0x800 and kind == "Program":
                kind, index = "Data", 0  # an add-on's only section. Its update has the ID 0x800 higher.
            ids = [i for (t, v, k, o), i in have.items() if k == kind and o == offset and version in (None, v) and
                   (t == title or (kind == "Data" and t == title + 0x800))]
            wanted.append((part / name, ids[0] if ids else None, index))
    with ThreadPoolExecutor(os.cpu_count()) as pool:
        needed = sorted({i for _, i, _ in wanted if i})
        listing = {}
        for r in pool.map(lambda i: subprocess.run([TOOL, "files", nsd, i], capture_output=True, text=True), needed):
            if r.returncode:
                sys.exit(r.stderr)
            for line in r.stdout.splitlines():
                content, index, digest, _, path = line.split(" ", 4)
                listing.setdefault((content, int(index)), {})[path.lstrip("/")] = digest
        bad = files = size = 0
        for path, content, index in wanted:
            shown = path.relative_to(folder)
            # The names and ends of what couldn't be listed must not pass for an empty folder.
            old = [Path(r) / f for r, _, fs in os.walk(path, onerror=lambda e: sys.exit(str(e))) for f in fs if f != ".DS_Store"]
            if not content:
                print(f"NOT IN THE NSD  {shown}, {len(old)} files")
                bad += 1
                continue
            covered.add((content, index))
            mine, theirs = dict(zip((str(p.relative_to(path)) for p in old), pool.map(sha, old))), listing.get((content, index), {})
            different = [f for f in mine if f in theirs and mine[f] != theirs[f]]
            missing, extra = [f for f in mine if f not in theirs], [f for f in theirs if f not in mine]
            files += len(old)
            size += sum(p.stat().st_size for p in old)
            bad += len(different) + len(missing)
            print(f"{'DIFFERENT      ' if different or missing else 'the same       '} {shown}, {len(old)} files")
            for what, names in ("different", different), ("not in the NSD", missing), ("only in the NSD", extra):
                if names:
                    print(f"    {len(names)} {what}: {', '.join(sorted(names)[:5])}")
    print(f"{files} files, {size / 1e9:.2f} GB: {'every one is in the NSD and the same' if not bad else f'{bad} problems'}")
    return bad != 0


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    sys.exit(main(Path(sys.argv[1]), sys.argv[2]))

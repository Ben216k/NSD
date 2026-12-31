#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""nsp_to_nsd.py --keys <folder> <file.nsp or .xci>... [-o <file.nsd>]

Makes one game's NSD from its NSPs and XCIs, with your own prod.keys (and title.keys, if a ticket is missing). It holds
everything a dump from a console does. A game split over files is given with all of them. Without -o the NSD is named
after the game, in the current folder. It needs macOS, Python 3.11 or later, and a built nsdtool.

Nothing is changed in the files or the keys, and no key is printed or saved. Every content is checked against its content record, and
everything in it against its own hashes."""
import argparse
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unicodedata
import zlib
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import nx

TOOL = Path(__file__).resolve().parent.parent / "build/nsdtool"
PREFIX = 0x4000
CHUNK = 4 << 20


def copy(storage, dest):
    with open(dest, "xb") as out:
        for at in range(0, storage.size, CHUNK):
            out.write(storage.read(at, min(CHUNK, storage.size - at)))


def sections(nca, kind, base):
    """{section index in an NSD: a RomFS's image, or a PFS0's {name: file}}"""
    out = {}
    for i in nca.sections:
        is_romfs, _, _, patch, _, _ = nca.traits(i)
        if is_romfs:
            index, value = 1 if kind == "program" else 0, nca.open(i, base if patch else None)
        else:
            value = nx.partition(nca.open(i))
            index = 0 if kind == "meta" or "main.npdm" in value else 2
        if index in out:
            raise nx.Damaged(f"{nca.name} has two sections of a kind")
        out[index] = value
    if kind == "program" and 0 not in out:
        raise nx.Damaged(f"{nca.name} has no code")
    return out


def unpack(nca, kind, base, moved, title, folder):
    """Writes one content the way nsdtool extract does. moved says that a tool has put its title key into it."""
    folder.mkdir()
    start = nca.storage.read(0, min(PREFIX, nca.storage.size))
    if moved:
        start = nca.with_rights(title) + start[0xC00:]
    (folder / f"raw.{nca.storage.size}.bin").write_bytes(start)
    if kind == "program":
        (folder / "codeinfo.bin").write_bytes(nca.code_info(start))
    for index, value in sections(nca, kind, base).items():
        if isinstance(value, dict):
            (folder / str(index)).mkdir()
            for name, file in value.items():
                copy(file, folder / str(index) / name)
        else:
            copy(value, folder / f"{index}.romfs")


def read_name(nacp):
    """(name, version) for a file name, or None for a name with letters that have no ASCII."""
    titles, count = nacp, 16
    if nacp[0x3215] == 1:  # the names are deflated
        titles, count = zlib.decompress(nacp[2:2 + int.from_bytes(nacp[:2], "little")], -15), 32

    def clean(raw):
        text = unicodedata.normalize("NFKD", raw.split(b"\0")[0].decode("utf-8", "replace"))
        text = "".join(c for c in text if not unicodedata.combining(c) and c not in "\u2122\u00ae\u00a9")
        text = text.replace("\u2019", "'").replace("\u2018", "'").replace("\u2013", "-").replace("\u2014", "-")
        text = re.sub(r":(?= |$)", " - ", text).replace(":", "-")
        text = re.sub(r"[/\\|]", "-", re.sub(r"[?*<>]", "", text)).replace('"', "'")
        return re.sub(" +", " ", text).strip().rstrip(" .-")
    version = re.sub(r"^(ver|v)[. ]*", "", clean(nacp[0x3060:0x3070]), flags=re.I)
    names = [n for n in (clean(titles[i * 0x300:i * 0x300 + 0x200]) for i in range(count)) if n and n.isascii()]
    return (names[0], version) if names and version.isascii() else None


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("files", nargs="+", type=Path)
    parser.add_argument("--keys", required=True, type=Path, help="the folder with prod.keys")
    parser.add_argument("-o", "--out", type=Path)
    args = parser.parse_args()
    if not TOOL.is_file():
        sys.exit("nsdtool isn't built: run make first")

    tickets, keys = {}, nx.Keys(args.keys)
    dumps = [nx.Dump(p, keys, tickets) for p in args.files]
    titles = [(t, m) for d in dumps for t, m in zip(d.titles, d.metas, strict=True)]
    base = [t for t, _ in titles if t.type == nx.APPLICATION]
    if len(base) != 1:
        sys.exit(f"this needs one game's base, and there are {len(base)} here")
    base = base[0]
    for t, _ in titles:
        gone = [f"{kind} {name}" for kind, _, name, _ in t.missing if kind != "delta"]
        if gone:
            sys.exit(f"{t}: {', '.join(gone)} isn't in these files")
        if t is not base and t.application != base.id:
            sys.exit(f"{t} isn't part of {base}")

    jobs = []  # (content, kind, base's content, its hash or None, title ID)
    for t, meta in titles:
        jobs.append((meta, "meta", None, None, t.id))
        for kind, offset, sha, nca in t.ncas:
            if kind == "delta":
                continue
            under = [n for k, o, _, n in base.ncas if (k, o) == (kind, offset)] if t.type == nx.PATCH else []
            jobs.append((nca, kind, under[0] if under else None, sha, t.id))

    name = None
    newest = max((t for t, _ in titles if t.type != nx.ADD_ON), key=lambda t: t.version)
    if control := newest.find("control"):
        files = nx.romfs(control[0].open(0))
        nacp = files["control.nacp"]
        name = read_name(nacp.read(0, nacp.size))
    if not args.out and not name:
        sys.exit("the game's name can't be written in ASCII: name the file with -o")
    out = args.out or Path(f"{name[0]} [{base.id:016X}][v{name[1]}].nsd")
    if out.exists():
        sys.exit(f"{out} is already there")

    def one(job):
        nca, kind, under, sha, title = job
        if sha is None:
            nca.check_name()
        moved = sha is not None and nca.check(sha, title)
        unpack(nca, kind, under, moved, title, work / nca.name.removesuffix(".nca"))
        return f"{nca.name}: {kind}, matches its {'own ID' if sha is None else 'content record'}{', with its title key put back' if moved else ''}"

    work = Path(tempfile.mkdtemp(prefix=".nsd-", dir=out.parent))
    try:
        for t, _ in titles:
            print(t)
        with ThreadPoolExecutor(4) as pool:
            for line in pool.map(one, jobs):
                print(" ", line)
        for command in (["pack", work, out], ["verify", out]):
            if subprocess.run([TOOL, *command], stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True).returncode:
                out.unlink(missing_ok=True)
                sys.exit(f"nsdtool {command[0]} failed")
        print(f"{out}: {out.stat().st_size / 1e9:.2f} GB")
    finally:
        shutil.rmtree(work)


if __name__ == "__main__":
    main()

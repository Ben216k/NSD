# SPDX-License-Identifier: MIT
"""Packs a made-up game with build/nsdtool and reads the result with a second reader, written from SPEC.md and sharing no code."""
import filecmp, hashlib, random, re, shutil, struct, subprocess, tempfile, unittest
from compression import zstd
from pathlib import Path

TOOL = Path(__file__).parent.parent / "build/nsdtool"
APP, APPLICATION, PATCH, ADDON, DATAPATCH = 0x0100123456780000, 0x80, 0x81, 0x82, 0x84
META, PROGRAM, DATA, CONTROL, DELTA = 0, 1, 2, 3, 6


def run(*args):
    return subprocess.run([TOOL, *map(str, args)], capture_output=True, text=True)


def pfs0(files):
    names, strings = b"", {}
    for name in sorted(files):
        strings[name] = len(names)
        names += name.encode() + b"\0"
    tables = 16 + 24 * len(files)
    names += bytes(-(tables + len(names)) % 32)
    head, at = struct.pack("<4sIII", b"PFS0", len(files), len(names), 0), 0
    for name in sorted(files):
        head += struct.pack("<QQII", at, len(files[name]), strings[name], 0)
        at += len(files[name])
    return head + names + b"".join(files[n] for n in sorted(files))


def read_pfs0(b):
    magic, count, size, _ = struct.unpack_from("<4sIII", b)
    assert magic == b"PFS0"
    data = 16 + 24 * count + size
    out = {}
    for i in range(count):
        offset, length, name, _ = struct.unpack_from("<QQII", b, 16 + 24 * i)
        start = 16 + 24 * count + name
        out[b[start:b.index(b"\0", start)].decode()] = b[data + offset:data + offset + length]
    return out


def read_body(ncd):
    """A content's sections as stored: {index: (kind, bytes, sha256)}."""
    magic, count, raw_size, version, _, prefix = struct.unpack_from("<8sQQII32s", ncd, 0x4000)
    assert (magic, version) == (b"NCDSECTN", 1) and prefix == hashlib.sha256(ncd[:0x4000]).digest()
    at = 0x4040 + 64 * count
    magic, version, kind, _, exponent, blocks, size = struct.unpack_from("<8sBBBBIQ", ncd, at)
    assert (magic, version, kind) == (b"NCZBLOCK", 2, 1)
    sizes = struct.unpack_from(f"<{blocks}I", ncd, at + 24)
    at += 24 + 4 * blocks
    body = b""
    for i, stored in enumerate(sizes):
        want = min(1 << exponent, size - (i << exponent))
        block = ncd[at:at + stored]
        body += block if stored == want else zstd.decompress(block)
        at += stored
    assert at == len(ncd) and len(body) == size
    out = {}
    for i in range(count):
        offset, length, kind, index, _, sha = struct.unpack_from("<QQQII32s", ncd, 0x4040 + 64 * i)
        assert offset % 0x200 == 0
        out[index] = (kind, body[offset:offset + length], sha)
    return raw_size, out


def apply_patch(section, sections_of):
    """The image a patch section gives, and how much of it is patch data."""
    base_id, base_index, _, base_size, table, table_size, magic, version, count, _, data, data_size = \
        struct.unpack_from("<16sIIQQQ4sIIIQQ", section)
    assert (magic, version) == (b"BKTR", 1)
    kind, base, _ = sections_of(base_id.hex())[base_index]
    assert kind == 2 and len(base) == base_size
    nodes = [section[table + n:table + n + 0x4000] for n in range(0, table_size, 0x4000)]
    _, buckets, size = struct.unpack_from("<IIQ", nodes[0])
    starts, entries = struct.unpack_from(f"<{buckets}Q", nodes[0], 16), []
    for b, node in enumerate(nodes[1:]):
        index, n, end = struct.unpack_from("<IIQ", node)
        mine = [struct.unpack_from("<QQI", node, 16 + 20 * i) for i in range(n)]
        assert index == b and mine[0][0] == starts[b] and end == (starts[b + 1] if b + 1 < buckets else size)
        entries += mine
    assert len(entries) == count and entries[0][0] == 0
    image, patch = b"", section[data:data + data_size]
    for (at, source, from_patch), end in zip(entries, [e[0] for e in entries[1:]] + [size]):
        image += (patch if from_patch else base)[source:source + end - at]
    assert len(image) == size
    return image, data_size


class Signer:
    """An RSA key that signs a program's code info, as Nintendo's do."""

    def __init__(self, bits, seed):
        self.random, self.size = random.Random(seed), bits // 8
        while True:
            p, q = self.prime(bits // 2), self.prime(bits // 2)
            self.n = p * q
            if self.n.bit_length() == bits and (p - 1) * (q - 1) % 65537:
                break
        self.d = pow(65537, -1, (p - 1) * (q - 1))

    def prime(self, bits):
        while True:
            p = self.random.getrandbits(bits) | 3 << (bits - 2) | 1
            if all(p % k for k in range(3, 2000, 2)) and all(pow(a, p - 1, p) == 1 for a in (2, 3, 5, 7)):
                return p

    def npdm(self):
        key = self.n.to_bytes(self.size, "big")
        acid = (self.random.randbytes(self.size) + key + b"ACID").ljust(0x400, b"\0")
        return b"META".ljust(0x78, b"\0") + struct.pack("<II", 0x100, len(acid)) + bytes(0x80) + acid

    def code_info(self):
        digest, salt = self.random.randbytes(32), self.random.randbytes(32)
        sha = lambda b: hashlib.sha256(b).digest()
        h = sha(bytes(8) + digest + salt)
        db = (b"\1" + salt).rjust(self.size - 33, b"\0")
        mask = b"".join(sha(h + i.to_bytes(4, "big")) for i in range(len(db) // 32 + 1))
        e = bytearray(a ^ b for a, b in zip(db, mask)) + h + b"\xbc"
        e[0] &= 0x7F
        signature = pow(int.from_bytes(e, "big"), self.d, self.n).to_bytes(self.size, "big")
        return signature.ljust(0x180, b"\0") + digest + b"\1\0\0\0"


class Game:
    """Writes an unpacked NSD. Contents are {ID: {index: bytes}}."""

    def __init__(self, folder):
        self.folder, self.contents, self.hashed, self.order = Path(folder), {}, [], []

    def add(self, sections, size=0x9000):
        raw = random.randbytes(size)
        content = hashlib.sha256(raw).hexdigest()[:32]
        self.contents[content] = sections
        return content, raw

    def write(self, name, raw, sections):
        folder = self.folder / name
        folder.mkdir(parents=True)
        (folder / f"raw.{len(raw)}.bin").write_bytes(raw[:0x4000])
        for index, data in sections.items():
            (folder / f"{index}.{'pfs0' if data[:4] == b'PFS0' else 'romfs'}").write_bytes(data)

    def record(self, kind, title, version, contents, base=0):
        """contents: [(type, ID offset, sections)]"""
        listed, lines, names = b"", [], []
        for content_type, id_offset, sections in contents:
            content, raw = self.add(sections)
            if sections:
                self.write(content, raw, sections)
                names.append(content + ".ncd")
            for index, data in (sections or {}).items():
                lines.append((content_type, id_offset, index, len(data), hashlib.sha256(data).hexdigest()))
            listed += bytes(32) + bytes.fromhex(content) + len(raw).to_bytes(5, "little") + bytes([1, content_type, id_offset])
        extended = struct.pack("<QQ", base, 0)
        cnmt = struct.pack("<QIBBHHHB", title, version, kind, 1, len(extended), len(contents), 0, 0).ljust(32, b"\0")
        sections = {0: pfs0({"Record.cnmt": cnmt + extended + listed + bytes(32)})}
        content, raw = self.add(sections, 0x1200)
        self.write(content + ".cnmt", raw, sections)
        self.order += [content + ".cnmt.ncd"] + sorted(names)
        text = f"{title:016x} {version} {kind} 1\n" + "".join("%d %d %d %d %s\n" % line for line in sorted(lines))
        self.hashed.append(hashlib.sha256(text.encode()).hexdigest())


def edited(image):
    """An update of an image: data moved, changed, added, dropped, and repeated."""
    b = bytearray(image)
    b[5000:5100] = random.randbytes(100)
    b[200_000:200_000] = random.randbytes(12_345)
    del b[700_001:760_000]
    b += image[100_000:300_000]
    return bytes(b)


class Format(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        random.seed(7)
        cls.temp = tempfile.TemporaryDirectory()
        cls.dir = Path(cls.temp.name)
        text = b"".join(b"%d the same words, " % i for i in range(30_000))
        base = random.randbytes(900_000) + text + bytes(300_000) + random.randbytes(400_000)
        addon = random.randbytes(600_000)
        exefs = {"main": random.randbytes(70_000), "main.npdm": b"META" * 50, "sdk": text[:90_000]}
        g = cls.game = Game(cls.dir / "loose")
        g.record(APPLICATION, APP, 0, [(PROGRAM, 0, {0: pfs0({"main": b"old" * 999}), 1: base, 2: pfs0({"NintendoLogo.png": b"logo"})}),
                                       (CONTROL, 0, {0: random.randbytes(3000)})])
        g.record(PATCH, APP + 0x800, 65536, [(PROGRAM, 0, {0: pfs0(exefs), 1: edited(base)}),
                                             (PROGRAM, 1, {0: pfs0(exefs), 1: random.randbytes(5000)}), (DELTA, 0, None)], APP)
        g.record(ADDON, APP + 0x1001, 0, [(DATA, 0, {0: addon})], APP)
        g.record(DATAPATCH, APP + 0x1801, 65536, [(DATA, 0, {0: edited(addon)})], APP + 0x1001)
        cls.nsd = cls.dir / "game.nsd"
        r = run("pack", cls.dir / "loose", cls.nsd, "-b", 14)
        assert r.returncode == 0, r.stderr

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def test_second_reader(self):
        entries = read_pfs0(self.nsd.read_bytes())
        patches = []
        want = {k: v for k, v in self.game.contents.items() if v}
        self.assertEqual({n.split(".")[0] for n in entries}, set(want))
        for name, ncd in entries.items():
            content = name.split(".")[0]
            raw_size, sections = read_body(ncd)
            self.assertEqual(set(sections), set(want[content]))
            for index, (kind, data, sha) in sections.items():
                if kind == 3:
                    data, new = apply_patch(data, lambda i: read_body(entries[i + ".ncd"])[1])
                    patches.append(new)
                self.assertEqual(data, want[content][index])
                self.assertEqual(hashlib.sha256(data).digest(), sha)
        # Only what was added, and what is around the edits, has to be patch data.
        self.assertEqual(len(patches), 2)
        self.assertLess(max(patches), 13_000)

    def test_order(self):
        # The game's records were written in the order a file has them.
        self.assertEqual(list(read_pfs0(self.nsd.read_bytes())), self.game.order)

    def test_round_trip(self):
        self.assertEqual(run("verify", self.nsd).returncode, 0)
        out, again = self.dir / "out", self.dir / "again.nsd"
        self.assertEqual(run("extract", self.nsd, out).stderr, "")
        a = {p.relative_to(out): p for p in out.rglob("*") if p.is_file()}
        b = {p.relative_to(self.dir / "loose"): p for p in (self.dir / "loose").rglob("*") if p.is_file()}
        self.assertEqual(set(a), set(b))
        self.assertTrue(all(filecmp.cmp(a[k], b[k], False) for k in a))
        run("pack", out, again, "-b", 14, "-t", 1)
        self.assertEqual(self.nsd.read_bytes(), again.read_bytes())

    def test_same_bytes_everywhere(self):
        # What every writer has to give for this game with the default settings, on any system.
        out = self.dir / "default.nsd"
        self.assertEqual(run("pack", self.dir / "loose", out).returncode, 0)
        self.assertEqual(hashlib.sha256(out.read_bytes()).hexdigest(), "1f6eb8b6fb8cca4f012626f0ecfd7e41728b2a35e8bb13013c2b3d36309bf8dd")

    def test_dump_hashes(self):
        r = run("hash", self.nsd)
        self.assertEqual(sorted(line.split()[0] for line in r.stdout.splitlines()), sorted(self.game.hashed))

    def test_compare(self):
        # The same base, with and without its update, in blocks of another size.
        sections = {}
        for kind in "same", "other":
            state = random.getstate()
            random.seed(3)
            g = Game(self.dir / kind)
            image, exefs = random.randbytes(9000), pfs0({"main": random.randbytes(500)})
            g.record(APPLICATION, APP, 0, [(PROGRAM, 0, {0: exefs, 1: image})])
            if kind == "other":
                g.record(PATCH, APP + 0x800, 1, [(PROGRAM, 0, {0: exefs, 1: edited(image * 200)})], APP)
            random.setstate(state)
            sections[kind] = self.dir / f"{kind}.nsd"
            self.assertEqual(run("pack", g.folder, sections[kind], "-b", 14 if kind == "same" else 16).returncode, 0)
        r = run("compare", sections["same"], sections["other"])
        self.assertEqual((r.returncode, [line.split()[0] for line in r.stdout.splitlines()]), (0, ["the", "only"]))

        changed = Game(self.dir / "changed")
        changed.record(APPLICATION, APP, 0, [(PROGRAM, 0, {0: exefs, 1: image[:-1] + b"?"})])
        run("pack", changed.folder, self.dir / "changed.nsd")
        r = run("compare", sections["same"], self.dir / "changed.nsd")
        self.assertEqual((r.returncode, r.stdout.count("DIFFERENT"), r.stdout.count("the same")), (1, 1, 0))

    def test_missing_content(self):
        for skip in sorted(p.name for p in (self.dir / "loose").iterdir()):
            with tempfile.TemporaryDirectory() as t:
                for p in (self.dir / "loose").iterdir():
                    if p.name != skip:
                        shutil.copytree(p, Path(t) / p.name)
                out = self.dir / "short.nsd"
                self.assertEqual(run("pack", t, out).returncode, 1, skip)
                self.assertFalse(out.exists())

    def test_added_bytes(self):
        # verify finds bytes that belong to nothing, which no hash covers.
        whole = self.dir / "clean.nsd"
        self.assertEqual(run("pack", self.dir / "loose", whole).returncode, 0)
        good = whole.read_bytes()
        count, names = struct.unpack_from("<II", good, 4)
        data = 16 + 24 * count + names

        def verify(b):
            (self.dir / "changed.nsd").write_bytes(b)
            return run("verify", self.dir / "changed.nsd").returncode

        def poke(at):
            self.assertEqual(good[at], 0)
            return good[:at] + b"\1" + good[at + 1:]

        self.assertEqual(verify(good), 0)
        self.assertEqual(verify(good + bytes(32)), 0)
        self.assertEqual(verify(good + b"hello"), 1)
        moved = bytearray(good[:data])
        for i in range(count):
            struct.pack_into("<Q", moved, 16 + 24 * i, struct.unpack_from("<Q", good, 16 + 24 * i)[0] + 16)
        self.assertEqual(verify(bytes(moved) + bytes(16) + good[data:]), 0)
        self.assertEqual(verify(bytes(moved) + b"x" * 16 + good[data:]), 1)
        sections = struct.unpack_from("<Q", good, data + 0x4008)[0]
        for at in (12, 16 + 20, data - 1, data + 0x401C, data + 0x405C, data + 0x4040 + 0x40 * sections + 10):
            self.assertEqual(verify(poke(at)), 1, hex(at))

    def test_one_application(self):
        with tempfile.TemporaryDirectory() as t:
            shutil.copytree(self.dir / "loose", Path(t) / "two")
            Game(Path(t) / "two").record(APPLICATION, APP + 0x2000, 0, [(PROGRAM, 0, {0: pfs0({"main": b"other", "main.npdm": b"x"})})])
            self.assertEqual(run("pack", Path(t) / "two", Path(t) / "two.nsd").returncode, 1)

    def test_unpacked_folder(self):
        # A section's folder is the same as its .pfs0, and anything the layout doesn't have is refused.
        def change(name, ok, edit):
            with tempfile.TemporaryDirectory() as t:
                folder, out = Path(t) / "loose", Path(t) / "out.nsd"
                shutil.copytree(self.dir / "loose", folder)
                edit(next(p for p in sorted(folder.iterdir()) if (p / "0.pfs0").exists() and p.suffix != ".cnmt"))
                self.assertEqual(run("pack", folder, out).returncode, 0 if ok else 1, name)
                return out.read_bytes() if ok else None

        def as_folder(p):
            files = read_pfs0((p / "0.pfs0").read_bytes())
            (p / "0.pfs0").unlink()
            (p / "0").mkdir()
            for name, data in files.items():
                (p / "0" / name).write_bytes(data)

        def empty_folder(p):
            (p / "0.pfs0").unlink()
            (p / "0").mkdir()

        self.assertEqual(change("nothing", True, lambda p: None), change("folder", True, as_folder))
        change("dot file", True, lambda p: (p / ".DS_Store").write_bytes(b"x"))
        change("empty folder", False, empty_folder)
        change("twice", False, lambda p: shutil.copy(p / "0.pfs0", p / "00.pfs0"))
        change("second raw", False, lambda p: shutil.copy(next(p.glob("raw.*")), p / "raw.1.bin"))
        change("stray file", False, lambda p: (p / "notes.txt").write_bytes(b"x"))
        change("leading zero", False, lambda p: (p / "0.pfs0").rename(p / "00.pfs0"))

    def test_code_info(self):
        # A Switch game with a Switch 2 Edition: 2048-bit and 3072-bit keys.
        signers = Signer(2048, 1), Signer(3072, 2)
        infos = [s.code_info() for s in signers]
        folder, out = self.dir / "signed", self.dir / "signed.nsd"
        g = Game(folder)
        code = [pfs0({"main": b"code", "main.npdm": s.npdm()}) for s in signers]
        g.record(APPLICATION, APP, 0, [(PROGRAM, i, {0: code[i], 1: random.randbytes(5000)}) for i in (0, 1)])
        self.assertEqual(run("pack", folder, out).returncode, 0)
        without, hashes = out.read_bytes(), run("hash", out).stdout
        programs = {next(k for k, v in g.contents.items() if v[0] == code[i]): infos[i] for i in (0, 1)}
        for content, info in programs.items():
            (folder / content / "codeinfo.bin").write_bytes(info)
        self.assertEqual(run("pack", folder, out).stderr.count("nsdtool"), 0)
        good = out.read_bytes()
        entries = read_pfs0(good)
        self.assertEqual(list(entries), g.order + [c + ".codeinfo" for c in sorted(programs)])
        self.assertEqual({k: v for k, v in entries.items() if k not in g.order}, {c + ".codeinfo": i for c, i in programs.items()})
        # The rest of the file, and the dump hashes, are the ones it has without them.
        self.assertEqual({k: v for k, v in entries.items() if k in g.order}, read_pfs0(without))
        self.assertEqual(run("hash", out).stdout, hashes)
        self.assertEqual(run("verify", out).returncode, 0)
        self.assertEqual(run("info", out).stdout.count("code info"), 2)
        self.assertEqual(run("extract", out, self.dir / "signed.out").returncode, 0)
        run("pack", self.dir / "signed.out", self.dir / "signed.again")
        self.assertEqual((self.dir / "signed.again").read_bytes(), good)

        # Adding them to the file without them gives the same one.
        late, signatures = self.dir / "late.nsd", self.dir / "signatures.bin"
        late.write_bytes(without)
        lines = [bytes.fromhex(c) + i for c, i in programs.items()]
        signatures.write_bytes(b"NSDSIGS1" + b"".join([bytes(16) + infos[0]] + lines))
        for _ in range(2):  # the second time they are there already
            self.assertEqual(run("legacy", "add-sig", signatures, late).returncode, 0)
            self.assertEqual(late.read_bytes(), good)
        for order in lines, lines[::-1]:  # one after the other, in either order
            late.write_bytes(without)
            signatures.write_bytes(b"NSDSIGS1" + order[0])
            self.assertEqual(run("legacy", "add-sig", signatures, late).returncode, 1)
            self.assertEqual(run("verify", late).returncode, 0)
            signatures.write_bytes(b"NSDSIGS1" + order[1])
            self.assertEqual(run("legacy", "add-sig", signatures, late).returncode, 0)
            self.assertEqual(late.read_bytes(), good)
        late.write_bytes(without)
        swapped = [lines[0][:16] + lines[1][16:], lines[1][:16] + lines[0][16:]]
        for content in (b"", bytes(16) + infos[0], b"".join(swapped)):
            signatures.write_bytes(b"NSDSIGS1" + content)
            self.assertEqual(run("legacy", "add-sig", signatures, late).returncode, 1)
            self.assertEqual(late.read_bytes(), without)
        for content in (b"", b"NSDSIGS1x", b"other"):
            signatures.write_bytes(content)
            self.assertIn("isn't a signature file", run("legacy", "add-sig", signatures, late).stderr)
        self.assertEqual(list(self.dir.glob("*.partial")), [])

        bad = self.dir / "signed.bad"
        for info in infos:
            for at in (0, 0xFF, 0x17F, 0x180, 0x19F, 0x1A0, 0x1A3):
                data = bytearray(good)
                data[good.index(info) + at] ^= 1
                bad.write_bytes(data)
                self.assertEqual(run("verify", bad).returncode, 1, hex(at))
        a, b = (c.encode() for c in sorted(programs))
        control = g.order[0][:32].encode()
        for old, new in ((a, b), (a, b"0" * 32), (a, control)):  # twice, of nothing, and of a content without code
            bad.write_bytes(good.replace(old + b".codeinfo", new + b".codeinfo"))
            self.assertEqual(run("verify", bad).returncode, 1)
        first, second = programs
        (folder / first / "codeinfo.bin").write_bytes(programs[second])
        self.assertIn("isn't of its code", run("pack", folder, bad).stderr)

    def test_program_needs_its_code(self):
        with tempfile.TemporaryDirectory() as t:
            Game(t).record(APPLICATION, APP, 0, [(PROGRAM, 0, {1: random.randbytes(5000)})])
            self.assertIn("has no code", run("pack", t, self.dir / "codeless.nsd").stderr)

    def test_damage(self):
        good = self.nsd.read_bytes()
        bad = self.dir / "bad.nsd"
        tables = [m.start() for m in re.finditer(b"NCDSECTN", good)]
        for at in random.sample(range(len(good)), 150) + list(range(0, 0x400, 7)):
            data = bytearray(good)
            data[at] ^= 0x41
            bad.write_bytes(data)
            r = run("verify", bad)
            self.assertIn(r.returncode, (0, 1), f"byte {at:#x}")  # it never crashes
            if r.returncode == 0:
                # Nothing vouches for the reserved fields.
                quiet = at < tables[0] - 0x4000 or any(t <= at < t + 0x40 + 0x40 * 3 for t in tables)
                self.assertTrue(quiet, f"byte {at:#x} changed unnoticed")


    def test_store_and_min_savings(self):
        base_hashes = run("hash", self.nsd).stdout
        store_nsd = self.dir / "store.nsd"
        r = run("pack", self.dir / "loose", store_nsd, "--store", "-b", 16)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(run("verify", store_nsd).returncode, 0)
        self.assertEqual(run("hash", store_nsd).stdout, base_hashes)
        # Every block in a --store NSD must be stored uncompressed (stored == want).
        for name, ncd in read_pfs0(store_nsd.read_bytes()).items():
            if not name.endswith(".ncd"):
                continue
            count = struct.unpack_from("<Q", ncd, 0x4008)[0]
            at = 0x4040 + 64 * count
            magic, ver, kind, _, exp, blocks, size = struct.unpack_from("<8sBBBBIQ", ncd, at)
            self.assertEqual((magic, ver, kind, exp), (b"NCZBLOCK", 2, 1, 16))
            sizes = struct.unpack_from(f"<{blocks}I", ncd, at + 24)
            for i, stored in enumerate(sizes):
                self.assertEqual(stored, min(1 << exp, size - (i << exp)))

        ms_nsd = self.dir / "min_savings.nsd"
        r = run("pack", self.dir / "loose", ms_nsd, "--min-savings", 8, "-b", 16)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(run("verify", ms_nsd).returncode, 0)
        self.assertEqual(run("hash", ms_nsd).stdout, base_hashes)
        self.assertLess(ms_nsd.stat().st_size, store_nsd.stat().st_size)

    def test_preset_switch2_and_manifest(self):
        sw2 = self.dir / "sw2.nsd"
        r = run("pack", self.dir / "loose", sw2, "--preset", "switch2")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(run("verify", sw2).returncode, 0)
        self.assertEqual(run("hash", sw2).stdout, run("hash", self.nsd).stdout)
        entries = read_pfs0(sw2.read_bytes())
        self.assertIn("nsd.manifest", entries)
        man = entries["nsd.manifest"]
        magic, ver, rec_cnt, ptid, pver, sysres, plat, flags, r0, r1 = struct.unpack_from("<8sIIQIIBBHI", man, 0)
        self.assertEqual((magic, ver, r0, r1), (b"NSDMAN01", 1, 0, 0))
        self.assertEqual(rec_cnt, 4)
        self.assertEqual(ptid, APP)
        self.assertEqual(pver, 65536)
        self.assertEqual(len(man), 0x28 + 0x20 * rec_cnt)
        self.assertIn("manifest", run("info", sw2).stdout)

    def test_chash_and_corruption(self):
        ch_nsd = self.dir / "chash.nsd"
        r = run("pack", self.dir / "loose", ch_nsd, "--chash", "-b", 16)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(run("verify", ch_nsd).returncode, 0)
        entries = read_pfs0(ch_nsd.read_bytes())
        chashes = [k for k in entries if k.endswith(".chash")]
        self.assertGreaterEqual(len(chashes), 1)
        for name in chashes:
            buf = entries[name]
            magic, ver, sec_idx, chunk_sz, chunk_cnt, sec_sz, root = struct.unpack_from("<8sIIIIQ32s", buf, 0)
            self.assertEqual((magic, ver, chunk_sz), (b"NCZCHASH", 1, 0x100000))
            self.assertEqual(len(buf), 0x40 + 32 * chunk_cnt)
            self.assertEqual(hashlib.sha256(buf[0x40:]).digest(), root)
        # Corrupting a byte inside a chash digest must be caught by verify.
        raw = bytearray(ch_nsd.read_bytes())
        pos = raw.index(b"NCZCHASH")
        raw[pos + 0x40] ^= 0x01
        bad = self.dir / "chash_bad.nsd"
        bad.write_bytes(raw)
        self.assertEqual(run("verify", bad).returncode, 1)

    def test_v3_lz4_and_hybrid(self):
        base_hashes = run("hash", self.nsd).stdout
        for codec, want_type in (("lz4", 2), ("hybrid", 3)):
            out = self.dir / f"v3_{codec}.nsd"
            r = run("pack", self.dir / "loose", out, "--codec", codec, "-b", 16, "--min-savings", 5)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertEqual(run("verify", out).returncode, 0)
            self.assertEqual(run("hash", out).stdout, base_hashes)
            # Confirm NCZBLOCK v3 header and at least one sparse ZERO block (from the 300 KiB zeros in base).
            saw_zero = False
            for name, ncd in read_pfs0(out.read_bytes()).items():
                if not name.endswith(".ncd"):
                    continue
                count = struct.unpack_from("<Q", ncd, 0x4008)[0]
                at = 0x4040 + 64 * count
                magic, ver, kind, _, exp, blocks, _ = struct.unpack_from("<8sBBBBIQ", ncd, at)
                self.assertEqual((magic, ver, kind, exp), (b"NCZBLOCK", 3, want_type, 16))
                sizes = struct.unpack_from(f"<{blocks}I", ncd, at + 24)
                if any((w >> 30) == 2 and (w & 0x3FFFFFFF) == 0 for w in sizes):
                    saw_zero = True
            self.assertTrue(saw_zero, f"{codec} should emit sparse ZERO blocks")
            # Extract and compare every file byte-for-byte with loose.
            ext = self.dir / f"ext_{codec}"
            self.assertEqual(run("extract", out, ext).returncode, 0)
            a = {p.relative_to(ext): p for p in ext.rglob("*") if p.is_file()}
            b = {p.relative_to(self.dir / "loose"): p for p in (self.dir / "loose").rglob("*") if p.is_file()}
            self.assertEqual(set(a), set(b))
            self.assertTrue(all(filecmp.cmp(a[k], b[k], False) for k in a))

    def test_file_order(self):
        # Build a valid minimal RomFS with 3 files, then repack with --file-order putting /z_boot.bin first.
        def build_romfs(files_dict):
            # Sorted paths -> valid Switch RomFS header + tables
            names = sorted(files_dict)
            data = bytearray(0x200)
            meta = []
            for nm in names:
                while len(data) % 16:
                    data.append(0)
                off = len(data) - 0x200
                data += files_dict[nm]
                meta.append((nm, off, len(files_dict[nm])))
            while len(data) % 8:
                data.append(0)
            dir_hash_off = len(data)
            dir_hash = struct.pack("<3I", 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF)
            dir_tbl_off = dir_hash_off + len(dir_hash)
            # Root dir entry (parent=0, sibling=NONE, child_dir=NONE, child_file=0, hash_sib=NONE, name_len=0)
            dir_tbl = struct.pack("<6I", 0, 0xFFFFFFFF, 0xFFFFFFFF, 0, 0xFFFFFFFF, 0)
            file_hash_off = dir_tbl_off + len(dir_tbl)
            file_hash = struct.pack("<3I", 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF)
            file_tbl_off = file_hash_off + len(file_hash)
            file_tbl = bytearray()
            offs = []
            for nm, _, _ in meta:
                offs.append(len(file_tbl))
                nb = nm.encode()
                pad = (-len(nb)) % 4
                file_tbl += bytes(0x20) + nb + bytes(pad)
            for i, (nm, foff, fsz) in enumerate(meta):
                sib = offs[i + 1] if i + 1 < len(meta) else 0xFFFFFFFF
                struct.pack_into("<IIQQII", file_tbl, offs[i], 0, sib, foff, fsz, 0xFFFFFFFF, len(nm))
            hdr = struct.pack("<10Q", 0x50, dir_hash_off, len(dir_hash), dir_tbl_off, len(dir_tbl),
                              file_hash_off, len(file_hash), file_tbl_off, len(file_tbl), 0x200)
            data[:0x50] = hdr
            return bytes(data) + dir_hash + dir_tbl + file_hash + bytes(file_tbl)

        fmap = {"a_later.bin": b"A" * 4096, "m_mid.bin": b"M" * 4096, "z_boot.bin": b"Z" * 4096}
        romfs = build_romfs(fmap)
        folder = self.dir / "order_game"
        g = Game(folder)
        g.record(APPLICATION, APP, 0, [(PROGRAM, 0, {0: pfs0({"main": b"code"}), 1: romfs})])
        order_file = self.dir / "boot.order"
        order_file.write_text("/z_boot.bin\n/m_mid.bin\n")
        out = self.dir / "ordered.nsd"
        r = run("pack", folder, out, "--file-order", order_file, "--store")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(run("verify", out).returncode, 0)
        ext = self.dir / "ordered_ext"
        self.assertEqual(run("extract", out, ext).returncode, 0)
        romfs_out = next(ext.rglob("1.romfs")).read_bytes()
        # Offset 0x200 must now start with z_boot.bin ('Z'), followed by m_mid.bin ('M'), then a_later.bin ('A')!
        self.assertEqual(romfs_out[0x200:0x200 + 4096], b"Z" * 4096)
        self.assertEqual(romfs_out[0x200 + 4096:0x200 + 8192], b"M" * 4096)
        self.assertEqual(romfs_out[0x200 + 8192:0x200 + 12288], b"A" * 4096)


if __name__ == "__main__":
    unittest.main()

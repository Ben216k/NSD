# SPDX-License-Identifier: MIT
"""Reads the user's own Switch dumps, .nsp and .xci, with their own keys: containers, NCAs, updates laid over their base,
and what's in them. Everything read out of an NCA is checked against the hashes its header vouches for, block by block, so a
wrong key, a damaged dump or a badly applied update is an error, never bad files.

Keys are only ever used: nothing prints them, and errors name a key and never show it. AES is macOS's own (CommonCrypto).
"""
import ctypes
import hashlib
import os
import struct
import threading
from bisect import bisect_right
from pathlib import Path

MEDIA = 0x200
PROGRAM, META, CONTROL, MANUAL, DATA, PUBLIC_DATA = range(6)  # an NCA's content type
CONTENT = ["meta", "program", "data", "control", "manual", "legal", "delta"]  # a content record's
APPLICATION, PATCH, ADD_ON = 0x80, 0x81, 0x82  # a content record's own type


class Damaged(SystemExit):
    def __init__(self, why):
        super().__init__(why)


# AES

_cc = ctypes.CDLL("/usr/lib/libSystem.dylib")
_cc.CCCryptorCreateWithMode.argtypes = [ctypes.c_uint32] * 4 + [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_size_t, ctypes.c_char_p,
                                                             ctypes.c_size_t, ctypes.c_int, ctypes.c_uint32, ctypes.c_void_p]
_cc.CCCryptorUpdate.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p]
_cc.CCCryptorRelease.argtypes = [ctypes.c_void_p]
ENCRYPT, DECRYPT, ECB, CTR = 0, 1, 1, 4


def _aes(op, mode, key, data, iv=None):
    ref, moved = ctypes.c_void_p(), ctypes.c_size_t()
    # AES (0), no padding (0); a big-endian counter (2) for CTR
    if _cc.CCCryptorCreateWithMode(op, mode, 0, 0, iv, key, len(key), None, 0, 0, 2 if mode == CTR else 0, ctypes.byref(ref)):
        raise Damaged("macOS's AES refused to start")
    try:
        out = ctypes.create_string_buffer(len(data))
        if _cc.CCCryptorUpdate(ref, data, len(data), out, len(data), ctypes.byref(moved)) or moved.value != len(data):
            raise Damaged("macOS's AES failed")
        return out.raw
    finally:
        _cc.CCCryptorRelease(ref)


def ecb(key, data):
    return _aes(DECRYPT, ECB, key, data)


def ctr(key, upper, offset, data):
    """Decrypts data from offset, a multiple of 16, with the counter's upper half and offset / 16 as its lower."""
    return _aes(ENCRYPT, CTR, key, data, upper + struct.pack(">Q", offset >> 4))


def xts_header(key, data, op=DECRYPT):
    """An NCA's header: AES-XTS over 0x200-byte sectors, numbered big-endian, as Nintendo does."""
    out = bytearray()
    for sector in range(len(data) // MEDIA):
        tweak = int.from_bytes(_aes(ENCRYPT, ECB, key[16:], sector.to_bytes(16, "big")), "little")
        tweaks = bytearray()
        for _ in range(MEDIA // 16):
            tweaks += tweak.to_bytes(16, "little")
            tweak = (tweak << 1) ^ (0x87 if tweak >> 127 else 0)
            tweak &= (1 << 128) - 1
        mask = int.from_bytes(tweaks, "big")
        block = int.from_bytes(data[sector * MEDIA:(sector + 1) * MEDIA], "big") ^ mask
        plain = _aes(op, ECB, key[:16], block.to_bytes(MEDIA, "big"))
        out += (int.from_bytes(plain, "big") ^ mask).to_bytes(MEDIA, "big")
    return bytes(out)


class Keys:
    def __init__(self, folder):
        self._keys, self._titles = {}, {}
        for name, into in (("prod.keys", self._keys), ("title.keys", self._titles)):
            path = Path(folder) / name
            if not path.is_file():
                if into is self._keys:
                    raise Damaged(f"there's no prod.keys in {folder}")
                continue
            for line in path.read_text(errors="replace").splitlines():
                k, sep, v = line.partition("=")
                if sep and not k.lstrip().startswith((";", "#")):
                    try:
                        into[k.strip().lower()] = bytes.fromhex(v.strip())
                    except ValueError:
                        pass  # named if it's ever needed, and never shown

    def __repr__(self):
        return "<Keys>"

    def get(self, name, size=16):
        key = self._keys.get(name)
        if key is None or len(key) != size:
            raise Damaged(f"prod.keys has no usable {name}")
        return key

    def title(self, rights, tickets, revision):
        """A title key, from the ticket that came with the dump, or else from title.keys."""
        wrapped = tickets.get(rights) or self._titles.get(rights.hex())
        if wrapped is None or len(wrapped) != 16:
            raise Damaged(f"there's no usable title key for {rights.hex()}: no common ticket with it, and none in title.keys")
        return ecb(self.get(f"titlekek_{revision:02x}"), wrapped)


def ticket(data):
    """(rights ID, wrapped title key) from a common ticket, or None. A personalized one's key is locked to its console."""
    sizes = {0x10000: 0x240, 0x10001: 0x140, 0x10002: 0x80, 0x10003: 0x240, 0x10004: 0x140, 0x10005: 0x80}
    at = sizes.get(struct.unpack_from("<I", data)[0]) if len(data) >= 4 else None
    if at is None or len(data) < at + 0x170 or data[at + 0x141]:
        return None
    return data[at + 0x160:at + 0x170], data[at + 0x40:at + 0x50]


# Storage: anything with a size and read(offset, size)

class Disk:
    def __init__(self, path):
        self.path = Path(path)
        self.fd = os.open(path, os.O_RDONLY)
        self.size = os.fstat(self.fd).st_size

    def read(self, offset, size):
        data = os.pread(self.fd, size, offset) if 0 <= offset and offset + size <= self.size else b""
        if len(data) != size:
            raise Damaged(f"{self.path.name} ends early")
        return data


class Bytes:
    def __init__(self, data):
        self.data, self.size = data, len(data)

    def read(self, offset, size):
        return self.data[offset:offset + size]


class Slice:
    def __init__(self, under, start, size):
        if start < 0 or size < 0 or start + size > under.size:
            raise Damaged("something in this dump is outside what holds it")
        self.under, self.start, self.size = under, start, size

    def read(self, offset, size):
        if offset < 0 or size < 0 or offset + size > self.size:
            raise Damaged("something in this dump is outside what holds it")
        return self.under.read(self.start + offset, size)


class Ctr:
    """An NCA's section, decrypted. Its counter runs from the NCA's start, not its own."""
    def __init__(self, raw, key, upper, base):
        self.raw, self.key, self.upper, self.base, self.size = raw, key, upper, base, raw.size

    def read(self, offset, size, upper=None):
        start = offset & ~15
        end = min((offset + size + 15) & ~15, self.size)
        data = ctr(self.key, upper or self.upper, self.base + start, self.raw.read(start, end - start)) if size else b""
        return data[offset - start:offset - start + size]


class Tree:
    """A bucket tree's entries: sorted, as (offset, ...), up to its end."""
    def __init__(self, storage, offset, size, header, entry, what):
        magic, version, count, _ = struct.unpack_from("<4sIII", header)
        if magic != b"BKTR" or version > 1 or not count:
            raise Damaged(f"its {what} table isn't one")
        data = storage.read(offset, size)
        _, n_sets, self.end = struct.unpack_from("<IIQ", data)
        self.entries = []
        for i in range(n_sets):
            at = 0x4000 * (i + 1)
            if at + 16 > len(data):
                raise Damaged(f"its {what} table is cut short")
            _, n, _ = struct.unpack_from("<IIQ", data, at)
            if 16 + n * entry.size > 0x4000 or at + 16 + n * entry.size > len(data):
                raise Damaged(f"its {what} table is cut short")
            self.entries += [entry.unpack_from(data, at + 16 + k * entry.size) for k in range(n)]
        self.starts = [e[0] for e in self.entries]
        if len(self.entries) != count or self.starts != sorted(set(self.starts)) or self.starts[0] != 0 \
                or self.starts[-1] >= self.end:
            raise Damaged(f"its {what} table doesn't make sense")

    def runs(self, offset, size):
        """(entry, where in it, how much), over a range."""
        if offset < 0 or size < 0 or offset + size > self.end:
            raise Damaged("a read is past the end of its table")
        i = bisect_right(self.starts, offset) - 1
        while size:
            end = self.starts[i + 1] if i + 1 < len(self.starts) else self.end
            n = min(size, end - offset)
            yield self.entries[i], offset - self.starts[i], n
            offset, size, i = offset + n, size - n, i + 1


class Patched:
    """An update's RomFS section: runs of its own data, each with its own counter, among runs of the base's section."""
    def __init__(self, section, secure, info, base):
        at, n, at2, n2 = *struct.unpack_from("<QQ", info), *struct.unpack_from("<QQ", info, 0x20)
        self.section, self.secure, self.base, self.data_end = section, secure, base, min(at, at2)
        self.runs_ = Tree(section, at, n, info[0x10:0x20], struct.Struct("<QQI"), "relocation")
        self.counters = Tree(section, at2, n2, info[0x30:0x40], struct.Struct("<QII"), "counter")
        self.size = self.runs_.end

    def read(self, offset, size):
        out = []
        for (_, physical, own), into, n in self.runs_.runs(offset, size):
            at = physical + into
            if not own:
                out.append(self.base.read(at, n))
                continue
            for (_, _, generation), _, k in self.counters.runs(at, n):
                out.append(self.section.read(at, k, self.secure + struct.pack(">I", generation)))
                at += k
        return b"".join(out)


class Checked:
    """A layer whose blocks are each checked against the layer above's hashes before any of it is given out."""
    def __init__(self, under, hashes, block, pad, what):
        self.under, self.hashes, self.block, self.pad, self.what, self.size = under, hashes, block, pad, what, under.size
        if len(hashes) < -(-self.size // block) * 32:
            raise Damaged(f"{what} has too few hashes")
        self.last = threading.local()  # small files share blocks, so each thread keeps its last one

    def read(self, offset, size):
        if offset < 0 or size < 0 or offset + size > self.size:
            raise Damaged(f"a read is outside {self.what}")
        if not size:
            return b""
        first, last = offset // self.block, (offset + size - 1) // self.block
        if first == last and getattr(self.last, "n", None) == first:
            data = self.last.data
        else:
            start = first * self.block
            data = self.under.read(start, min((last + 1) * self.block, self.size) - start)
            view = memoryview(data)
            for k in range(last - first + 1):
                piece = view[k * self.block:(k + 1) * self.block]
                if self.pad and len(piece) < self.block:
                    piece = bytes(piece).ljust(self.block, b"\0")
                if hashlib.sha256(piece).digest() != self.hashes[(first + k) * 32:(first + k + 1) * 32]:
                    raise Damaged(f"{self.what} doesn't match its hashes: a wrong key, a damaged dump, or the wrong base")
            self.last.n, self.last.data = last, bytes(view[(last - first) * self.block:])
            if first == last:
                data = self.last.data
        return data[offset - first * self.block:offset - first * self.block + size]


# Containers and file systems

def safe(name):
    if name in ("", ".", "..") or "/" in name or "\0" in name:
        raise Damaged(f"there's an unsafe name, {name!r}")
    return name


def partition(storage, magic=b"PFS0"):
    """{name: storage} for a PFS0 or HFS0."""
    entry = {b"PFS0": 0x18, b"HFS0": 0x40}[magic]
    got, count, strings, _ = struct.unpack("<4sIII", storage.read(0, 16))
    if got != magic:
        raise Damaged(f"there's no {magic.decode()} where one should be")
    table = storage.read(16, count * entry + strings)
    names, data, out = table[count * entry:], 16 + len(table), {}
    for i in range(count):
        offset, size, name = struct.unpack_from("<QQI", table, i * entry)
        name = safe(names[name:].split(b"\0", 1)[0].decode("utf-8"))
        if name in out:
            raise Damaged(f"there are two files named {name}")
        out[name] = Slice(storage, data + offset, size)
    return out


def romfs(storage):
    """{path: storage} for a RomFS."""
    size, _, _, dirs_at, dirs_n, _, _, files_at, files_n, data = struct.unpack("<10Q", storage.read(0, 0x50))
    if size != 0x50:
        raise Damaged("there's no RomFS where one should be")
    dirs, files = storage.read(dirs_at, dirs_n), storage.read(files_at, files_n)
    out, seen, none = {}, set(), 0xFFFFFFFF
    stack = [(0, "")]
    while stack:
        at, path = stack.pop()
        if at in seen:
            raise Damaged("the RomFS's folders loop")
        seen.add(at)
        _, _, child, file, _, _ = struct.unpack_from("<6I", dirs, at)
        while file != none:
            if (file, "file") in seen:
                raise Damaged("the RomFS's files loop")
            seen.add((file, "file"))
            _, sibling, offset, length, _, n = struct.unpack_from("<IIQQII", files, file)
            name = path + safe(files[file + 0x20:file + 0x20 + n].decode("utf-8"))
            if name in out:
                raise Damaged(f"the RomFS has two files at {name}")
            out[name] = Slice(storage, data + offset, length)
            file = sibling
        while child != none:
            if (child, "sibling") in seen:
                raise Damaged("the RomFS's folders loop")
            seen.add((child, "sibling"))
            _, sibling, _, _, _, n = struct.unpack_from("<6I", dirs, child)
            stack.append((child, path + safe(dirs[child + 0x18:child + 0x18 + n].decode("utf-8")) + "/"))
            child = sibling
    return out


class Nca:
    def __init__(self, name, storage, keys, tickets):
        self.name, self.storage, self.keys, self.tickets = name, storage, keys, tickets
        self.header = h = xts_header(keys.get("header_key", 32), storage.read(0, 0xC00))
        if h[0x200:0x204] != b"NCA3":
            raise Damaged(f"{name} isn't an NCA3, or header_key is wrong")
        self.type, old, self.kaek, self.size, self.program = struct.unpack_from("<xBBBQQ", h, 0x204)
        self.sdk = ".".join(str(b) for b in h[0x21F:0x21B:-1][:3])
        self.revision = max(max(old, h[0x220]) - 1, 0)
        self.rights = h[0x230:0x240]
        self.cartridge = bool(h[0x204])
        if self.size != storage.size:
            raise Damaged(f"{name} should be {self.size} bytes and is {storage.size}")
        self.sections = {}
        for i in range(4):
            start, end = struct.unpack_from("<II", h, 0x240 + 16 * i)
            if end <= start:
                continue
            fs = h[0x400 + MEDIA * i:0x600 + MEDIA * i]
            if hashlib.sha256(fs).digest() != h[0x280 + 32 * i:0x2A0 + 32 * i]:
                raise Damaged(f"{name}'s section {i} header doesn't match its hash")
            self.sections[i] = (start * MEDIA, (end - start) * MEDIA, fs)

    def traits(self, i):
        """A section's (is RomFS, hash type, encryption, is a patch, is sparse, is compressed)."""
        _, _, fs = self.sections[i]
        patch, sparse, packed = (struct.unpack_from("<Q", fs, at)[0] for at in (0x108, 0x150, 0x180))
        return fs[2] == 0, fs[3], fs[4], bool(patch), bool(sparse), bool(packed)

    def key(self):
        if any(self.rights):
            return self.keys.title(self.rights, self.tickets, self.revision)
        area = {0: "application", 1: "ocean", 2: "system"}.get(self.kaek)
        return ecb(self.keys.get(f"key_area_key_{area}_{self.revision:02x}"), self.header[0x300:0x340])[0x20:0x30]

    def plain(self, i):
        """A section decrypted, before any update is applied or hash checked."""
        start, size, fs = self.sections[i]
        raw, encryption = Slice(self.storage, start, size), fs[4]
        if encryption == 1:
            return raw
        if encryption not in (3, 4):
            raise Damaged(f"{self.name}'s section {i} is encrypted in a way this doesn't read ({encryption})")
        return Ctr(raw, self.key(), fs[0x140:0x148][::-1], start)

    def open(self, i, base=None):
        """A section's data layer, checked. An update's RomFS needs its base's program NCA."""
        _, _, fs = self.sections[i]
        what = f"{self.name}'s section {i}"
        is_romfs, hashes, encryption, patch, sparse, packed = self.traits(i)
        if sparse or packed:
            raise Damaged(f"{what} is {'sparse' if sparse else 'compressed'}, which this doesn't read")
        under = self.plain(i)
        if patch != (encryption == 4):
            raise Damaged(f"{what} is half a patch")
        if patch:
            if base is None:
                raise Damaged(f"{what} is an update's, and needs its base")
            bases = [k for k in base.sections if base.traits(k)[0]]
            if len(bases) != 1 or any(base.traits(bases[0])[3:]):
                raise Damaged(f"{base.name} hasn't a RomFS an update can be laid over")
            under = Patched(under, fs[0x140:0x148][::-1][:4], fs[0x100:0x140], base.plain(bases[0]))
        if hashes == 2:
            block, layers = struct.unpack_from("<II", fs, 0x28)
            if layers != 2 or not block:
                raise Damaged(f"{what}'s hashes are laid out in a way this doesn't read")
            at, n, data_at, data_n = struct.unpack_from("<4Q", fs, 0x30)
            table = under.read(at, n)
            if hashlib.sha256(table).digest() != fs[8:0x28]:
                raise Damaged(f"{what} doesn't match its hashes: a wrong key, or a damaged dump")
            return Checked(Slice(under, data_at, data_n), table, block, False, what)
        if hashes == 3:
            magic, _, master, levels = struct.unpack_from("<4sIII", fs, 8)
            if magic != b"IVFC" or levels != 7 or master != 32:
                raise Damaged(f"{what}'s hashes are laid out in a way this doesn't read")
            above = fs[0xC8:0xE8]
            for level in range(6):
                at, n, log = struct.unpack_from("<QQI", fs, 0x18 + 0x18 * level)
                if not 9 <= log <= 24:
                    raise Damaged(f"{what}'s hashes are laid out in a way this doesn't read")
                layer = Checked(Slice(under, at, n), above, 1 << log, True, what)
                if level < 5:
                    above = layer.read(0, n)
            return layer
        raise Damaged(f"{what} has no hashes this can check ({hashes})")

    def check(self, want, title):
        """Its whole-file SHA-256 against its content record's, and its name, which is how that hash starts. Returns whether
        it matches only with its title key's place put back, which shows a tool changed that and nothing else."""
        rekeyed = False
        if self.digest() != want:
            rekeyed = not any(self.rights) and self.digest(self.with_rights(title)) == want
            if not rekeyed:
                raise Damaged(f"{self.name} doesn't match its content record's hash")
        self.check_name(want)
        return rekeyed

    def code_info(self, start):
        """What the console checks the code of a Switch program with, from the first 0xC00 bytes of its original NCA."""
        h = xts_header(self.keys.get("header_key", 32), start[:0xC00])
        return h[0x100:0x200] + bytes(0x80) + hashlib.sha256(h[0x200:0x400]).digest() + b"\1\0\0\0"

    def with_rights(self, title):
        """Its first 0xC00 bytes with a title key's rights ID, and no keys of its own, put back, as they were before a tool
        moved its title key into it: all that changes. Only right if the whole NCA then matches its record."""
        h = bytearray(self.header)
        h[0x230:0x240] = struct.pack(">QQ", title, max(h[0x206], h[0x220]))
        h[0x300:0x340] = bytes(0x40)
        return xts_header(self.keys.get("header_key", 32), bytes(h), ENCRYPT)

    def check_name(self, digest=None):
        if (digest or self.digest())[:16].hex() != self.name.split(".")[0]:
            raise Damaged(f"{self.name}'s name isn't from its own hash")

    def digest(self, start=b""):
        """Its SHA-256, or what it would be if it began with other bytes."""
        h, at = hashlib.sha256(start), len(start)
        while at < self.storage.size:
            data = self.storage.read(at, min(8 << 20, self.storage.size - at))
            h.update(data)
            at += len(data)
        return h.digest()


class Title:
    """One content record and its NCAs: a base, an update or an add-on."""
    def __init__(self, name, data, files, keys, tickets):
        self.record_name, self.record = name, data
        self.id, self.version, self.type, _, extended, count, _ = struct.unpack_from("<QIBBHHH", data)
        # An update's and an add-on's records begin their own part with the game's ID.
        self.application = struct.unpack_from("<Q", data, 0x20)[0] if extended >= 8 else None
        self.ncas, self.missing = [], []  # (kind, ID offset, hash, Nca), and what the record lists and the dump doesn't have
        for i in range(count):
            at = 0x20 + extended + 0x38 * i
            sha, content, size, kind, offset = struct.unpack_from("<32s16s6sBB", data, at)
            size = int.from_bytes(size[:5], "little")
            kind = CONTENT[kind] if kind < len(CONTENT) else str(kind)
            found = files.get(content.hex() + ".nca")
            if found is None:
                self.missing.append((kind, offset, content.hex(), size))
                continue
            if found.size != size:
                raise Damaged(f"{content.hex()}.nca should be {size} bytes and is {found.size}")
            self.ncas.append((kind, offset, sha, Nca(content.hex() + ".nca", found, keys, tickets)))

    def __str__(self):
        kind = {APPLICATION: "base", PATCH: "update", ADD_ON: "add-on"}.get(self.type, f"type {self.type:#x}")
        return f"{kind} {self.id:016x} v{self.version}"

    def find(self, kind):
        return [n for k, _, _, n in self.ncas if k == kind]

    def no_title_key(self):
        """Whether a downloaded update or add-on uses no title key, as when a tool has moved it into its NCAs."""
        return self.type in (PATCH, ADD_ON) and any(not n.cartridge and not any(n.rights) for k, _, _, n in self.ncas
                                                    if k in ("program", "data"))


class Dump:
    """An .nsp or .xci: its titles, whichever kinds and however many it holds."""
    def __init__(self, path, keys, tickets):
        disk = Disk(path)
        self.path = disk.path
        if disk.read(0, 4) == b"PFS0":
            self.files = partition(disk)
        else:
            for start in (0, 0x1000):  # some dumps keep the card's key area before its header
                if disk.read(start + 0x100, 4) == b"HEAD":
                    root = start + struct.unpack("<Q", disk.read(start + 0x130, 8))[0]
                    break
            else:
                raise Damaged(f"{self.path.name} isn't an NSP or an XCI")
            parts = partition(Slice(disk, root, disk.size - root), b"HFS0")
            if "secure" not in parts:
                raise Damaged(f"{self.path.name} has no secure partition")
            self.files = partition(parts["secure"], b"HFS0")
        for name, f in self.files.items():
            if name.endswith(".tik"):
                got = ticket(f.read(0, min(f.size, 0x1000)))
                if got:
                    tickets[got[0]] = got[1]
        self.titles, self.metas = [], []
        listed = set()
        for name, f in self.files.items():
            if name.endswith(".cnmt.nca"):
                meta = Nca(name, f, keys, tickets)
                self.metas.append(meta)
                for record, data in partition(meta.open(0)).items():
                    if record.endswith(".cnmt"):
                        t = Title(record, data.read(0, data.size), self.files, keys, tickets)
                        self.titles.append(t)
                        listed |= {n.name for *_, n in t.ncas}
        self.unlisted = [n for n in self.files if n.endswith(".nca") and not n.endswith(".cnmt.nca") and n not in listed]

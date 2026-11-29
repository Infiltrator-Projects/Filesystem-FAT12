#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Canonical exchange and independently generated damaged FAT media."""
import hashlib
import pathlib
import re
import struct
import subprocess
import sys
import tempfile
from collections import Counter

module = pathlib.Path(sys.argv[1]).resolve()
width = int(sys.argv[2])
exe = pathlib.Path(sys.argv[3]).resolve()
mode = sys.argv[4]
size = 1474560 if width == 12 else 16777216

def run(*args):
    subprocess.run([str(x) for x in args], check=True)

def digest(path):
    return hashlib.sha256(path.read_bytes()).digest()

def fsck(path):
    before = digest(path)
    run("fsck.fat", "-n", path)
    assert before == digest(path), "read-only oracle modified media"

def format_image(path):
    with path.open("wb") as f:
        f.truncate(size)
    run("mkfs.fat", "-F", width, "-n", "FOREIGN", path)

def provider(action, path):
    run(exe, module, width, action, path)

def u16(data, at):
    return struct.unpack_from("<H", data, at)[0]

def u32(data, at):
    return struct.unpack_from("<I", data, at)[0]

class Image:
    """Independent minimal root and allocation reader, not provider code."""
    def __init__(self, data):
        self.data = data
        self.bps = u16(data, 11)
        self.unit = self.bps * data[13]
        self.fat = u16(data, 14) * self.bps
        self.fat_length = u16(data, 22) * self.bps
        self.root = self.fat + data[16] * self.fat_length
        self.entries = u16(data, 17)
        self.start = self.root + ((self.entries*32+self.bps-1)//self.bps)*self.bps

    def slots(self):
        return range(self.root, self.root + self.entries*32, 32)

    def entry(self, name):
        return next(at for at in self.slots() if self.data[at:at+11] == name)

    def cluster(self, at):
        return u16(self.data, at+26)

    def physical(self, cluster):
        assert cluster >= 2
        return self.start + (cluster-2)*self.unit

    def next(self, cluster):
        if width == 16:
            return u16(self.data, self.fat+cluster*2)
        value = u16(self.data, self.fat+cluster+cluster//2)
        return value >> 4 if cluster & 1 else value & 4095

    def regular_payloads(self):
        result = Counter()
        for at in self.slots():
            if self.data[at] == 0:
                break
            if self.data[at] == 0xe5 or self.data[at+11] & 0x18:
                continue
            remaining = u32(self.data, at+28)
            cluster = self.cluster(at)
            seen = set()
            content = bytearray()
            while remaining:
                assert cluster >= 2 and cluster not in seen
                seen.add(cluster)
                physical = self.physical(cluster)
                assert physical + self.unit <= len(self.data)
                length = min(remaining, self.unit)
                content.extend(self.data[physical:physical+length])
                remaining -= length
                if remaining:
                    cluster = self.next(cluster)
            result[hashlib.sha256(content).digest()] += 1
        return result

    def change(self, damage):
        data = self.data
        short = self.entry(b"SHORT   BIN")
        other = self.entry(b"OTHER   BIN")
        directory = self.entry(b"DIR        ")
        label = next(at for at in self.slots() if data[at+11] == 8)
        lfn = [at for at in self.slots() if data[at+11] == 15]
        assert len(lfn) >= 2
        if damage == "primary-header":
            data[self.fat] = 0
        elif damage == "directory-size":
            struct.pack_into("<I", data, directory+28, 123)
        elif damage == "lfn-reserved":
            data[lfn[0]+12] = 1
        elif damage == "lfn-start-cluster":
            struct.pack_into("<H", data, lfn[0]+26, 2)
        elif damage == "lfn-checksum":
            for at in lfn:
                data[at+13] ^= 0x80
        elif damage == "orphan-lfn":
            end = next(at for at in self.slots() if not data[at])
            data[end:end+32] = data[lfn[0]:lfn[0]+32]
        elif damage == "duplicate-short":
            data[other:other+11] = data[short:short+11]
        elif damage == "illegal-short":
            data[short] = ord("*")
        elif damage == "wrong-dot":
            struct.pack_into("<H", data, self.physical(self.cluster(directory))+26, 0)
        elif damage == "wrong-dotdot":
            struct.pack_into("<H", data, self.physical(self.cluster(directory))+32+26, self.cluster(directory))
        elif damage == "label-conflict":
            data[43:54] = b"CONFLICT   "
        elif damage == "missing-label":
            data[label] = 0xe5
        elif damage == "invalid-label":
            data[label] = ord("*")
        else:
            raise AssertionError(damage)

DIAGNOSTICS = {
    "primary-header": r"FATs differ|FAT.*(?:corrupt|invalid|media)",
    "directory-size": r"non-zero size",
    "lfn-reserved": r"Reserved field",
    "lfn-start-cluster": r"Start cluster field",
    "lfn-checksum": r"checksum.*(?:wrong|invalid)|wrong checksum",
    "orphan-lfn": r"orphaned|unfinished long file|long filename fragment",
    "duplicate-short": r"Duplicate directory entry",
    "illegal-short": r"Bad short file name",
    "wrong-dot": r"Invalid '\.' entry|Expected a valid '\.' entry",
    "wrong-dotdot": r"Invalid '\.\.' entry|Expected a valid '\.\.' entry",
    "label-conflict": r"label.*root directory.*label.*boot sector.*different",
    "missing-label": r"no volume label in root directory",
    "invalid-label": r"Volume label.*not valid",
}

with tempfile.TemporaryDirectory(prefix="fat-qualification-") as td:
    root = pathlib.Path(td)
    payload = bytes((i*73+(i>>3)*19+7*31)&255 for i in range(4099))
    source = root / "source.bin"
    source.write_bytes(payload)
    if mode == "exchange":
        for action in ("produce", "consume"):
            image = root / (action + ".img")
            if action == "consume":
                format_image(image)
                run("mcopy", "-i", image, source, "::/Foreign long name.bin")
            provider(action, image)
            fsck(image)
            output = root / (action + ".bin")
            run("mcopy", "-i", image, "::/Native long name.bin", output)
            assert output.read_bytes() == payload
    elif mode == "corruption":
        short_source = root / "short.bin"
        short_source.write_bytes(b"short file payload"*93)
        other_source = root / "other.bin"
        other_source.write_bytes(b"another file payload"*103)
        for damage, expected in DIAGNOSTICS.items():
            image = root / (damage + ".img")
            format_image(image)
            run("mmd", "-i", image, "::/DIR")
            run("mcopy", "-i", image, source, "::/Foreign long name.bin")
            run("mcopy", "-i", image, short_source, "::/SHORT.BIN")
            run("mcopy", "-i", image, other_source, "::/OTHER.BIN")
            data = bytearray(image.read_bytes())
            model = Image(data)
            original_payloads = model.regular_payloads()
            assert sum(original_payloads.values()) == 3
            model.change(damage)
            image.write_bytes(data)
            before = digest(image)
            result = subprocess.run(["fsck.fat", "-n", image], capture_output=True, text=True)
            diagnostics = result.stdout + result.stderr
            print(damage, diagnostics, flush=True)
            assert result.returncode in (0, 1)
            assert re.search(expected, diagnostics, re.IGNORECASE), diagnostics
            assert digest(image) == before, "oracle modified damaged image"
            provider("repair", image)
            fsck(image)
            assert Image(bytearray(image.read_bytes())).regular_payloads() == original_payloads, damage
            # Clean repair is idempotent with respect to namespace/allocation.
            provider("recheck", image)
            fsck(image)
            assert Image(bytearray(image.read_bytes())).regular_payloads() == original_payloads, damage
    else:
        raise SystemExit("unknown qualification mode")

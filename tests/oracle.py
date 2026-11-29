#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Independent on-media checks; dosfstools/mtools are never product dependencies."""
import pathlib
import struct
import subprocess
import sys
import tempfile
import hashlib

module = pathlib.Path(sys.argv[1]).resolve()
width = int(sys.argv[2])
exe = pathlib.Path(sys.argv[3]).resolve()
mode = sys.argv[4]
size = 1474560 if width == 12 else 16777216

def run(*args):
    subprocess.run([str(x) for x in args], check=True)

def fsck(path):
    old = hashlib.sha256(path.read_bytes()).digest()
    run("fsck.fat", "-n", path)
    assert old == hashlib.sha256(path.read_bytes()).digest(), "read-only oracle modified media"

def format_image(path):
    with path.open("wb") as f:
        f.truncate(size)
    run("mkfs.fat", "-F", width, "-n", "FOREIGN", path)

def provider(action, path):
    run(exe, module, width, action, path)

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
        for damage in ("primary-header", "directory-size", "lfn-reserved"):
            image = root / (damage + ".img")
            format_image(image)
            run("mmd", "-i", image, "::/DIR")
            run("mcopy", "-i", image, source, "::/Foreign long name.bin")
            data = bytearray(image.read_bytes())
            bps = struct.unpack_from("<H", data, 11)[0]
            reserved = struct.unpack_from("<H", data, 14)[0]
            copies = data[16]
            fatlen = struct.unpack_from("<H", data, 22)[0]
            root_at = (reserved + copies * fatlen) * bps
            roots = struct.unpack_from("<H", data, 17)[0]
            if damage == "primary-header":
                data[reserved*bps] = 0
            else:
                found = False
                for at in range(root_at, root_at+roots*32, 32):
                    if damage == "directory-size" and data[at:at+11] == b"DIR        ":
                        struct.pack_into("<I", data, at+28, 123)
                        found = True
                        break
                    if damage == "lfn-reserved" and data[at+11] == 0x0f:
                        data[at+12] = 1
                        found = True
                        break
                assert found, damage
            image.write_bytes(data)
            before = hashlib.sha256(data).digest()
            result = subprocess.run(["fsck.fat", "-n", image], capture_output=True, text=True)
            print(result.stdout, result.stderr)
            assert result.returncode in (0, 1)
            diagnostics = result.stdout + result.stderr
            expected = {"primary-header": ("FATs differ", "FAT"), "directory-size": ("non-zero size",), "lfn-reserved": ("Reserved field",)}
            assert any(s in diagnostics for s in expected[damage]), diagnostics
            assert hashlib.sha256(image.read_bytes()).digest() == before
            provider("repair", image)
            fsck(image)
            output = root / (damage + ".bin")
            run("mcopy", "-i", image, "::/Foreign long name.bin", output)
            assert output.read_bytes() == payload
    else:
        raise SystemExit("unknown qualification mode")

#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify release payloads and installed ownership from independent evidence."""
import argparse
import hashlib
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
WIDTH = int((ROOT / "standalone/WIDTH").read_text())
VERSION = (ROOT / "VERSION").read_text().strip()
NAME = f"Filesystem-FAT{WIDTH}"
PACKAGE = "infiltrator-" + NAME.lower()
MODULE = Path("System/Filesystems") / f"FAT{WIDTH}.so"
MANUAL = Path("System/Resources/Documentation") / (NAME + ".pdf")

def output(*cmd):
    return subprocess.check_output([str(x) for x in cmd], text=True).strip()

def run(*cmd):
    subprocess.run([str(x) for x in cmd], check=True)

def fields(path):
    text = output("dpkg-deb", "-f", path)
    return dict(line.split(": ", 1) for line in text.splitlines() if ": " in line and not line.startswith(" "))

def verify_payload(package, profile, work):
    metadata = fields(package)
    assert metadata["Package"] == PACKAGE
    assert metadata["Architecture"] == "amd64"
    assert metadata["Version"] == VERSION + ("+native1" if profile == "aggressive" else "")
    assert metadata["X-Infiltrator-Native-Profile"] == profile
    assert metadata["X-Infiltrator-Source-Revision"] == output("git", "-C", ROOT, "rev-parse", "HEAD")
    for key in ("Depends", "Pre-Depends", "Recommends", "Suggests", "Enhances"):
        assert "fuse" not in metadata.get(key, "").lower()
    extracted = work / "extracted"
    run("dpkg-deb", "-x", package, extracted)
    paths = {p.relative_to(extracted) for p in extracted.rglob("*") if p.is_symlink() or not p.is_dir()}
    assert paths == {MODULE, MANUAL}, paths
    module, manual = extracted / MODULE, extracted / MANUAL
    for path in (module, manual):
        assert path.is_file() and not path.is_symlink()
    assert manual.read_bytes().startswith(b"%PDF-")
    for key, path in (("Resource", module), ("PDF", manual)):
        assert metadata[f"X-Infiltrator-{key}-SHA256"] == hashlib.sha256(path.read_bytes()).hexdigest()
    dynamic = output("readelf", "-d", module)
    assert "(NEEDED)" not in dynamic
    exports = output("nm", "-D", "--defined-only", module).splitlines()
    assert [line.split()[-1] for line in exports] == ["infiltrator_filesystem_api_v2"]
    assert not output("nm", "-D", "--undefined-only", module)
    return extracted

def verify_upgrade(package, extracted, work):
    assert os.geteuid() == 0, "isolated dpkg root requires root"
    fixture = work / "prior"
    control = fixture / "DEBIAN/control"
    control.parent.mkdir(parents=True)
    control.write_text(f"Package: {PACKAGE}\nVersion: 0.0.0\nArchitecture: amd64\nMaintainer: Test <test@example.invalid>\nDescription: Synthetic obsolete package layout\n")
    old_manual = MANUAL.parent / NAME / f"FAT{WIDTH}.pdf"
    for path in (MODULE, old_manual):
        dest = fixture / path
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_bytes(b"obsolete")
    old_deb = work / "prior.deb"
    run("dpkg-deb", "--root-owner-group", "--build", fixture, old_deb)
    target = work / "system"
    target.mkdir()
    run("dpkg", "--root", target, "--unpack", old_deb)
    unrelated = target / MANUAL.parent / "Unrelated.pdf"
    unrelated.write_bytes(b"independent document")
    run("dpkg", "--root", target, "--unpack", package)
    assert not (target / old_manual.parent).exists()
    assert unrelated.read_bytes() == b"independent document"
    for path in (MODULE, MANUAL):
        assert (target / path).read_bytes() == (extracted / path).read_bytes()
        assert output("dpkg-query", "--admindir", target / "var/lib/dpkg", "--search", "/" + str(path)) == f"{PACKAGE}: /{path}"

parser = argparse.ArgumentParser()
parser.add_argument("package", type=Path)
parser.add_argument("--profile", choices=("portable", "aggressive"), required=True)
parser.add_argument("--upgrade", action="store_true")
args = parser.parse_args()
with tempfile.TemporaryDirectory(prefix="fat-package-qualification-") as temporary:
    work = Path(temporary)
    package = args.package.resolve()
    extracted = verify_payload(package, args.profile, work)
    if args.upgrade:
        verify_upgrade(package, extracted, work)
print(f"{NAME} package qualification passed")

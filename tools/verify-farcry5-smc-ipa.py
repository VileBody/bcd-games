#!/usr/bin/env python3
"""Verify that the SMC update changes only the x64 emulator and app seal."""
import hashlib
import plistlib
import sys
from zipfile import ZipFile

APP = "Payload/Madeira.app/"
DLLS = (
    APP + "arm64ec-windows/xtajit64.dll",
    APP + "arm64ec-windows/xtajit64-avx.dll",
)
CHANGED = {*DLLS, APP + "Info.plist", APP + "Madeira", APP + "_CodeSignature/CodeResources"}


def digest(package, name):
    sha = hashlib.sha256()
    with package.open(name) as data:
        for block in iter(lambda: data.read(1024 * 1024), b""):
            sha.update(block)
    return sha.digest()


def verify(base_path, update_path, commit):
    with ZipFile(base_path) as base, ZipFile(update_path) as update:
        before = {entry.filename for entry in base.infolist() if not entry.is_dir()}
        after = {entry.filename for entry in update.infolist() if not entry.is_dir()}
        assert before == after, sorted(before ^ after)
        assert len(after) == sum(not entry.is_dir() for entry in update.infolist())
        info_name = APP + "Info.plist"
        old_info = plistlib.loads(base.read(info_name))
        new_info = plistlib.loads(update.read(info_name))
        assert old_info["MadeiraCommit"] == "c73187f73b3491e6e279104c5f15330a7f9fe1b9"
        assert new_info["MadeiraCommit"] == commit
        for key in ("MadeiraCommit", "MadeiraBuilt"):
            del old_info[key]
            del new_info[key]
        assert old_info == new_info, "Other bundle metadata changed"

        for name in DLLS:
            new_dll = update.read(name)
            assert new_dll != base.read(name), name
            assert b"[smc-granule]" in new_dll and b"MADEIRA_FEX_SMC_HOST_GRANULE" in new_dll, name
        assert update.read(DLLS[0]) == update.read(DLLS[1])

        for name in sorted(after - CHANGED):
            assert digest(base, name) == digest(update, name), name
        assert update.testzip() is None, "Corrupt IPA"
    print("Bundle identity, extensions, app contents and patched x64 emulator verified")


if __name__ == "__main__":
    verify(*sys.argv[1:])

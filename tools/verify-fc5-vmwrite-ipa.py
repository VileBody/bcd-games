#!/usr/bin/env python3
"""Verify the diagnostic build against the installed SMC package."""
import hashlib
import plistlib
import sys
from zipfile import ZipFile

APP = "Payload/Madeira.app/"
EXECUTABLES = (APP + "Madeira", APP + "Madeira.debug.dylib")
MAY_CHANGE = {*EXECUTABLES, APP + "Info.plist", APP + "_CodeSignature/CodeResources"}


def digest(package, name):
    sha = hashlib.sha256()
    with package.open(name) as data:
        for block in iter(lambda: data.read(1024 * 1024), b""):
            sha.update(block)
    return sha.digest()


def verify(base_path, update_path, commit):
    with ZipFile(base_path) as base, ZipFile(update_path) as update:
        before = {entry.filename for entry in base.infolist() if not entry.is_dir()}
        after = [entry.filename for entry in update.infolist() if not entry.is_dir()]
        assert len(after) == len(set(after)) and before == set(after), "IPA contents changed"

        info = APP + "Info.plist"
        old_info = plistlib.loads(base.read(info))
        new_info = plistlib.loads(update.read(info))
        assert old_info["MadeiraCommit"] == "e6faaf4071198ce9106a7b3218996e0acab94e50"
        assert new_info["MadeiraCommit"] == commit
        for key in ("MadeiraCommit", "MadeiraBuilt"):
            del old_info[key]
            del new_info[key]
        assert old_info == new_info, "Other app metadata changed"

        assert any(b"MADEIRA_FC5_VMWRITE_TRACE" in update.read(name) for name in EXECUTABLES if name in before)
        for name in sorted(before - MAY_CHANGE):
            assert digest(base, name) == digest(update, name), name
        assert update.testzip() is None, "Corrupt IPA"
    print("Matched installed SMC runtime, extensions, bundle identity and the new write probe")


if __name__ == "__main__":
    verify(*sys.argv[1:])

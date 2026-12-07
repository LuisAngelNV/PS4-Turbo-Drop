#!/usr/bin/env python3
"""Downloads and installs the latest OpenOrbis PS4 Toolchain release inside Docker."""

import json
import os
import shutil
import stat
import tarfile
import urllib.request
import zipfile
from pathlib import Path

TOOLCHAIN_DIR = Path(os.environ.get("OO_PS4_TOOLCHAIN", "/opt/OpenOrbis/PS4Toolchain"))
API_URL = "https://api.github.com/repos/OpenOrbis/OpenOrbis-PS4-Toolchain/releases/latest"


def pick_asset(assets):
    if not assets:
        raise RuntimeError("No release assets found in OpenOrbis latest release")
    print("Available OpenOrbis assets:", [a.get("name") for a in assets])

    # Prefer Linux tar.gz/tgz, then any tar.gz, then Linux zip, then any zip
    for pred in (
        lambda n: "linux" in n and (n.endswith(".tar.gz") or n.endswith(".tgz")),
        lambda n: n.endswith(".tar.gz") or n.endswith(".tgz"),
        lambda n: "linux" in n and n.endswith(".zip"),
        lambda n: n.endswith(".zip") and "win" not in n and "mac" not in n,
    ):
        for a in assets:
            name = (a.get("name") or "").lower()
            if pred(name):
                return a["name"], a["browser_download_url"]
    raise RuntimeError("Could not find a suitable Linux archive in OpenOrbis release assets")


def flatten_toolchain(dest: Path) -> None:
    """Ensure link.x / include / lib sit directly under TOOLCHAIN_DIR."""
    if (dest / "link.x").exists() and (dest / "include").exists():
        return
    for candidate in dest.rglob("link.x"):
        root = candidate.parent
        if root != dest:
            print(f"Flattening toolchain root from {root} -> {dest}")
            tmp = dest.parent / "_oo_tmp"
            if tmp.exists():
                shutil.rmtree(tmp)
            shutil.move(str(root), str(tmp))
            shutil.rmtree(dest)
            shutil.move(str(tmp), str(dest))
            return


def expose_tools(dest: Path) -> None:
    usr_bin = Path("/usr/local/bin")
    for tool_name in ("create-fself", "create-gp4", "PkgTool.Core"):
        # Prefer linux binary if multiple OS folders exist
        matches = list(dest.rglob(tool_name))
        linux_matches = [m for m in matches if "linux" in str(m).lower()]
        chosen = linux_matches[0] if linux_matches else (matches[0] if matches else None)
        if chosen and chosen.is_file():
            chosen.chmod(chosen.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)
            link = usr_bin / tool_name
            if link.exists() or link.is_symlink():
                link.unlink()
            link.symlink_to(chosen)
            print(f"Exposed {tool_name} -> {chosen}")

    # Also check for PkgTool.Core.dll if native PkgTool.Core binary wasn't found
    if not (usr_bin / "PkgTool.Core").exists():
        dlls = list(dest.rglob("PkgTool.Core.dll"))
        linux_dlls = [d for d in dlls if "linux" in str(d).lower()]
        chosen_dll = linux_dlls[0] if linux_dlls else (dlls[0] if dlls else None)
        if chosen_dll:
            wrapper = usr_bin / "PkgTool.Core"
            wrapper.write_text(f'#!/bin/sh\nexec dotnet "{chosen_dll}" "$@"\n', encoding="utf-8")
            wrapper.chmod(0o755)
            print(f"Created dotnet wrapper for PkgTool.Core -> {chosen_dll}")


def main() -> None:
    TOOLCHAIN_DIR.mkdir(parents=True, exist_ok=True)

    req = urllib.request.Request(API_URL, headers={"User-Agent": "PS4-TurboDrop-Builder"})
    with urllib.request.urlopen(req, timeout=60) as resp:
        release = json.loads(resp.read().decode("utf-8"))

    asset_name, url = pick_asset(release.get("assets", []))
    archive_path = Path("/tmp") / asset_name
    print(f"Downloading {asset_name} from {url} ...")
    dl_req = urllib.request.Request(url, headers={"User-Agent": "PS4-TurboDrop-Builder"})
    with urllib.request.urlopen(dl_req, timeout=300) as src, archive_path.open("wb") as dst:
        shutil.copyfileobj(src, dst)

    if asset_name.lower().endswith(".zip"):
        with zipfile.ZipFile(archive_path, "r") as zf:
            zf.extractall(TOOLCHAIN_DIR)
    else:
        with tarfile.open(archive_path, "r:gz") as tf:
            tf.extractall(TOOLCHAIN_DIR)

    archive_path.unlink(missing_ok=True)
    flatten_toolchain(TOOLCHAIN_DIR)
    expose_tools(TOOLCHAIN_DIR)
    print("OpenOrbis installation complete.")


if __name__ == "__main__":
    main()

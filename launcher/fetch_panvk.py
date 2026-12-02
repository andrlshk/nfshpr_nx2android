#!/usr/bin/env python3
"""Fetch and verify the pinned Vulkan 1.4.363 PanVK (JimVulkan r10) driver binaries.

Extracts `libvulkan_panfrost.so` and `PanVK-NOTICE.txt` from the BioShock Android v0.2.1-dev
release APK (phys-winner/pc_decomp_bs1), verifies every SHA-256 digest, and optionally applies
the JM occlusion ELF patch to produce `libvulkan_panfrost_jm.so`.
"""
import hashlib
import json
import shutil
import struct
import subprocess
import sys
import tempfile
import urllib.request
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent
OUT_DIR = ROOT / "extra_libs"

BIOSHOCK_APK_URL = "https://github.com/phys-winner/pc_decomp_bs1/releases/download/v0.2.1-dev/bioshock-v-0.2.1-dev-9a1f1064.apk"
BIOSHOCK_APK_SHA256 = "9a1f1064e7abed57d3c1c89f0417fb120a9df8acd40e38119d2b6699116ec99c"

PINS = {
    "libvulkan_panfrost.so": {
        "zip_path": "lib/arm64-v8a/libvulkan_panfrost.so",
        "sha256": "04bde80d79916b6934fda15cc2aeb0a59e2a395a4eb564f3a7dece35d5e54492",
        "bytes": 24355056,
    },
    "libvulkan_panfrost_jm.so": {
        "sha256": "a9906207e384860bba518e044c581a687e8228c016c549111fbba16b93876451",
        "bytes": 24354736,
    },
    "PanVK-NOTICE.txt": {
        "zip_path": "assets/native-licenses/PanVK-NOTICE.txt",
        "sha256": "a0dda6f48f48df50c29d07e1f4721b42a6ed861010efe51296c488465179d6ac",
    },
}


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def check_aarch64_elf(path: Path) -> None:
    hdr = path.read_bytes()[:20]
    if len(hdr) != 20 or hdr[:6] != b"\x7fELF\x02\x01" or struct.unpack_from("<HH", hdr, 16) != (3, 183):
        raise ValueError(f"{path.name} is not a little-endian AArch64 shared ELF")


def main() -> int:
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    base_so = OUT_DIR / "libvulkan_panfrost.so"
    jm_so = OUT_DIR / "libvulkan_panfrost_jm.so"
    notice_txt = OUT_DIR / "PanVK-NOTICE.txt"

    need_apk = not (
        base_so.is_file()
        and sha256_file(base_so) == PINS["libvulkan_panfrost.so"]["sha256"]
        and notice_txt.is_file()
        and sha256_file(notice_txt) == PINS["PanVK-NOTICE.txt"]["sha256"]
    )
    if need_apk:
        with tempfile.TemporaryDirectory(prefix="panvk-fetch-") as td:
            apk = Path(td) / "bioshock.apk"
            print(f"Downloading {BIOSHOCK_APK_URL} ...")
            urllib.request.urlretrieve(BIOSHOCK_APK_URL, apk)
            got_apk = sha256_file(apk)
            if got_apk != BIOSHOCK_APK_SHA256:
                raise ValueError(f"APK SHA-256 mismatch: {got_apk} != {BIOSHOCK_APK_SHA256}")
            with zipfile.ZipFile(apk) as zf:
                for name in ("libvulkan_panfrost.so", "PanVK-NOTICE.txt"):
                    spec = PINS[name]
                    data = zf.read(spec["zip_path"])
                    digest = hashlib.sha256(data).hexdigest()
                    if digest != spec["sha256"]:
                        raise ValueError(f"{name} SHA-256 mismatch: {digest} != {spec['sha256']}")
                    (OUT_DIR / name).write_bytes(data)
                    print(f"Verified {name} ({len(data)} bytes)")

    check_aarch64_elf(base_so)

    if not (jm_so.is_file() and sha256_file(jm_so) == PINS["libvulkan_panfrost_jm.so"]["sha256"]):
        patch_candidates = [
            ROOT.parent.parent / "pc_decomp_bs1-main" / "tools" / "panvk-jm-occlusion-elf.patch",
            ROOT / "patches" / "panvk-jm-occlusion-elf.patch",
        ]
        patch = next((p for p in patch_candidates if p.is_file()), None)
        if patch is None:
            print("Note: panvk-jm-occlusion-elf.patch not found locally; skipping JM variant.")
        else:
            with tempfile.TemporaryDirectory(prefix="panvk-jm-") as td:
                stage = Path(td)
                cand = stage / "libvulkan_panfrost.so"
                shutil.copyfile(base_so, cand)
                subprocess.run(
                    ["git", "--git-dir=.git", "--work-tree=.", "apply", "--binary", str(patch)],
                    cwd=stage,
                    check=True,
                )
                check_aarch64_elf(cand)
                got = sha256_file(cand)
                if got != PINS["libvulkan_panfrost_jm.so"]["sha256"]:
                    raise ValueError(f"JM variant SHA-256 mismatch: {got}")
                shutil.copyfile(cand, jm_so)
                print(f"Verified libvulkan_panfrost_jm.so ({jm_so.stat().st_size} bytes)")
    else:
        check_aarch64_elf(jm_so)
        print(f"Already up to date: libvulkan_panfrost_jm.so ({jm_so.stat().st_size} bytes)")

    manifest = {
        "schema": 1,
        "driver": "Mesa PanVK (JimVulkan r10, Vulkan 1.4.363)",
        "min_android_api": 30,
        "required_page_size": 4096,
        "files": {
            name: {
                "bytes": (OUT_DIR / name).stat().st_size,
                "sha256": sha256_file(OUT_DIR / name),
            }
            for name in ("libvulkan_panfrost.so", "libvulkan_panfrost_jm.so", "PanVK-NOTICE.txt")
            if (OUT_DIR / name).is_file()
        },
    }
    (OUT_DIR / "PanVK-MANIFEST.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    print("PanVK 1.4.363 staging verified.")
    return 0


if __name__ == "__main__":
    sys.exit(main())

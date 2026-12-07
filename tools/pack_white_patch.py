#!/usr/bin/env python3
"""
Offline packager & Ed25519 signer for white-hook-framework ZIP bundles.

Supports two bundle types:
  1) ID Authorization ZIP (wraps WID2 `dont_crack`):
       python pack_white_patch.py id --dont-crack <path> --out id_license.zip

  2) Signed Hot-Update Patch ZIP (computes files_sha256, signs manifest.json -> manifest.sig):
       python pack_white_patch.py hotpatch --src <patch_dir> --private <idverify_private.pem> --out patch.zip
"""

import argparse
import hashlib
import json
import os
import sys
import zipfile
from pathlib import Path

from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey


def load_ed25519_private(pem_path: Path) -> Ed25519PrivateKey:
    data = pem_path.read_bytes()
    key = serialization.load_pem_private_key(data, password=None)
    if not isinstance(key, Ed25519PrivateKey):
        raise ValueError(f"Expected Ed25519 private key, got {type(key).__name__}")
    return key


def pack_id_zip(dont_crack: Path, out_zip: Path, note: str) -> None:
    raw = dont_crack.read_bytes()
    if len(raw) < 160 or raw[:4] != b"WID2":
        raise ValueError(f"{dont_crack} is not a valid WID2 dont_crack file")
    manifest = {
        "schema": 1,
        "type": "id_license",
        "note": note,
        "size": len(raw),
        "sha256": hashlib.sha256(raw).hexdigest(),
    }
    out_zip.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(out_zip, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("manifest.json", json.dumps(manifest, ensure_ascii=False, indent=2) + "\n")
        zf.writestr("dont_crack", raw)
    print(f"[OK] Packed ID authorization ZIP -> {out_zip} ({out_zip.stat().st_size} bytes)")


def pack_hotpatch_zip(src_dir: Path, private_pem: Path, out_zip: Path) -> None:
    manifest_path = src_dir / "manifest.json"
    if not manifest_path.is_file():
        raise FileNotFoundError(f"Missing {manifest_path}")

    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    manifest["schema"] = manifest.get("schema", 1)
    manifest["type"] = "hotpatch"

    files_to_pack: dict[str, bytes] = {}
    hashes: dict[str, str] = {}
    for root, _, filenames in os.walk(src_dir):
        for fname in sorted(filenames):
            full = Path(root) / fname
            rel = full.relative_to(src_dir).as_posix()
            if rel in ("manifest.json", "manifest.sig"):
                continue
            data = full.read_bytes()
            files_to_pack[rel] = data
            hashes[rel] = hashlib.sha256(data).hexdigest()

    manifest["files_sha256"] = dict(sorted(hashes.items()))
    manifest_bytes = (json.dumps(manifest, ensure_ascii=False, indent=2) + "\n").encode("utf-8")

    priv = load_ed25519_private(private_pem)
    signature = priv.sign(manifest_bytes)
    assert len(signature) == 64

    out_zip.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(out_zip, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("manifest.json", manifest_bytes)
        zf.writestr("manifest.sig", signature)
        for rel, data in sorted(files_to_pack.items()):
            zf.writestr(rel, data)

    print(
        f"[OK] Packed & signed hotpatch ZIP -> {out_zip} "
        f"(id={manifest.get('id')}, files={len(files_to_pack)}, {out_zip.stat().st_size} bytes)"
    )


def main() -> int:
    parser = argparse.ArgumentParser(description="Pack & sign white-hook-framework ZIP packages.")
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_id = sub.add_parser("id", help="Pack WID2 dont_crack into an ID authorization ZIP")
    p_id.add_argument("--dont-crack", required=True, type=Path)
    p_id.add_argument("--out", required=True, type=Path)
    p_id.add_argument("--note", default="White ID License")

    p_hp = sub.add_parser("hotpatch", help="Sign and pack a hot-update patch directory into ZIP")
    p_hp.add_argument("--src", required=True, type=Path)
    p_hp.add_argument(
        "--private",
        type=Path,
        default=Path(r"D:\PROJECT\ZUI-WHITE-FRAMEWORK\idverify\keys\idverify_private.pem"),
    )
    p_hp.add_argument("--out", required=True, type=Path)

    args = parser.parse_args()
    if args.cmd == "id":
        pack_id_zip(args.dont_crack, args.out, args.note)
    elif args.cmd == "hotpatch":
        pack_hotpatch_zip(args.src, args.private, args.out)
    return 0


if __name__ == "__main__":
    sys.exit(main())

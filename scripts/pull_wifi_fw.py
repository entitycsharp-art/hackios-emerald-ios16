import os
import shutil
import subprocess
import sys
import tarfile
from pathlib import Path

BASE = Path(__file__).resolve().parent.parent
TOOLS = BASE / "tools"
IMAGES = BASE / "images"
ROOT_TAR = TOOLS / "root_tree.tar"
ROOT_TREE = TOOLS / "root_tree"
MANIFEST = TOOLS / "root.manifest"
MKAPFS = TOOLS / "mkapfs.py"
FW_DST = ROOT_TREE / "fw"

FW_CANDIDATES = [
    "soc2_2_ram_mcu_1d_1_hdr.bin",
    "soc2_2_ram_bt_1d_1_hdr.bin",
    "soc2_2_ram_wifi_1d_1_hdr.bin",
    "WIFI_RAM_CODE_soc2_2_1d_1.bin",
    "soc2_2_ram_mcu_1e_1_hdr.bin",
    "soc2_2_ram_bt_1e_1_hdr.bin",
    "soc2_2_ram_wifi_1e_1_hdr.bin",
    "WIFI_RAM_CODE_soc2_2_1e_1.bin",
]


def run(cmd, check=False):
    return subprocess.run(cmd, capture_output=True, text=True, check=check)


def ensure_root_tree():
    if ROOT_TREE.exists() and (ROOT_TREE / "bin").exists():
        return
    if not ROOT_TAR.exists():
        raise RuntimeError(f"Missing {ROOT_TAR}")
    tmp_dir = TOOLS / "_extract_tmp"
    if tmp_dir.exists():
        shutil.rmtree(tmp_dir)
    tmp_dir.mkdir(parents=True)
    with tarfile.open(ROOT_TAR, "r") as tf:
        for member in tf.getmembers():
            if member.issym() or member.islnk():
                continue
            tf.extract(member, path=tmp_dir)
    extracted = tmp_dir / "root"
    if ROOT_TREE.exists():
        shutil.rmtree(ROOT_TREE)
    shutil.move(str(extracted), str(ROOT_TREE))
    shutil.rmtree(tmp_dir)


def pull_firmware():
    st = run(["adb", "get-state"])
    if st.returncode != 0 or "device" not in st.stdout:
        print("Phone not detected in ADB. Connect emerald booted in Android with USB debugging enabled.")
        return []
    FW_DST.mkdir(parents=True, exist_ok=True)
    pulled = []
    for name in FW_CANDIDATES:
        dst = FW_DST / name
        res = run(["adb", "pull", f"/vendor/firmware/{name}", str(dst)])
        if res.returncode == 0 and dst.exists() and dst.stat().st_size > 48:
            pulled.append(name)
    if pulled:
        return pulled
    print("Direct pull failed, trying root copy via su...")
    stage_cmd = (
        "rm -rf /sdcard/emerald-fw && mkdir -p /sdcard/emerald-fw && "
        "for f in " + " ".join(FW_CANDIDATES) + "; do "
        "[ -f /vendor/firmware/$f ] && cp /vendor/firmware/$f /sdcard/emerald-fw/$f; done && "
        "chmod -R a+r /sdcard/emerald-fw"
    )
    run(["adb", "shell", "su", "-c", stage_cmd])
    for name in FW_CANDIDATES:
        dst = FW_DST / name
        res = run(["adb", "pull", f"/sdcard/emerald-fw/{name}", str(dst)])
        if res.returncode == 0 and dst.exists() and dst.stat().st_size > 48:
            pulled.append(name)
    run(["adb", "shell", "rm", "-rf", "/sdcard/emerald-fw"])
    return pulled


def build_manifest_with_fw():
    out_manifest = TOOLS / "root_with_fw.manifest"
    lines = MANIFEST.read_text(encoding="utf-8").splitlines()
    existing = set()
    for line in lines:
        parts = line.split("\t")
        if len(parts) >= 4:
            existing.add(parts[3])
    if FW_DST.exists():
        if "fw" not in existing:
            lines.append("40755\t0\t0\tfw\t")
        for f in sorted(FW_DST.iterdir()):
            if f.is_file():
                rel = f"fw/{f.name}"
                if rel not in existing:
                    mode = "100600" if f.name == "network" else "100644"
                    lines.append(f"{mode}\t0\t0\t{rel}\t")
    out_manifest.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return out_manifest


def repack_root_apfs(manifest_path):
    out_img = IMAGES / "root.apfs"
    tmp_img = IMAGES / "root.apfs.new"
    cmd = [
        sys.executable,
        str(MKAPFS),
        "-z",
        "--plain",
        "fw",
        "-o",
        str(tmp_img),
        f"redwood={ROOT_TREE},manifest={manifest_path}",
    ]
    res = subprocess.run(cmd)
    if res.returncode != 0 or not tmp_img.exists():
        raise RuntimeError("mkapfs.py failed to rebuild root.apfs")
    if out_img.exists():
        out_img.unlink()
    tmp_img.rename(out_img)
    print(f"Rebuilt {out_img} ({out_img.stat().st_size} bytes)")


def main():
    ensure_root_tree()
    pulled = pull_firmware()
    if pulled:
        print("Pulled firmware files:", ", ".join(pulled))
    else:
        print("No Wi-Fi firmware files pulled. You can also place them manually into:", FW_DST)
    if "--no-prompt" not in sys.argv:
        ssid = input("Optional auto-join Wi-Fi SSID (Enter to skip): ").strip()
        if ssid:
            pwd = input("Wi-Fi password (Enter for open network): ").strip()
            FW_DST.mkdir(parents=True, exist_ok=True)
            content = f"{ssid}\n{pwd}\n" if pwd else f"{ssid}\n"
            (FW_DST / "network").write_text(content, encoding="utf-8", newline="\n")
            print("Saved fw/network for automatic Wi-Fi join.")
    manifest_path = build_manifest_with_fw()
    repack_root_apfs(manifest_path)


if __name__ == "__main__":
    main()

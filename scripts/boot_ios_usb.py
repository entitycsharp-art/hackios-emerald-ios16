import argparse
import datetime
import subprocess
import sys
import time
from pathlib import Path

BASE = Path(__file__).resolve().parent.parent
IMAGES = BASE / "images"
TOOLS = BASE / "tools"
OUT = BASE / "out"
LOGS = BASE / "logs"
BACKUP = BASE / "backup"

DEFAULT_ARGS = (
    "cpus=7 bootcpu=7 touchscreen=2 touch_spi_hz=6000000 "
    "mtk_cpufreq=1 mtk_cpu_max=1 connsys=11 connsys_coclock=1 "
    "connsys_bt=1 aks_keys=1 mali=9 mali_mhz=1000 fb_queue=1 fb_flip=1 ca_vbl=1 mtkbatt=1 mtkaudio=1"
)


def run(cmd, timeout=30):
    return subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=timeout)


def fb(args, timeout=30):
    return run(["fastboot"] + args, timeout=timeout)


def detect_state():
    r = run(["fastboot", "devices"], timeout=10)
    if r.returncode == 0 and "fastboot" in r.stdout:
        p = fb(["getvar", "product"], timeout=10)
        combined = p.stdout + "\n" + p.stderr
        if "product: xnuloader" in combined:
            return "loader"
        return "fastboot"
    a = run(["adb", "get-state"], timeout=10)
    if a.returncode == 0 and "device" in a.stdout:
        return "android"
    return "absent"


def wait_state(target, seconds):
    deadline = time.time() + seconds
    while time.time() < deadline:
        st = detect_state()
        if st == target:
            return True
        time.sleep(2)
    return False


def try_backup_boot():
    dst = BACKUP / "stock-boot.img"
    if dst.exists() and dst.stat().st_size > 1024 * 1024:
        print(f"Stock boot backup already exists: {dst}")
        return
    BACKUP.mkdir(parents=True, exist_ok=True)
    cmd = (
        "if [ -e /dev/block/by-name/boot_a ]; then dd if=/dev/block/by-name/boot_a of=/sdcard/stock-boot.img bs=1048576; "
        "elif [ -e /dev/block/by-name/boot ]; then dd if=/dev/block/by-name/boot of=/sdcard/stock-boot.img bs=1048576; fi && "
        "chmod 644 /sdcard/stock-boot.img"
    )
    run(["adb", "shell", "su", "-c", cmd], timeout=30)
    res = run(["adb", "pull", "/sdcard/stock-boot.img", str(dst)], timeout=30)
    run(["adb", "shell", "rm", "-f", "/sdcard/stock-boot.img"], timeout=10)
    if res.returncode == 0 and dst.exists() and dst.stat().st_size > 1024 * 1024:
        print(f"Backed up stock boot to {dst}")
    else:
        if dst.exists():
            dst.unlink()
        print("Notice: could not auto-backup stock boot (no ADB root). Make sure you have your stock boot.img saved.")


def enter_loader(skip_flash=False):
    st = detect_state()
    print(f"Current phone state: {st}")
    if st == "loader":
        return True
    if st == "absent":
        print("Waiting for phone in Android or Fastboot (plug in USB)...")
        for _ in range(90):
            st = detect_state()
            if st != "absent":
                break
            time.sleep(2)
    if st == "android":
        try_backup_boot()
        print("Rebooting phone into fastboot...")
        run(["adb", "reboot", "bootloader"], timeout=15)
        if not wait_state("fastboot", 60):
            print("Phone did not enter fastboot.")
            return False
        st = "fastboot"
    if st == "fastboot":
        if skip_flash:
            print("Phone is in stock fastboot and --skip-flash was set.")
            return False
        usb_img = IMAGES / "emerald-usb.img"
        if not usb_img.exists():
            print(f"Missing {usb_img}")
            return False
        print(f"Flashing {usb_img.name} to boot...")
        r = fb(["flash", "boot", str(usb_img)], timeout=60)
        print((r.stdout + r.stderr).strip())
        if "OKAY" not in (r.stdout + r.stderr):
            print("Flashing emerald-usb.img failed.")
            return False
        print("Rebooting into xnuloader USB mode...")
        fb(["reboot"], timeout=15)
        time.sleep(6)
        if wait_state("loader", 60):
            print("xnuloader is up on USB.")
            return True
        print(f"xnuloader did not appear on USB (state: {detect_state()}).")
        return False
    return st == "loader"


def upload_system_apfs():
    sys_img = IMAGES / "system.apfs"
    if not sys_img.exists():
        raise RuntimeError(f"Missing {sys_img}")
    print("Preparing resident RAM disk on phone (oem ramdisk)...")
    r = fb(["oem", "ramdisk"], timeout=20)
    out = (r.stdout + r.stderr).strip()
    print(out)
    if "OKAY" not in out:
        raise RuntimeError("Loader refused oem ramdisk")
    mb = sys_img.stat().st_size // (1024 * 1024)
    print(f"Uploading system.apfs ({mb} MB) into phone RAM over USB (~80-120 s)...")
    t0 = time.time()
    r2 = fb(["stage", str(sys_img)], timeout=1800)
    dt = max(1, int(time.time() - t0))
    out2 = (r2.stdout + r2.stderr).strip()
    print(out2)
    if "OKAY" not in out2:
        raise RuntimeError("Failed to stage system.apfs")
    print(f"Uploaded {mb} MB in {dt} s ({mb // dt} MB/s)")


def fetch_log(dst_path):
    fb(["oem", "log"], timeout=15)
    r = fb(["get_staged", str(dst_path)], timeout=30)
    if dst_path.exists() and dst_path.stat().st_size > 0:
        raw = dst_path.read_bytes().replace(b"\x00", b"")
        dst_path.write_bytes(raw)
        print(f"Saved log to {dst_path} ({len(raw)} bytes)")
        return True
    print((r.stdout + r.stderr).strip())
    return False


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--secs", type=int, default=0)
    parser.add_argument("--skip-ramdisk", action="store_true")
    parser.add_argument("--skip-flash", action="store_true")
    parser.add_argument("--safe", action="store_true")
    parser.add_argument("--verbose", action="store_true")
    parser.add_argument("--extra-args", default="")
    args = parser.parse_args()

    OUT.mkdir(parents=True, exist_ok=True)
    LOGS.mkdir(parents=True, exist_ok=True)

    if not enter_loader(skip_flash=args.skip_flash):
        sys.exit(1)

    if not args.skip_ramdisk:
        upload_system_apfs()

    bootargs = DEFAULT_ARGS
    if args.safe:
        bootargs = bootargs.replace("mali=9", "mali=0")
    if args.verbose:
        bootargs = "-v " + bootargs
    if args.extra_args:
        bootargs = bootargs + " " + args.extra_args

    epoch = int(time.time())
    cmdline = f"loader_return_after={args.secs} epoch={epoch} sb_delay=8 {bootargs}"
    payload = OUT / "run-payload.bin"
    kernel = IMAGES / "mach.development.bcm2837"
    root_apfs = IMAGES / "root.apfs"

    mk = subprocess.run([
        sys.executable,
        str(TOOLS / "mkpayload.py"),
        "-o",
        str(payload),
        f"kernel={kernel}",
        f"ramdisk={root_apfs}",
        "--cmdline",
        cmdline,
    ])
    if mk.returncode != 0 or not payload.exists():
        print("mkpayload.py failed.")
        sys.exit(1)

    print("Uploading kernel + root.apfs payload...")
    r = fb(["stage", str(payload)], timeout=60)
    out = (r.stdout + r.stderr).strip()
    print(out)
    if "OKAY" not in out:
        print("Payload upload failed.")
        sys.exit(1)

    print("Launching iOS 16.5 (oem run)...")
    r2 = fb(["oem", "run"], timeout=30)
    print((r2.stdout + r2.stderr).strip())

    stamp = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
    log_file = LOGS / f"boot_{stamp}.log"
    print("iOS is booting on emerald. Press Ctrl+C to stop waiting (phone keeps running; use 3_log_and_screenshot.bat anytime).")
    try:
        while True:
            time.sleep(3)
            res = fb(["getvar", "result"], timeout=15)
            txt = (res.stdout + "\n" + res.stderr).strip()
            if "result:" in txt and "running" not in txt:
                print(txt)
                break
    except KeyboardInterrupt:
        print("Fetching current live log...")
    fetch_log(log_file)


if __name__ == "__main__":
    main()

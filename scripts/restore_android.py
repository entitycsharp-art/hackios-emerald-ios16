import subprocess
import sys
from pathlib import Path

BASE = Path(__file__).resolve().parent.parent
STOCK_BOOT = BASE / "backup" / "stock-boot.img"


def main():
    if not STOCK_BOOT.exists():
        print(f"Place your original stock boot.img at: {STOCK_BOOT}")
        sys.exit(1)
    print(f"Flashing {STOCK_BOOT} to boot...")
    r = subprocess.run(["fastboot", "flash", "boot", str(STOCK_BOOT)])
    if r.returncode != 0:
        print("Flash failed. Put the phone in stock Fastboot mode (Power + Volume Down) and retry.")
        sys.exit(1)
    subprocess.run(["fastboot", "reboot"])
    print("Done. Phone is rebooting into stock Android.")


if __name__ == "__main__":
    main()

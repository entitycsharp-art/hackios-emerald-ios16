import datetime
import re
import struct
import subprocess
import zlib
from pathlib import Path

BASE = Path(__file__).resolve().parent.parent
LOGS = BASE / "logs"


def fb(args, timeout=45):
    return subprocess.run(["fastboot"] + args, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=timeout)


def save_png(raw_path, png_path, width, height, stride):
    data = raw_path.read_bytes()
    rows = bytearray()
    for y in range(height):
        line = data[y * stride : y * stride + width * 4]
        rows.append(0)
        rgb = bytearray(width * 3)
        rgb[0::3] = line[2::4]
        rgb[1::3] = line[1::4]
        rgb[2::3] = line[0::4]
        rows += rgb

    def chunk(kind, body):
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body) & 0xFFFFFFFF)

    ihdr = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(bytes(rows), 6)) + chunk(b"IEND", b"")
    png_path.write_bytes(png)


def main():
    LOGS.mkdir(parents=True, exist_ok=True)
    stamp = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")

    log_path = LOGS / f"live_{stamp}.log"
    r1 = fb(["oem", "log"], timeout=20)
    if "OKAY" in (r1.stdout + r1.stderr):
        fb(["get_staged", str(log_path)], timeout=30)
        if log_path.exists():
            raw = log_path.read_bytes().replace(b"\x00", b"")
            log_path.write_bytes(raw)
            print(f"Saved live log: {log_path} ({len(raw)} bytes)")
    else:
        print("oem log failed:", (r1.stdout + r1.stderr).strip())

    g = fb(["getvar", "screen"], timeout=15)
    m = re.search(r"screen:\s*(\d+)\s+(\d+)\s+(\d+)", g.stdout + "\n" + g.stderr)
    if m:
        w, h, stride = map(int, m.groups())
        r2 = fb(["oem", "screenshot"], timeout=20)
        if "OKAY" in (r2.stdout + r2.stderr):
            raw_path = LOGS / f"screen_{stamp}.raw"
            png_path = LOGS / f"screen_{stamp}.png"
            fb(["get_staged", str(raw_path)], timeout=60)
            if raw_path.exists() and raw_path.stat().st_size >= h * stride:
                save_png(raw_path, png_path, w, h, stride)
                raw_path.unlink()
                print(f"Saved screenshot: {png_path} ({w}x{h})")


if __name__ == "__main__":
    main()

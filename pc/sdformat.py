"""
ReelDS - erase an SD card and format it the way DSi homebrew wants it (Windows only).

Windows' own tools often refuse FAT32 above 32 GB, so this writes the layout itself: an MBR
with one FAT32 (LBA) partition, 32 KB clusters, everything aligned to 4 MB.

The GUI lists cards with list_cards() (no admin rights needed) and calls format_card(), which
asks Windows for permission (UAC) and runs this file again as administrator to do the writing.
Only removable USB/SD drives are ever offered. The elevated part looks the drive up again and
refuses if it is not exactly the card that was picked.
"""
from __future__ import annotations

import argparse
import ctypes
import json
import os
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

SECTOR = 512
ALIGN = 8192                    # 4 MB in sectors
MAX_SECTORS = 0xFFFFFFFF        # MBR and FAT32 both count sectors in 32 bits (2 TB)
MIN_SIZE = 256 * 2**20
MIN_CLUSTERS = 65525            # fewer than this and it is FAT16 by definition


# --------------------------------------------------------------------------------------
# the format itself (works on any seekable binary file, so it can be tested on an image)
# --------------------------------------------------------------------------------------
def layout(size: int) -> dict:
    """Where everything goes on a card of `size` bytes. All numbers are sectors."""
    if size < MIN_SIZE:
        raise ValueError("this card is too small (256 MB is the minimum)")
    total = min(size // SECTOR, MAX_SECTORS) - ALIGN
    for spc in (64, 32, 16, 8, 4, 2, 1):            # 32 KB clusters unless the card is tiny
        fat = ((total // spc + 2) * 4 + SECTOR - 1) // SECTOR
        data = -(-(32 + 2 * fat) // ALIGN) * ALIGN  # first cluster on a 4 MB boundary
        clusters = (total - data) // spc
        if clusters >= MIN_CLUSTERS + 16:
            return {"start": ALIGN, "total": total, "spc": spc, "fat": fat,
                    "reserved": data - 2 * fat, "data": data, "clusters": clusters}
    raise ValueError("this card is too small for FAT32")


def write_fat32(f, size: int, label: str = "REELDS"):
    """Erase the partition table and write an empty FAT32 card to `f`."""
    lay = layout(size)
    start = lay["start"]
    lab = "".join(c for c in label.upper() if c.isascii() and (c.isalnum() or c in " _-"))
    lab = (lab.strip()[:11] or "REELDS").ljust(11).encode()
    stamp = struct.unpack("<I", os.urandom(4))[0] | 1

    def put(sector, data):
        f.seek(sector * SECTOR)
        view = memoryview(data)
        while view:
            n = f.write(view)
            if not n:
                raise OSError("the card stopped accepting data")
            view = view[n:]

    def zero(sector, count):
        chunk = bytes(1 << 20)
        while count:
            n = min(count, len(chunk) // SECTOR)
            put(sector, chunk[:n * SECTOR])
            sector, count = sector + n, count - n

    # Old partition tables first (GPT keeps a spare at the very end), then the new FATs + root.
    zero(0, start)
    zero(size // SECTOR - 34, 34)
    zero(start, lay["data"] + lay["spc"])

    boot = bytearray(SECTOR)
    boot[0:3] = b"\xEB\x58\x90"
    boot[3:11] = b"MSWIN4.1"
    struct.pack_into("<HBHBHHBHHHII", boot, 11, SECTOR, lay["spc"], lay["reserved"], 2, 0, 0, 0xF8, 0,
                     63, 255, start, lay["total"])
    struct.pack_into("<IHHIHH", boot, 36, lay["fat"], 0, 0, 2, 1, 6)
    struct.pack_into("<BBBI", boot, 64, 0x80, 0, 0x29, stamp)
    boot[71:82] = lab
    boot[82:90] = b"FAT32   "
    boot[90:92] = b"\xEB\xFE"                       # not bootable: just loop
    info = bytearray(SECTOR)
    struct.pack_into("<I", info, 0, 0x41615252)
    struct.pack_into("<III", info, 484, 0x61417272, lay["clusters"] - 1, 3)
    third = bytearray(SECTOR)
    for s in (boot, info, third):
        s[510:512] = b"\x55\xAA"
    for copy in (0, 6):
        put(start + copy, boot + info + third)

    fat0 = struct.pack("<III", 0x0FFFFFF8, 0x0FFFFFFF, 0x0FFFFFFF).ljust(SECTOR, b"\0")
    for n in (0, 1):
        put(start + lay["reserved"] + n * lay["fat"], fat0)
    put(start + lay["data"], (lab + b"\x08").ljust(SECTOR, b"\0"))      # volume label

    # The partition table goes last: an interrupted format leaves a blank card, not a broken one.
    mbr = bytearray(SECTOR)
    struct.pack_into("<I", mbr, 440, stamp)
    mbr[446:462] = struct.pack("<B3sB3sII", 0, b"\xFE\xFF\xFF", 0x0C, b"\xFE\xFF\xFF", start, lay["total"])
    mbr[510:512] = b"\x55\xAA"
    put(0, mbr)
    f.flush()
    os.fsync(f.fileno())

    for sector, want in ((0, mbr), (start, boot), (start + 6, boot), (start + lay["reserved"], fat0)):
        f.seek(sector * SECTOR)
        if f.read(SECTOR) != bytes(want):
            raise OSError("the card did not keep what was written - it may be worn out or fake")
    return lay


# --------------------------------------------------------------------------------------
# finding cards (Windows)
# --------------------------------------------------------------------------------------
IOCTL_STORAGE_QUERY_PROPERTY = 0x2D1400
IOCTL_STORAGE_GET_DEVICE_NUMBER = 0x2D1080
IOCTL_DISK_GET_DRIVE_GEOMETRY_EX = 0x700A0
IOCTL_DISK_UPDATE_PROPERTIES = 0x70140
FSCTL_LOCK_VOLUME = 0x90018
FSCTL_DISMOUNT_VOLUME = 0x90020
GENERIC_RW = 0xC0000000
BUSES = {7: "USB", 12: "SD", 13: "MMC"}
INVALID = ctypes.c_void_p(-1).value


def _k32():
    k = ctypes.WinDLL("kernel32", use_last_error=True)
    vp, u32, ws = ctypes.c_void_p, ctypes.c_uint32, ctypes.c_wchar_p
    k.CreateFileW.argtypes, k.CreateFileW.restype = (ws, u32, u32, vp, u32, u32, vp), vp
    k.DeviceIoControl.argtypes = (vp, u32, vp, u32, vp, u32, vp, vp)
    k.CloseHandle.argtypes = (vp,)
    k.FindFirstVolumeW.argtypes, k.FindFirstVolumeW.restype = (vp, u32), vp
    k.FindNextVolumeW.argtypes = (vp, vp, u32)
    k.FindVolumeClose.argtypes = (vp,)
    k.GetVolumePathNamesForVolumeNameW.argtypes = (ws, vp, u32, vp)
    k.WaitForSingleObject.argtypes = (vp, u32)
    k.GetExitCodeProcess.argtypes = (vp, vp)
    return k


def _open(k, path, access=0):
    h = k.CreateFileW(path, access, 3, None, 3, 0, None)
    return None if h in (None, INVALID) else h


def _ioctl(k, h, code, inp=b"", size=1024):
    out, got = ctypes.create_string_buffer(size), ctypes.c_uint32()
    ok = k.DeviceIoControl(h, code, inp or None, len(inp), out, size, ctypes.byref(got), None)
    return out.raw[:got.value] if ok else None


def _volumes(k):
    """[(volume path without trailing backslash, disk number, mount point or '')]"""
    res, buf = [], ctypes.create_unicode_buffer(300)
    find = k.FindFirstVolumeW(buf, 300)
    if find in (None, INVALID):
        return res
    while True:
        name = buf.value
        h = _open(k, name.rstrip("\\"))
        if h:
            r = _ioctl(k, h, IOCTL_STORAGE_GET_DEVICE_NUMBER)
            k.CloseHandle(h)
            if r and len(r) >= 12:
                mnt = ctypes.create_unicode_buffer(1024)
                k.GetVolumePathNamesForVolumeNameW(name, mnt, 1024, None)
                res.append((name.rstrip("\\"), struct.unpack_from("<I", r, 4)[0], mnt.value))
        if not k.FindNextVolumeW(find, buf, 300):
            break
    k.FindVolumeClose(find)
    return res


def _describe(k, n):
    """Facts about \\\\.\\PhysicalDriveN, or None if it is absent, empty or not a memory card."""
    h = _open(k, rf"\\.\PhysicalDrive{n}")
    if not h:
        return None
    try:
        d = _ioctl(k, h, IOCTL_STORAGE_QUERY_PROPERTY, struct.pack("<III", 0, 0, 0), 4096)
        g = _ioctl(k, h, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX)
    finally:
        k.CloseHandle(h)
    if not d or len(d) < 32 or not g or len(g) < 32:
        return None

    def text(off):
        return d[off:].split(b"\0")[0].decode("ascii", "replace").strip() if 0 < off < len(d) else ""

    vendor, product, _rev, serial, bus = struct.unpack_from("<5I", d, 12)
    sector, size = struct.unpack_from("<Iq", g, 20)
    if not d[10] or bus not in BUSES or sector != SECTOR or size < MIN_SIZE:
        return None             # fixed disk, other kind of drive, or no card in the reader
    return {"disk": n, "size": size, "bus": BUSES[bus], "serial": text(serial),
            "name": f"{text(vendor)} {text(product)}".strip() or "SD card"}


def list_cards():
    """Removable USB/SD drives that have a card in them. Never the Windows drive."""
    k = _k32()
    vols = _volumes(k)
    win = os.environ.get("SystemDrive", "C:").upper()
    system = {n for _, n, m in vols if m.upper().startswith((win, "C:"))}
    cards = []
    for n in range(64):
        c = None if n in system else _describe(k, n)
        if c:
            c["drives"] = sorted(m.rstrip("\\") for _, d, m in vols if d == n and m)
            cards.append(c)
    return cards


def fingerprint(card) -> str:
    return json.dumps([card["disk"], card["size"], card["bus"], card["name"], card["serial"]])


# --------------------------------------------------------------------------------------
# doing it: the GUI side asks for admin rights, the elevated side writes
# --------------------------------------------------------------------------------------
def erase(expected: str, label: str) -> str:
    """Runs elevated. Returns the drive ("E:") of the freshly formatted card, or ''."""
    card = next((c for c in list_cards() if fingerprint(c) == expected), None)
    if not card:
        raise OSError("the card was removed or changed - nothing was erased")
    layout(card["size"])
    k = _k32()
    held = []
    try:
        for vol, n, mount in _volumes(k):
            if n != card["disk"]:
                continue
            h = _open(k, vol, GENERIC_RW)
            if not h:
                raise OSError("couldn't open the card. If it has a lock switch, slide it to unlocked")
            held.append(h)
            for _ in range(20):
                if _ioctl(k, h, FSCTL_LOCK_VOLUME) is not None:
                    break
                time.sleep(0.25)
            else:
                raise OSError(f"{mount.rstrip(chr(92)) or 'the card'} is in use. Close any windows or "
                              "programs using it and try again - nothing was erased")
        for h in held:
            _ioctl(k, h, FSCTL_DISMOUNT_VOLUME)
        with open(rf"\\.\PhysicalDrive{card['disk']}", "r+b", buffering=0) as f:
            write_fat32(f, card["size"], label)
    finally:
        for h in held:
            k.CloseHandle(h)
    h = _open(k, rf"\\.\PhysicalDrive{card['disk']}", GENERIC_RW)
    if h:
        _ioctl(k, h, IOCTL_DISK_UPDATE_PROPERTIES)
        k.CloseHandle(h)
    for _ in range(40):         # wait for Windows to notice the new partition
        for _, n, mount in _volumes(k):
            if n == card["disk"] and mount and os.path.isdir(mount):
                return mount.rstrip("\\")
        time.sleep(0.25)
    return ""


def format_card(card, label="REELDS") -> str:
    """Ask for admin rights and format `card` (from list_cards). Blocks; raises OSError."""
    class Info(ctypes.Structure):
        _fields_ = [("cbSize", ctypes.c_uint32), ("fMask", ctypes.c_uint32), ("hwnd", ctypes.c_void_p),
                    ("lpVerb", ctypes.c_wchar_p), ("lpFile", ctypes.c_wchar_p),
                    ("lpParameters", ctypes.c_wchar_p), ("lpDirectory", ctypes.c_wchar_p),
                    ("nShow", ctypes.c_int), ("hInstApp", ctypes.c_void_p), ("lpIDList", ctypes.c_void_p),
                    ("lpClass", ctypes.c_wchar_p), ("hkeyClass", ctypes.c_void_p),
                    ("dwHotKey", ctypes.c_uint32), ("hIcon", ctypes.c_void_p), ("hProcess", ctypes.c_void_p)]

    with tempfile.TemporaryDirectory() as td:
        result = Path(td) / "result.json"
        params = subprocess.list2cmdline([str(Path(__file__).resolve()), "--card", fingerprint(card),
                                          "--label", label, "--result", str(result)])
        info = Info(fMask=0x40, lpVerb="runas", lpFile=sys.executable, lpParameters=params, nShow=0)
        info.cbSize = ctypes.sizeof(info)
        shell = ctypes.WinDLL("shell32", use_last_error=True)
        if not shell.ShellExecuteExW(ctypes.byref(info)):
            if ctypes.get_last_error() == 1223:
                raise OSError("Windows permission was declined - nothing was erased")
            raise ctypes.WinError(ctypes.get_last_error())
        k = _k32()
        k.WaitForSingleObject(info.hProcess, 0xFFFFFFFF)
        k.CloseHandle(info.hProcess)
        try:
            r = json.loads(result.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            raise OSError("the formatter stopped unexpectedly - try again") from None
    if r.get("error"):
        raise OSError(r["error"])
    return r["drive"]


def main():
    ap = argparse.ArgumentParser(description="Used by the ReelDS window; lists cards when run on its own.")
    ap.add_argument("--card", help=argparse.SUPPRESS)
    ap.add_argument("--label", default="REELDS", help=argparse.SUPPRESS)
    ap.add_argument("--result", help=argparse.SUPPRESS)
    a = ap.parse_args()
    if not a.card:
        for c in list_cards():
            print(f"{c['size'] / 1e9:.0f} GB  {c['name']}  {' '.join(c['drives'])}")
        return
    try:
        r = {"drive": erase(a.card, a.label)}
    except Exception as exc:
        r = {"error": str(exc)}
    if a.result:
        Path(a.result).write_text(json.dumps(r), encoding="utf-8")
    sys.exit(1 if "error" in r else 0)


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Tests the installer on a PC, with simulated flash and power cuts.

  python boot/test/run.py <work directory> [firmware.zip of a *_remote build]

Needs Visual Studio's C compiler, and a build of promicro_sx1262_remote first,
for LittleFS. The work directory is filled with test images.
"""

import concurrent.futures
import hashlib
import os
import random
import re
import struct
import subprocess
import sys
import time
import zipfile
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
LFS = os.path.join(ROOT, ".pio", "libdeps", "promicro_sx1262_remote", "Adafruit SPIFlash", "src", "littlefs")
VCVARS = r"C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat"
BOARD = "test-board"
JOBS = min(8, max(1, (os.cpu_count() or 2) // 2))


def image(body, board=BOARD, layout=1, size=None, version="test"):
    head = struct.pack("<4sII32s32s", b"RRPI", layout, 256 + len(body) if size is None else size, board.encode(), version.encode())
    head += b"\xff" * (224 - len(head))
    return head + hashlib.sha256(head + body).digest() + body


def body(seed, size):
    """Something like code: part repeats, part does not."""
    r = random.Random(seed)
    out = bytearray()
    while len(out) < size:
        if out and r.random() < 0.6:
            at = r.randrange(len(out))
            out += out[at:at + r.randrange(4, 60)]
        else:
            out += r.randbytes(r.randrange(1, 24))
    return bytes(out[:size])


def write(path, data):
    with open(path, "wb") as f:
        f.write(data)


def images(where, new, old):
    os.makedirs(where, exist_ok=True)
    write(os.path.join(where, "new.bin"), new)
    write(os.path.join(where, "new.z"), zlib.compress(new, 9))
    write(os.path.join(where, "old.bin"), old)
    write(os.path.join(where, "other.bin"), image(body(3, 21000)))


def compile_it(work):
    sources = [os.path.join(ROOT, "boot", n) for n in ("install.c", "inflate.c", "sha256.c", "files.c")]
    sources += [os.path.join(HERE, "simulate.c"), os.path.join(LFS, "lfs.c"), os.path.join(LFS, "lfs_util.c")]
    args = ["cl", "/nologo", "/std:c11", "/W3", "/wd4996", "/wd4244", "/wd4267", "/wd4146", "/DLFS_NO_INTRINSICS", "/DLFS_NO_ASSERT",
            "/DRRPTR_START=0x2C000u", '/DBOOT_BOARD=\\"%s\\"' % BOARD, "/DEXTERNAL_SIZE=0x400000", "/I" + os.path.join(ROOT, "boot"), "/I" + LFS]
    for name, flags in (("simulate", ["/O2"]), ("simulate_asan", ["/Od", "/Zi", "/fsanitize=address"])):
        where = os.path.join(work, name)
        os.makedirs(where, exist_ok=True)
        bat = os.path.join(where, "build.bat")
        with open(bat, "w") as f:
            f.write('@call "%s" >nul 2>nul\n@cd /d "%s"\n' % (VCVARS, where))
            # The memory checker's library, which its programs need beside them
            f.write('@copy /y "%VCToolsInstallDir%bin\\Hostx64\\x64\\clang_rt.asan_dynamic-x86_64.dll" . >nul\n')
            f.write(" ".join(a if a.startswith("/DBOOT") else '"%s"' % a for a in args + flags + sources) + " /Fe:%s.exe\n" % name)
        done = subprocess.run(["cmd", "/c", bat], capture_output=True, text=True)
        if done.returncode:
            sys.exit(done.stdout + done.stderr)
        for line in done.stdout.splitlines():
            if "warning" in line:
                print("  " + line)
    return os.path.join(work, "simulate", "simulate.exe"), os.path.join(work, "simulate_asan", "simulate_asan.exe")


def main():
    work = os.path.abspath(sys.argv[1])
    os.makedirs(work, exist_ok=True)
    fast, asan = compile_it(work)
    small = os.path.join(work, "small")
    images(small, image(body(1, 23000)), image(body(2, 26500)))
    b = body(4, 9000)
    for name, bad in (("bad_board", image(b, board="another board")), ("bad_layout", image(b, layout=2)),
                      ("bad_size", image(b, size=0xEA000)), ("bad_length", image(b, size=8000))):
        write(os.path.join(small, name + ".bin"), bad)
        write(os.path.join(small, name + ".z"), zlib.compress(bad, 9))

    runs = [("faults", [asan, "faults"], small)]
    runs += [("cuts %d" % i, [fast, "cuts", str(i + 1), str(JOBS)], small) for i in range(JOBS)]
    # Images that differ in a few pages only, so the pages after a cut may be right already
    alike = os.path.join(work, "alike")
    some = bytearray(body(7, 30000))
    was = bytes(some)
    some[9000:9040] = body(8, 40)
    some[17000:17004] = b"abcd"
    images(alike, image(bytes(some)), image(was))
    runs += [("alike %d" % i, [fast, "cuts", str(i + 1), "4"], alike) for i in range(4)]
    runs += [("storm %d" % i, [fast, "storm", str(i + 1), "200"], small) for i in range(4)]
    runs += [("storm, checked", [asan, "storm", "99", "20"], small)]
    runs += [("bad reads %d" % i, [asan, "noise", str(i + 1), "40"], small) for i in range(4)]

    if len(sys.argv) > 2:
        with zipfile.ZipFile(sys.argv[2]) as z:
            firmware = z.read("firmware.bin")[0x6000:]
        if firmware[:4] == b"RRPI":
            firmware = firmware[256:]
        real = os.path.join(work, "real")
        older = bytearray(firmware)       # the same code moved a little, as another version would be
        older[5000:5000] = body(5, 1234)
        images(real, image(firmware), image(bytes(older[:len(firmware) - 3000])))
        runs += [("real image %d" % i, [fast, "real", str(i + 1), "40"], real) for i in range(4)]

    # Unpacking, against Python's own zlib
    packs = os.path.join(work, "packs")
    os.makedirs(packs, exist_ok=True)
    plain = {"empty": b"", "one": b"x", "zeros": bytes(200000), "random": random.Random(1).randbytes(100000), "code": body(6, 300000),
             "window": random.Random(2).randbytes(32768) * 4}
    for name, data in plain.items():
        for level in (0, 1, 6, 9):
            for strategy in (zlib.Z_DEFAULT_STRATEGY, zlib.Z_FIXED, zlib.Z_HUFFMAN_ONLY):
                c = zlib.compressobj(level, zlib.DEFLATED, 15, 8, strategy)
                path = os.path.join(packs, "%s_%d_%d" % (name, level, strategy))
                write(path, c.compress(data) + c.flush())
                done = subprocess.run([fast, "unpack", path, path + ".out"])
                with open(path + ".out", "rb") as f:
                    if done.returncode or f.read() != data:
                        sys.exit("FAILED unpacking " + path)
    print("  unpacking: %d streams right" % (len(plain) * 12))
    runs += [("damaged streams %d" % s, [asan, "fuzz", os.path.join(packs, "code_9_%d" % s), "3000"], packs) for s in (0, 4)]

    failed = 0
    with concurrent.futures.ThreadPoolExecutor(JOBS) as pool:
        def run(job):
            began = time.time()
            done = subprocess.run(job[1], cwd=job[2], capture_output=True, text=True, errors="replace")
            return job[0], done, time.time() - began
        for name, done, took in pool.map(run, runs):
            good = done.returncode == 0
            failed += not good
            print("%s %-18s %5.1f s  %s" % ("ok    " if good else "FAILED", name, took, done.stdout.strip().replace("\n", "\n" + " " * 36)))
            if not good:
                print(done.stderr[-3000:])
    sys.exit("%d FAILED" % failed if failed else None)


if __name__ == "__main__":
    main()

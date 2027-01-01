# For a build that can take a firmware update over LoRa: moves Rrptr up by 16 KB
# and puts the boot part (boot/) in front of it.
#
#   SoftDevice | boot part, 16 KB | header, 256 bytes | Rrptr ... up to 0xEA000
#
# firmware.hex, and so firmware.zip and a .uf2 made from it, hold all of it. A
# remote update is the header and Rrptr (tools/rrptrupdate.py cuts them out of
# firmware.zip). Rrptr is linked with the core's own linker script, with only the
# addresses changed.
#
# -DBOOT_TEST_CUTS in PLATFORMIO_BUILD_FLAGS makes a boot part that resets itself
# at random while it installs, for bench tests. -DBOOT_TEST_LOG makes one that only
# writes down how far it was at each start, for pulling the power by hand.

import glob
import hashlib
import os
import re
import struct
import subprocess

Import("env")

BOOT_SIZE = 0x4000
RRPTR_END = 0xEA000
HEADER_SIZE, HEADER_SHA_AT = 256, 224              # boot/image.h
HEADER_MAGIC, HEADER_LAYOUT = b"RRPI", 1

board = env.BoardConfig()
build_dir = env.subst("$BUILD_DIR")
project_dir = env.subst("$PROJECT_DIR")
boot_dir = os.path.join(project_dir, "boot")
packages = env.PioPlatform()
core_dir = packages.get_package_dir("framework-arduinoadafruitnrf52")
lfs_dir = os.path.join(env.subst("$PROJECT_LIBDEPS_DIR"), env.subst("$PIOENV"), "Adafruit SPIFlash", "src", "littlefs")
variant_dir = os.path.join(project_dir, "variants", env.GetProjectOption("custom_variant"))

# ─── Rrptr's linker script ──────────────────────────────────
with open(os.path.join(core_dir, "cores", "nRF5", "linker", board.get("build.arduino.ldscript"))) as f:
    script = f.read()
memory = re.compile(r"ORIGIN = (0x[0-9A-Fa-f]+), LENGTH = 0xED000 - \1")
found = memory.findall(script)
if len(found) != 1:
    raise SystemExit("boot_part.py: the core's linker script is not as expected")
boot_start = int(found[0], 16)
rrptr_start = boot_start + BOOT_SIZE
code_start = rrptr_start + HEADER_SIZE
script = memory.sub("ORIGIN = 0x%X, LENGTH = 0x%X - 0x%X" % (code_start, RRPTR_END, code_start), script)

os.makedirs(build_dir, exist_ok=True)
ldscript = os.path.join(build_dir, "rrptr.ld").replace("\\", "/")
old = open(ldscript).read() if os.path.exists(ldscript) else None
if script != old:
    with open(ldscript, "w") as f:
        f.write(script)
board.update("build.arduino.ldscript", ldscript)
board.update("upload.maximum_size", RRPTR_END - code_start)
env.Append(CPPDEFINES=[("RRPTR_IMAGE_AT", "0x%Xu" % rrptr_start)])


def run(*command):
    subprocess.check_call(command, env=env["ENV"])


def define(name):
    """The text of a -D string, as scripts/version.py sets them."""
    for item in env.get("CPPDEFINES", []):
        if isinstance(item, (tuple, list)) and item[0] == name:
            return str(item[1]).strip("\\\"")
    return ""


# ─── The boot part ──────────────────────────────────────────
def build_boot():
    with open(os.path.join(variant_dir, "board_config.h")) as f:
        name = re.search(r'#define BOARD_NAME\s+"([^"]+)"', f.read()).group(1)
    elf = os.path.join(build_dir, "boot.elf")
    image = os.path.join(build_dir, "boot.bin")
    nordic = os.path.join(core_dir, "cores", "nRF5", "nordic", "nrfx", "mdk")
    cmsis = os.path.join(packages.get_package_dir("framework-cmsis"), "CMSIS", "Core", "Include")
    flags = os.environ.get("PLATFORMIO_BUILD_FLAGS", "").split()
    cuts = "-DBOOT_TEST_CUTS" in flags
    bench = [f for f in ("-DBOOT_TEST_CUTS", "-DBOOT_TEST_LOG") if f in flags]
    common = ["arm-none-eabi-gcc", "-mcpu=cortex-m4", "-mthumb", "-std=gnu11", "-Os", "-g", "-ffunction-sections", "-fdata-sections",
              "-DNRF52840_XXAA", "-DLFS_NO_ASSERT", "-DLFS_NO_MALLOC", *bench,
              "-DBOOT_START=0x%Xu" % boot_start, "-DRRPTR_START=0x%Xu" % rrptr_start, '-DBOOT_BOARD="%s"' % name,
              "-I" + boot_dir, "-I" + variant_dir, "-isystem", lfs_dir, "-isystem", nordic, "-isystem", cmsis]
    objects = []
    for source in sorted(glob.glob(os.path.join(boot_dir, "*.c"))) + [os.path.join(lfs_dir, n) for n in ("lfs.c", "lfs_util.c")]:
        objects.append(os.path.join(build_dir, "boot_" + os.path.basename(source) + ".o"))
        strict = ["-Wall", "-Wextra", "-Werror"] if source.startswith(boot_dir) else ["-w"]
        run(*common, *strict, "-c", source, "-o", objects[-1])
    run("arm-none-eabi-gcc", "-mcpu=cortex-m4", "-mthumb", "-nostartfiles", "--specs=nano.specs", "-Wl,--gc-sections",
        "-T", os.path.join(boot_dir, "boot.ld"), "-Wl,--defsym=BOOT_START=0x%X" % boot_start, "-Wl,--defsym=RRPTR_START=0x%X" % rrptr_start,
        *objects, "-o", elf)
    run("arm-none-eabi-objcopy", "-O", "binary", elf, image)
    with open(image, "rb") as f:
        data = f.read()
    print("Boot part: %d of %d bytes%s" % (len(data), BOOT_SIZE, ", WITH RANDOM RESETS FOR BENCH TESTS" if cuts else ""))
    # Filled up to Rrptr, so nothing of an older firmware is left in between
    return data + b"\xff" * (BOOT_SIZE - len(data)), name


def intel_hex(address, data):
    def record(kind, at, content):
        line = bytes([len(content), at >> 8 & 0xFF, at & 0xFF, kind]) + content
        return ":%s%02X\n" % (line.hex().upper(), -sum(line) & 0xFF)
    for i in range(0, len(data), 16):
        at = address + i
        if i == 0 or at & 0xFFFF == 0:
            yield record(4, 0, struct.pack(">H", at >> 16))
        yield record(0, at & 0xFFFF, data[i:i + 16])
    yield record(1, 0, b"")


def join(target, source, env):
    boot, name = build_boot()
    path = str(target[0])
    plain = os.path.join(build_dir, "rrptr.bin")
    run("arm-none-eabi-objcopy", "-O", "binary", os.path.join(build_dir, env.subst("${PROGNAME}.elf")), plain)
    with open(plain, "rb") as f:
        code = f.read()
    code += b"\xff" * (-len(code) % 4)
    version = "%s (%s)" % (define("RRPTR_VERSION"), define("RRPTR_GIT_HASH"))
    header = struct.pack("<4sII32s32s", HEADER_MAGIC, HEADER_LAYOUT, HEADER_SIZE + len(code), name.encode(), version.encode())
    header += b"\xff" * (HEADER_SHA_AT - len(header))
    header += hashlib.sha256(header + code).digest()
    with open(path, "w") as f:
        f.writelines(intel_hex(boot_start, boot + header + code))


image = "$BUILD_DIR/${PROGNAME}.hex"
# By its full name here, as PROGNAME is not set yet when this runs. Without this a
# change in boot/ alone would leave the old boot part in the firmware.
env.Depends("$BUILD_DIR/firmware.hex", glob.glob(os.path.join(boot_dir, "*.[chl]*")) + [os.path.join(project_dir, "scripts", "boot_part.py"),
            os.path.join(variant_dir, "board_config.h"), env.Value(os.environ.get("PLATFORMIO_BUILD_FLAGS", ""))])
env.AddPostAction(image, join)

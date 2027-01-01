# For a build that can take a firmware update over LoRa: moves Rrptr up by 24 KB
# and puts the boot part (boot/) in front of it.
#
#   SoftDevice | boot part, 24 KB | Rrptr ... up to 0xEA000
#
# firmware.hex, and so firmware.zip and a .uf2 made from it, hold both parts.
# Rrptr is linked with the core's own linker script, with only the addresses
# changed.

import os
import re
import subprocess

Import("env")

BOOT_SIZE = 0x6000
RRPTR_END = 0xEA000

board = env.BoardConfig()
build_dir = env.subst("$BUILD_DIR")
boot_dir = os.path.join(env.subst("$PROJECT_DIR"), "boot")
core_dir = env.PioPlatform().get_package_dir("framework-arduinoadafruitnrf52")

# ─── Rrptr's linker script ──────────────────────────────────
with open(os.path.join(core_dir, "cores", "nRF5", "linker", board.get("build.arduino.ldscript"))) as f:
    script = f.read()
memory = re.compile(r"ORIGIN = (0x[0-9A-Fa-f]+), LENGTH = 0xED000 - \1")
found = memory.findall(script)
if len(found) != 1:
    raise SystemExit("boot_part.py: the core's linker script is not as expected")
boot_start = int(found[0], 16)
rrptr_start = boot_start + BOOT_SIZE
script = memory.sub("ORIGIN = 0x%X, LENGTH = 0x%X - 0x%X" % (rrptr_start, RRPTR_END, rrptr_start), script)

os.makedirs(build_dir, exist_ok=True)
ldscript = os.path.join(build_dir, "rrptr.ld").replace("\\", "/")
old = open(ldscript).read() if os.path.exists(ldscript) else None
if script != old:
    with open(ldscript, "w") as f:
        f.write(script)
board.update("build.arduino.ldscript", ldscript)
board.update("upload.maximum_size", RRPTR_END - rrptr_start)


# ─── The boot part ──────────────────────────────────────────
def build_boot():
    elf = os.path.join(build_dir, "boot.elf")
    image = os.path.join(build_dir, "boot.hex")
    addresses = ["BOOT_START=0x%X" % boot_start, "RRPTR_START=0x%X" % rrptr_start]
    subprocess.check_call([
        "arm-none-eabi-gcc", "-mcpu=cortex-m4", "-mthumb", "-std=gnu11", "-Os", "-g",
        "-Wall", "-Wextra", "-Werror", "-ffreestanding", "-nostdlib",
        *["-D" + a for a in addresses],
        "-T", os.path.join(boot_dir, "boot.ld"), *["-Wl,--defsym=" + a for a in addresses],
        os.path.join(boot_dir, "boot.c"), "-o", elf,
    ], env=env["ENV"])
    subprocess.check_call(["arm-none-eabi-size", elf], env=env["ENV"])
    # Filled up to Rrptr, so nothing of an older firmware is left in between
    subprocess.check_call([
        "arm-none-eabi-objcopy", "-O", "ihex", "--gap-fill", "0xFF", "--pad-to", "0x%X" % rrptr_start, elf, image,
    ], env=env["ENV"])
    return image


def add_boot(target, source, env):
    with open(build_boot()) as f:
        boot = [line for line in f.read().split() if line[7:9] not in ("01", "03", "05")]  # no end or start address
    path = str(target[0])
    with open(path) as f:
        rrptr = f.read().split()
    with open(path, "w") as f:
        f.write("\n".join(boot + rrptr) + "\n")


image = "$BUILD_DIR/${PROGNAME}.hex"
env.Depends(image, [os.path.join(boot_dir, name) for name in ("boot.c", "boot.ld")] + [env.File("$PROJECT_DIR/scripts/boot_part.py")])
env.AddPostAction(image, add_boot)

# Counts the exception tables (.ARM.extab, about 30 KB) in the nRF52 image size.
# The platform leaves them out, so its flash percentage was too low and a build
# too large for the bootloader could pass.
#
# The limit itself is maximum_size in boards/*.json: from the end of the
# SoftDevice up to 0xEA000, as the Adafruit bootloader keeps the 40 KB above that
# and refuses a larger image. The linker script allows 12 KB more.

Import("env")

env.Replace(SIZEPROGREGEXP=r"^(?:\.text|\.data|\.rodata|\.text.align|\.ARM.exidx|\.ARM.extab)\s+(\d+).*")

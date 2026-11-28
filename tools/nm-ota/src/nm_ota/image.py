"""Read the chip out of an ESP application image header."""
import struct

from .errors import NmOtaError

# esp_chip_id_t, as in the image header (offset 12, u16 LE) and in src/Ota/OtaService.cpp
CHIP_IDS = {0: "esp32", 2: "esp32s2", 5: "esp32c3", 9: "esp32s3", 12: "esp32c2", 13: "esp32c6",
            16: "esp32h2", 18: "esp32p4"}


def chip_of(binary):
    if len(binary) < 16 or binary[0] != 0xE9:
        raise NmOtaError("not an ESP application image (missing 0xE9 magic); is this the app firmware.bin, "
                         "not a merged or bootloader image?")
    chip_id, = struct.unpack_from("<H", binary, 12)
    if chip_id not in CHIP_IDS:
        raise NmOtaError("unknown chip id %d in the image header; pass --chip" % chip_id)
    return CHIP_IDS[chip_id]

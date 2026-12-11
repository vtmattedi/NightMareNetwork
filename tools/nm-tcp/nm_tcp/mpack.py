"""Just enough MessagePack to write a manifest: nil, bool, int, str and array."""
from __future__ import annotations

import struct


def pack(value) -> bytes:
    if value is None:
        return b"\xc0"
    if value is True:
        return b"\xc3"
    if value is False:
        return b"\xc2"
    if isinstance(value, int):
        return _int(value)
    if isinstance(value, str):
        data = value.encode()
        size = len(data)
        if size < 32:
            return bytes([0xA0 | size]) + data
        if size < 0x100:
            return struct.pack(">BB", 0xD9, size) + data
        if size < 0x10000:
            return struct.pack(">BH", 0xDA, size) + data
        return struct.pack(">BI", 0xDB, size) + data
    if isinstance(value, (list, tuple)):
        size = len(value)
        if size < 16:
            head = bytes([0x90 | size])
        elif size < 0x10000:
            head = struct.pack(">BH", 0xDC, size)
        else:
            head = struct.pack(">BI", 0xDD, size)
        return head + b"".join(pack(item) for item in value)
    raise TypeError(f"cannot pack {type(value).__name__}")


def _int(value: int) -> bytes:
    if 0 <= value < 0x80:
        return bytes([value])
    if -32 <= value < 0:
        return struct.pack("b", value)
    if value >= 0:
        for limit, code, form in ((0x100, 0xCC, "B"), (0x10000, 0xCD, "H"),
                                  (0x100000000, 0xCE, "I"), (1 << 64, 0xCF, "Q")):
            if value < limit:
                return struct.pack(">B" + form, code, value)
    else:
        for limit, code, form in ((0x80, 0xD0, "b"), (0x8000, 0xD1, "h"),
                                  (0x80000000, 0xD2, "i"), (1 << 63, 0xD3, "q")):
            if value >= -limit:
                return struct.pack(">B" + form, code, value)
    raise OverflowError("integer does not fit in MessagePack")

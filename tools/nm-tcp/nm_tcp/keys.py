"""Reads the network key out of a firmware header such as creds.h.

Nothing here puts any part of the key into an error message.
"""
from __future__ import annotations

import re
from pathlib import Path

from .protocol import check_key

MACRO = "NM_ESPNOW_PSK"

_LITERAL = r'"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\''
_COMMENT_OR_LITERAL = re.compile(rf"(//[^\n]*|/\*.*?\*/)|({_LITERAL})", re.S)
_ESCAPE = re.compile(r"\\(x[0-9A-Fa-f]+|[0-7]{1,3}|.)")
_SIMPLE = {"n": 10, "r": 13, "t": 9, "a": 7, "b": 8, "f": 12, "v": 11,
           "\\": 92, '"': 34, "'": 39, "?": 63}


class KeyHeaderError(ValueError):
    pass


def _unescape(body: str) -> bytes:
    out = bytearray()
    position = 0
    for match in _ESCAPE.finditer(body):
        out += body[position:match.start()].encode()
        code = match.group(1)
        if code[0] == "x" and len(code) > 1:
            value = int(code[1:], 16)
        elif code[0] in "01234567":
            value = int(code, 8)
        elif code in _SIMPLE:
            value = _SIMPLE[code]
        else:
            raise KeyHeaderError(f"{MACRO} has an escape this tool does not understand")
        if value > 255:
            raise KeyHeaderError(f"{MACRO} has an escape larger than one byte")
        out.append(value)
        position = match.end()
    out += body[position:].encode()
    return bytes(out)


def _byte(item: str) -> int:
    if len(item) >= 3 and item[0] == item[-1] == "'":
        decoded = _unescape(item[1:-1])
        if len(decoded) == 1:
            return decoded[0]
    else:
        number = re.fullmatch(r"(0[xX][0-9A-Fa-f]+|0[bB][01]+|\d+)[uU]?", item)
        if number:
            digits = number.group(1)
            octal = len(digits) > 1 and digits[0] == "0" and digits[1].isdigit()
            value = int(digits, 8 if octal else 0)
            if value <= 255:
                return value
    raise KeyHeaderError(f"{MACRO} has a list item that is not a byte")


def parse_key(source: str) -> bytes:
    """The key as the firmware sees it.

    The gateway does `static const uint8_t psk[] = NM_ESPNOW_PSK;` and uses
    `sizeof(psk) - 1` bytes. For a string literal that drops the terminator; for
    a brace list it drops the last item, whatever it is.
    """
    text = source.replace("\r\n", "\n").replace("\\\n", " ")
    text = _COMMENT_OR_LITERAL.sub(lambda m: " " if m.group(1) else m.group(2), text)
    found = re.findall(rf"^[ \t]*#[ \t]*define[ \t]+{MACRO}\b(.*)$", text, re.M)
    values = {value.strip() for value in found}
    if not values:
        raise KeyHeaderError(f"{MACRO} is not defined in this header")
    if len(values) > 1:
        raise KeyHeaderError(f"{MACRO} is defined more than once, with different values")
    value = values.pop()

    if value.startswith("{") and value.endswith("}"):
        items = re.findall(rf"{_LITERAL}|[^,\s]+", value[1:-1])
        array = bytes(_byte(item) for item in items)
    elif re.fullmatch(rf'(?:"(?:\\.|[^"\\])*"\s*)+', value):
        parts = re.findall(r'"((?:\\.|[^"\\])*)"', value)
        array = b"".join(_unescape(part) for part in parts) + b"\0"
    else:
        raise KeyHeaderError(f"{MACRO} is neither a string literal nor a list of bytes")
    return check_key(array[:-1])


def key_from_header(path) -> bytes:
    try:
        source = Path(path).read_text(encoding="utf-8-sig", errors="surrogateescape")
    except OSError as error:
        raise KeyHeaderError(f"cannot read {path}: {error.strerror}") from None
    return parse_key(source)

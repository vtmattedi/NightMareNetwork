#!/usr/bin/env python3
"""Writes tcp-vectors.json. Needs the `cryptography` package.

Every TCP link implementation must reproduce these bytes.
`--check` verifies the committed file instead of writing it.
"""
import hashlib
import hmac
import json
import struct
import sys
from pathlib import Path

from cryptography.hazmat.primitives.ciphers.aead import AESGCM

KEY = b"example-network-key-32-bytes-ok!"
NAMESPACE = b"home"
CLIENT_ID = bytes.fromhex("48e7299feb48")
GATEWAY_ID = bytes.fromhex("14c19f2d8480")
CLIENT_NONCE = 0x0102030405060708
GATEWAY_NONCE = 0x1112131415161718
VERSION = 0x21  # TCP framing, NM protocol 1
CID = 7

CONNECT, CHALLENGE, AUTH, CONNACK, DISCONNECT = 1, 2, 3, 4, 5
PING, PONG, SUBSCRIBE, MESSAGE, LAST_WILL, ACK = 6, 7, 8, 10, 11, 12
UP, DOWN = "to_gateway", "to_node"


def digest(label):
    context = bytes([len(NAMESPACE)]) + NAMESPACE + CLIENT_ID + GATEWAY_ID
    context += struct.pack("<QQ", CLIENT_NONCE, GATEWAY_NONCE)
    return hmac.new(KEY, label + context, hashlib.sha256).digest()


PROOF = digest(b"NM-AUTH")[:16]
KEYS = {UP: digest(b"NM-TCP-UP"), DOWN: digest(b"NM-TCP-DOWN")}


def header(kind, message_id, cid, size):
    return struct.pack("<HBBHBBH", message_id, VERSION, kind, cid, 0, 1, size)


def message(topic, payload, retained):
    return struct.pack("<BB", 1 if retained else 0, len(topic)) + topic + payload


def build():
    sequence = {UP: 0, DOWN: 0}
    steps = []

    def plain(name, direction, kind, message_id, data):
        body = header(kind, message_id, 0, len(data)) + data
        wire = struct.pack("<H", len(body)) + body
        steps.append({"name": name, "direction": direction, "encrypted": False,
                      "type": kind, "message_id": message_id, "cid": 0,
                      "data": data.hex(), "wire": wire.hex()})

    def sealed(name, direction, kind, message_id, data):
        head = header(kind, message_id, CID, len(data))
        length = struct.pack("<H", len(head) + len(data) + 16)
        seq = sequence[direction]
        sequence[direction] += 1
        nonce = struct.pack("<Q", seq) + bytes(4)
        boxed = AESGCM(KEYS[direction]).encrypt(nonce, data, length + head)
        steps.append({"name": name, "direction": direction, "encrypted": True,
                      "seq": seq, "type": kind, "message_id": message_id, "cid": CID,
                      "data": data.hex(), "wire": (length + head + boxed).hex()})

    ns_tag = hashlib.sha256(NAMESPACE).digest()[:4]
    node = b"ESP-NM-48E7299FEB48"
    plain("CONNECT", UP, CONNECT, 1, struct.pack("<QH", CLIENT_NONCE, 0) + ns_tag + CLIENT_ID)
    plain("CHALLENGE", DOWN, CHALLENGE, 1, struct.pack("<Q", GATEWAY_NONCE) + GATEWAY_ID)
    plain("AUTH", UP, AUTH, 2, PROOF)
    sealed("CONNACK", DOWN, CONNACK, 2, struct.pack("<HI", 0, 15000))
    sealed("LAST_WILL", UP, LAST_WILL, 3,
           message(node + b"/status", b'{"address":"ESP-NM-48E7299FEB48","online":false}', True))
    sealed("ACK", DOWN, ACK, 3, b"")
    sealed("SUBSCRIBE", UP, SUBSCRIBE, 4, node + b"/resource/+/set")
    sealed("ACK_SUBSCRIBE", DOWN, ACK, 4, b"")
    sealed("MESSAGE_UP", UP, MESSAGE, 5,
           message(node + b"/resource/led:power/state", b"true", True))
    sealed("MESSAGE_DOWN", DOWN, MESSAGE, 6,
           message(node + b"/resource/led:power/set", b"false", False))
    sealed("PING", UP, PING, 7, b"")
    sealed("PONG", DOWN, PONG, 7, b"")
    sealed("DISCONNECT", UP, DISCONNECT, 8, b"")

    return {
        "key_ascii": KEY.decode(), "namespace": NAMESPACE.decode(),
        "client_id": CLIENT_ID.hex(), "gateway_id": GATEWAY_ID.hex(),
        "client_nonce": f"{CLIENT_NONCE:016x}", "gateway_nonce": f"{GATEWAY_NONCE:016x}",
        "cid": CID, "ns_tag": ns_tag.hex(), "proof": PROOF.hex(),
        "key_up": KEYS[UP].hex(), "key_down": KEYS[DOWN].hex(),
        "steps": steps,
    }


if __name__ == "__main__":
    target = Path(__file__).with_name("tcp-vectors.json")
    text = json.dumps(build(), indent=2) + "\n"
    if "--check" in sys.argv:
        if target.read_text(encoding="utf-8").replace("\r\n", "\n") != text:
            sys.exit("tcp-vectors.json does not match")
        print("tcp vectors ok")
    else:
        target.write_text(text, encoding="utf-8", newline="\n")
        print("wrote", target.name)

#!/usr/bin/env python3
"""Writes session-vectors.json. Needs the `cryptography` package.

Every implementation of links/session.md must reproduce these bytes: `frame` is what
ESP-NOW sends as one packet, and `wire` the same frame on TCP, with its length in front.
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
PLAIN, SEALED = 0x01, 0x31  # high digit: 0 readable, 3 encrypted; low digit: NM protocol 1
CID = 7

CONNECT, CHALLENGE, AUTH, CONNACK, DISCONNECT = 1, 2, 3, 4, 5
PING, PONG, SUBSCRIBE, MESSAGE, LAST_WILL, ACK = 6, 7, 8, 10, 11, 12
UP, DOWN = "to_gateway", "to_node"


def digest(label):
    context = bytes([len(NAMESPACE)]) + NAMESPACE + CLIENT_ID + GATEWAY_ID
    context += struct.pack("<QQ", CLIENT_NONCE, GATEWAY_NONCE)
    return hmac.new(KEY, label + context, hashlib.sha256).digest()


PROOF = digest(b"NM-AUTH")[:16]
KEYS = {UP: digest(b"NM-UP"), DOWN: digest(b"NM-DOWN")}
CAPABILITY_SEALED = 4


def header(version, kind, message_id, cid, size):
    return struct.pack("<HBBHBBH", message_id, version, kind, cid, 0, 1, size)


def message(topic, payload, retained):
    return struct.pack("<BB", 1 if retained else 0, len(topic)) + topic + payload


def build():
    counter = {UP: 1, DOWN: 1}
    steps = []

    def plain(name, direction, kind, message_id, data):
        body = header(PLAIN, kind, message_id, 0, len(data)) + data
        wire = struct.pack("<H", len(body)) + body
        steps.append({"name": name, "direction": direction, "encrypted": False,
                      "type": kind, "message_id": message_id, "cid": 0,
                      "data": data.hex(), "frame": body.hex(), "wire": wire.hex()})

    def sealed(name, direction, kind, message_id, data):
        number = counter[direction]
        counter[direction] += 1
        head = header(SEALED, kind, message_id, CID, 4 + len(data) + 16)
        nonce = struct.pack("<I", number) + bytes(8)
        body = head + struct.pack("<I", number) + AESGCM(KEYS[direction]).encrypt(nonce, data, head)
        steps.append({"name": name, "direction": direction, "encrypted": True,
                      "counter": number, "type": kind, "message_id": message_id, "cid": CID,
                      "data": data.hex(), "frame": body.hex(),
                      "wire": (struct.pack("<H", len(body)) + body).hex()})

    ns_tag = hashlib.sha256(NAMESPACE).digest()[:4]
    node = b"ESP-NM-48E7299FEB48"
    plain("CONNECT", UP, CONNECT, 1, struct.pack("<QH", CLIENT_NONCE, CAPABILITY_SEALED) + ns_tag + CLIENT_ID)
    plain("CHALLENGE", DOWN, CHALLENGE, 1, struct.pack("<Q", GATEWAY_NONCE) + GATEWAY_ID)
    plain("AUTH", UP, AUTH, 2, PROOF)
    sealed("CONNACK", DOWN, CONNACK, 2, struct.pack("<HI", CAPABILITY_SEALED, 15000))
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
    sealed("GOODBYE", DOWN, DISCONNECT, 8, struct.pack("<BH", 2, 3))

    return {
        "key_ascii": KEY.decode(), "namespace": NAMESPACE.decode(),
        "client_id": CLIENT_ID.hex(), "gateway_id": GATEWAY_ID.hex(),
        "client_nonce": f"{CLIENT_NONCE:016x}", "gateway_nonce": f"{GATEWAY_NONCE:016x}",
        "cid": CID, "ns_tag": ns_tag.hex(), "proof": PROOF.hex(),
        "key_up": KEYS[UP].hex(), "key_down": KEYS[DOWN].hex(),
        "steps": steps,
    }


if __name__ == "__main__":
    target = Path(__file__).with_name("session-vectors.json")
    text = json.dumps(build(), indent=2) + "\n"
    if "--check" in sys.argv:
        if target.read_text(encoding="utf-8").replace("\r\n", "\n") != text:
            sys.exit("session-vectors.json does not match")
        print("session vectors ok")
    else:
        target.write_text(text, encoding="utf-8", newline="\n")
        print("wrote", target.name)

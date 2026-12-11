"""Command line: python -m nm_tcp {pub,sub,node,gateway} ..."""
from __future__ import annotations

import argparse
import logging
import os
import sys
import time
from pathlib import Path

from . import protocol as p
from .client import Client, Message
from .gateway import FakeGateway
from .keys import key_from_header
from .node import LightNode


def read_key(args) -> bytes:
    if args.key_header:
        return key_from_header(args.key_header)
    text = args.key or os.environ.get("NM_TCP_KEY")
    if not text:
        raise ValueError("give the network key: --key-header <creds.h>, --key, or NM_TCP_KEY")
    return p.check_key(text.encode())


def parse_client_id(text: str) -> bytes:
    value = bytes.fromhex(text.replace(":", "").replace("-", ""))
    if len(value) != 6:
        raise argparse.ArgumentTypeError("a client id is 12 hex digits")
    return value


def stored_client_id(path: Path) -> bytes:
    """A node keeps its id across restarts."""
    if path.exists():
        return parse_client_id(path.read_text().strip())
    value = bytes([0x02]) + os.urandom(5)
    path.write_text(value.hex() + "\n")
    return value


def build_parser() -> argparse.ArgumentParser:
    common = argparse.ArgumentParser(add_help=False)
    common.add_argument("--port", type=int, default=p.PORT)
    common.add_argument("--namespace", default="home", help='"" for none (default: home)')
    common.add_argument("--key", help="network key as text (or set NM_TCP_KEY)")
    common.add_argument("--key-header", help="creds.h that defines NM_ESPNOW_PSK")
    common.add_argument("-v", "--verbose", action="store_true")
    link = argparse.ArgumentParser(add_help=False, parents=[common])
    link.add_argument("--host", default="127.0.0.1", help="gateway address (default: 127.0.0.1)")
    link.add_argument("--client-id", type=parse_client_id, help="12 hex digits")

    parser = argparse.ArgumentParser(prog="python -m nm_tcp", description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)

    pub = commands.add_parser("pub", parents=[link], help="publish one message")
    pub.add_argument("topic")
    pub.add_argument("payload", nargs="?", default="")
    pub.add_argument("--retain", action="store_true")

    sub = commands.add_parser("sub", parents=[link], help="print messages until Ctrl+C")
    sub.add_argument("filters", nargs="+")

    node = commands.add_parser("node", parents=[link], help="run a test light as an NMNW node")
    node.add_argument("--address", help="node address (default: TCP-NM-<client id>)")
    node.add_argument("--name", default="TCP test light")
    node.add_argument("--gateway-address", help="the gateway's node address, for via.gateway")
    node.add_argument("--id-file", default="nm-node.id", help="where the client id is kept")

    gateway = commands.add_parser("gateway", parents=[common], help="run the fake gateway")
    gateway.add_argument("--listen", default="127.0.0.1",
                         help="address to listen on; 0.0.0.0 for the whole network")
    return parser


def run_pub(args, key: bytes) -> None:
    with Client(args.host, key, args.namespace, args.port, args.client_id, reconnect=False) as client:
        client.publish(args.topic, args.payload, retain=args.retain)
        client.ping()  # the gateway has it once it answers


def show(message: Message) -> None:
    mark = " (retained)" if message.retained else ""
    try:
        body = message.payload.decode()
    except UnicodeDecodeError:
        body = "0x" + message.payload.hex()
    print(f"{message.topic}{mark} {body}", flush=True)


def run_sub(args, key: bytes) -> None:
    client = Client(args.host, key, args.namespace, args.port, args.client_id,
                    on_disconnect=lambda reason: print(f"disconnected: {reason}", file=sys.stderr))
    for topic_filter in args.filters:
        client.subscribe(topic_filter, show)
    client.connect()
    try:
        wait_forever()
    finally:
        client.disconnect()


def run_node(args, key: bytes) -> None:
    client_id = args.client_id or stored_client_id(Path(args.id_file))
    client = Client(args.host, key, args.namespace, args.port, client_id,
                    on_disconnect=lambda reason: print(f"disconnected: {reason}", file=sys.stderr))
    node = LightNode(client, args.address, args.name, args.gateway_address)
    node.start()
    print(f"node {node.address} is online; set it with:\n"
          f"  python -m nm_tcp pub {node.address}/resource/light:power/set true", flush=True)
    try:
        wait_forever()
    finally:
        node.stop()


def run_gateway(args, key: bytes) -> None:
    with FakeGateway(key, args.namespace, args.listen, args.port) as gateway:
        print(f"fake gateway on {args.listen}:{gateway.port}, namespace "
              f"{args.namespace or '(none)'}", flush=True)
        wait_forever()


def wait_forever() -> None:
    while True:
        time.sleep(0.5)


def main(argv=None) -> int:
    args = build_parser().parse_args(argv)
    chatty = args.verbose or args.command in ("node", "gateway")
    logging.basicConfig(level=logging.INFO if chatty else logging.WARNING,
                        format="%(asctime)s %(message)s")
    try:
        key = read_key(args)
        {"pub": run_pub, "sub": run_sub, "node": run_node, "gateway": run_gateway}[args.command](args, key)
    except KeyboardInterrupt:
        return 0
    except (ValueError, p.LinkError, OSError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())

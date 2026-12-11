"""The key header parser, hardware_check.py and the command line."""
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from support import TOOL, Inbox, LinkCase

from nm_tcp.keys import KeyHeaderError, parse_key

TEXT = "test-only-key-0123456789abcdef!!"


def define(value):
    return f"#pragma once\n#define NM_ESPNOW_PSK {value}\n"


class KeyHeader(unittest.TestCase):
    def test_string_literal(self):
        self.assertEqual(parse_key(define(f'"{TEXT}"')), TEXT.encode())

    def test_string_with_comment_slashes_and_escapes(self):
        self.assertEqual(parse_key(define(r'"ab//cd/*ef*/\"\\\x41\102ghij" // note')),
                         b'ab//cd/*ef*/"\\ABghij')

    def test_adjacent_literals_and_line_continuation(self):
        self.assertEqual(parse_key(define('"0123456789" \\\n    "abcdef"')), b"0123456789abcdef")

    def test_brace_list_drops_its_last_item_like_sizeof_minus_one(self):
        items = ", ".join(f"0x{b:02X}" for b in range(1, 18))
        self.assertEqual(parse_key(define("{" + items + "}")), bytes(range(1, 17)))
        self.assertEqual(parse_key(define("{" + items + ", 0}")), bytes(range(1, 18)))

    def test_multi_line_brace_list_with_chars_and_decimals(self):
        source = "#define NM_ESPNOW_PSK { \\\n 'a', ',', 98, 0x63, /* c */ \\\n" \
                 + " 1,2,3,4,5,6,7,8,9,10,11,12, \\\n 0x00 }\n"
        self.assertEqual(parse_key(source), b"a,bc" + bytes(range(1, 13)))

    def test_commented_out_define_is_ignored(self):
        source = '// #define NM_ESPNOW_PSK "aaaaaaaaaaaaaaaaaaaa"\n' \
                 '/*\n#define NM_ESPNOW_PSK "bbbbbbbbbbbbbbbbbbbb"\n*/\n' + define(f'"{TEXT}"')
        self.assertEqual(parse_key(source), TEXT.encode())

    def test_errors_never_show_the_key(self):
        for source in [
            "", define("OTHER_MACRO_secretsecretsecret"), define('"short-secret"'),
            define("{0x41, secretsecret}"), define(r'"secretsecretsecret\q"'),
            define('"' + "secret" * 20 + '"'),
            define('"secretsecretsecret1"') + define('"secretsecretsecret2"'),
        ]:
            with self.assertRaises(ValueError) as caught:
                parse_key(source)
            self.assertNotIn("secret", str(caught.exception))


class Programs(LinkCase):
    def setUp(self):
        super().setUp()
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.header = Path(folder.name) / "creds.h"
        self.use_key(self.gateway.key.decode())

    def use_key(self, key):
        self.header.write_text(define(f'"{key}"'), encoding="utf-8")

    def run_program(self, *arguments):
        return subprocess.run([sys.executable, *arguments], cwd=TOOL, capture_output=True,
                              text=True, timeout=120, env={**os.environ, "PYTHONUNBUFFERED": "1"})

    def check(self):
        return self.run_program("hardware_check.py", "--host", "127.0.0.1", "--port",
                                str(self.gateway.port), "--key-header", str(self.header))

    def test_hardware_check_passes_against_the_fake_gateway(self):
        result = self.check()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("15 passed, 0 failed", result.stdout)
        self.assertNotIn(self.gateway.key.decode(), result.stdout + result.stderr)
        self.assertEqual(self.gateway.retained, {}, "retained test messages were left behind")

    def test_hardware_check_fails_with_the_wrong_key(self):
        self.use_key("not-the-right-key-at-all-00000")
        result = self.check()
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("FAIL  handshake succeeds", result.stdout)
        self.assertNotIn("not-the-right-key", result.stdout + result.stderr)

    def test_hardware_check_catches_a_defective_gateway(self):
        """A gateway that sends the will even after DISCONNECT must fail that check."""
        original = self.gateway._end
        self.gateway._end = lambda session, clean: original(session, False)
        result = self.check()
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("FAIL  no Last Will after DISCONNECT", result.stdout)

    def test_hardware_check_cleans_up_when_a_check_fails_midway(self):
        """A gateway that never sets the retained flag fails after retained messages exist."""
        route = self.gateway._handle

        def forget_the_flag(session, frame):
            deliver = session.deliver
            session.deliver = lambda topic, payload, retained: deliver(topic, payload, False)
            route(session, frame)

        self.gateway._handle = forget_the_flag
        result = self.check()
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("FAIL  retained messages are replayed", result.stdout)
        self.assertIn("cleared 2 retained test topic(s)", result.stdout)
        self.assertEqual(self.gateway.retained, {})
        self.assertTrue(all(t.startswith("ESP-NM-TCPTEST000001/") for t, _, _ in self.gateway.uplink))

    def test_command_line_pub(self):
        observer, inbox = self.client(), Inbox()
        observer.subscribe("cli/test", inbox)
        result = self.run_program("-m", "nm_tcp", "pub", "cli/test", "hello", "--port",
                                  str(self.gateway.port), "--key-header", str(self.header))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(inbox.get().payload, b"hello")

    def test_command_line_reports_a_wrong_key(self):
        result = self.run_program("-m", "nm_tcp", "pub", "t", "x", "--port", str(self.gateway.port),
                                  "--key", "wrong-key-wrong-key-wrong")
        self.assertEqual(result.returncode, 1)
        self.assertIn("AUTH_FAILED", result.stderr)


if __name__ == "__main__":
    unittest.main()

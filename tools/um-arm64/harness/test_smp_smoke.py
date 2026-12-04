# SPDX-License-Identifier: GPL-2.0
"""Console harness regressions; the subprocess stands in for UML, not for CI."""
import importlib.util
from pathlib import Path
import signal
import sys
import tempfile
import unittest

MODULE = Path(__file__).with_name("smp-smoke.py")
SPEC = importlib.util.spec_from_file_location("smp_smoke", MODULE)
assert SPEC is not None
smoke = importlib.util.module_from_spec(SPEC)
assert SPEC.loader is not None
SPEC.loader.exec_module(smoke)

CONSOLE_PROCESS = r'''
import os
from pathlib import Path
import socket
import struct
import sys
import time

case = sys.argv[-1]
home = Path(os.environ['HOME'])
assert home == Path.cwd() and 'umid=smoke' in sys.argv

def emit_marker(end='\n'):
    print('Userspace mode: SECCOMP\nsmp: Brought up 1 node, 2 CPUs')
    print('UML_SMP_SMOKE_OK cpus=2', end=end, flush=True)

if case in ('truncated', 'missing-socket'):
    emit_marker(end='' if case == 'truncated' else '\n')
    sys.exit(0)

server = home / '.uml' / 'smoke' / 'mconsole'
server.parent.mkdir(parents=True)
with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as sock:
    sock.bind(str(server))
    sock.settimeout(3)
    emit_marker(end='\r\n' if case == 'clean' else '\n')
    request, client = sock.recvfrom(1024)
    assert request == struct.pack('=III', 0xcafebabe, 2, 4) + b'halt'
    assert client and Path(client).parent == home
    if case != 'no-ack':
        sock.sendto(struct.pack('=III', 0, 0, 1) + b'\0', client)
    if case == 'late-panic':
        print('Kernel panic: test panic after marker', flush=True)
    if case == 'nonzero':
        sys.exit(3)
    if case == 'hang-after-ack':
        os.close(1)
        os.close(2)
        time.sleep(5)
'''


class ConsoleTests(unittest.TestCase):
    def boot(self, case, **kwargs):
        with tempfile.TemporaryDirectory(prefix="uml-unit-") as tmp:
            work = Path(tmp)
            kernel = work / "fixture"
            kernel.write_text(f"#!{sys.executable}\n" + CONSOLE_PROCESS)
            kernel.chmod(0o700)
            return smoke.boot(kernel, work / "unused-stub", work / "unused-initrd",
                              work / "guest", 2, [case], **kwargs)

    def test_clean_exit_passes(self):
        result = self.boot("clean")
        self.assertEqual(result.status, 0)
        self.assertTrue(smoke.passed(result, 2))

    def test_late_panic_fails_even_with_zero_status(self):
        result = self.boot("late-panic")
        self.assertIn(b"Kernel panic: test panic after marker\n", result.log)
        self.assertEqual(result.status, 0)
        self.assertIsNone(result.error)
        self.assertFalse(smoke.passed(result, 2))

    def test_nonzero_exit_fails_after_marker(self):
        result = self.boot("nonzero")
        self.assertEqual(result.status, 3)
        self.assertIsNone(result.error)
        self.assertFalse(smoke.passed(result, 2))

    def test_truncated_marker_fails(self):
        result = self.boot("truncated")
        self.assertTrue(result.log.endswith(b"UML_SMP_SMOKE_OK cpus=2"))
        self.assertEqual(result.status, 0)
        self.assertIsNone(result.error)
        self.assertFalse(smoke.passed(result, 2))

    def test_missing_socket_fails_after_marker(self):
        result = self.boot("missing-socket")
        self.assertEqual(result.status, 0)
        self.assertIsNotNone(result.error)
        self.assertFalse(smoke.passed(result, 2))

    def test_unacknowledged_halt_fails(self):
        result = self.boot("no-ack")
        self.assertEqual(result.status, 0)
        self.assertIsNotNone(result.error)
        self.assertFalse(smoke.passed(result, 2))

    def test_console_eof_does_not_bypass_exit_timeout(self):
        result = self.boot("hang-after-ack", timeout=2)
        self.assertEqual(result.error, "timed out waiting for UML to exit")
        self.assertEqual(result.status, -signal.SIGTERM)
        self.assertFalse(smoke.passed(result, 2))


if __name__ == "__main__":
    unittest.main()

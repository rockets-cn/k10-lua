import importlib.util
import io
from pathlib import Path
import unittest
from contextlib import redirect_stderr, redirect_stdout
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("k10lua", ROOT / "tools/k10lua.py")
cli = importlib.util.module_from_spec(spec)
spec.loader.exec_module(cli)


class FakeSerial:
    def __init__(self, replies):
        self.replies = iter(replies)
        self.writes = []

    def write(self, data):
        self.writes.append(data)
        return len(data)

    def read(self, _):
        return next(self.replies, b"")

    def close(self):
        pass


class UploadTests(unittest.TestCase):
    path = "/storage/hello.lua"
    local = ROOT / "examples/hello.lua"

    def run_upload(self, replies):
        dev = cli.Device.__new__(cli.Device)
        dev.ser = FakeSerial(replies)
        dev.timeout = 0.1
        dev.pending = b""
        stdout, stderr = io.StringIO(), io.StringIO()
        argv = ["k10lua", "--port", "mock", "put", str(self.local), "--run"]
        with patch.object(cli, "Device", return_value=dev), patch("sys.argv", argv), \
                redirect_stdout(stdout), redirect_stderr(stderr):
            result = cli.main()
        return result, dev.ser.writes, stdout.getvalue(), stderr.getvalue()

    def test_error_before_ready_sends_no_payload(self):
        result, writes, _, error = self.run_upload([b"> ", b"ERR put cannot open staged upload\n"])
        self.assertEqual(result, 1)
        self.assertEqual(len(writes), 2)  # sync, then header only
        self.assertIn("cannot open staged upload", error)

    def test_disk_full_never_runs_old_script(self):
        result, writes, _, error = self.run_upload([b"> ", b"READY\n", b"ERR put write failed\n"])
        self.assertEqual(result, 1)
        self.assertEqual(writes[2:], [self.local.read_bytes()])
        self.assertIn("write failed", error)

    def test_success_with_split_reply(self):
        data = self.local.read_bytes()
        ack = f"OK put {self.path} {len(data)}\n".encode()
        result, writes, output, _ = self.run_upload([b"> ", b"> RE", b"ADY\r\n",
                                                     b"app says OK put is coming\n",
                                                     ack[:10], ack[10:], b"> 2\nOK run\n"])
        self.assertEqual(result, 0)
        self.assertEqual(writes[2:], [data, f"#run {self.path}\n".encode()])
        self.assertIn("OK run", output)

    def test_run_error_is_nonzero(self):
        ack = f"OK put {self.path} {self.local.stat().st_size}\n".encode()
        result, _, _, error = self.run_upload([b"> ", b"READY\n", ack, b"ERR run\n"])
        self.assertEqual(result, 1)
        self.assertIn("ERR run", error)

    def test_short_host_write_does_not_wait_for_success(self):
        dev = cli.Device.__new__(cli.Device)
        dev.ser = FakeSerial([b"READY\n"])
        dev.pending, dev.timeout = b"", 0.1
        with patch.object(dev.ser, "write", side_effect=[17, 1]):
            with self.assertRaisesRegex(cli.ProtocolError, "incomplete"):
                dev.put(self.path, b"abc")

    def test_oversize_rejected_before_serial_write(self):
        dev = cli.Device.__new__(cli.Device)
        dev.ser = FakeSerial([])
        with self.assertRaisesRegex(ValueError, "firmware limit"):
            dev.put(self.path, bytes(cli.MAX_UPLOAD_BYTES + 1))
        self.assertEqual(dev.ser.writes, [])


if __name__ == "__main__":
    unittest.main()

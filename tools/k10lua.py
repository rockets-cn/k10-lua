#!/usr/bin/env python3
"""k10lua - push Lua scripts to a UNIHIKER K10 running the k10-lua firmware.

Firmware protocol (line based, 115200 8N1 on the USB-Serial-JTAG console):
  #put <path> <size>   -> firmware answers READY, host sends <size> raw bytes, firmware answers OK
  #ls [dir]            -> directory listing
  #cat <path>          -> <<<FILE path ... >>>EOF
  #rm <path>
  #run <path>
  #reset               -> drop and recreate the Lua state
  any other line       -> executed as Lua
"""

import argparse
import glob
import os
import sys
import time

import serial


MAX_UPLOAD_BYTES = 262144


class ProtocolError(RuntimeError):
    pass


def find_port():
    for pat in ("/dev/cu.usbmodem*", "/dev/ttyACM*", "/dev/ttyUSB*", "COM*"):
        hits = sorted(glob.glob(pat))
        if hits:
            return hits[0]
    sys.exit("no serial port found; pass --port")


class Device:
    def __init__(self, port, baud=115200, timeout=55.0):
        # ESP32-S3 USB-Serial-JTAG: opening with DTR/RTS asserted keeps the chip in
        # download mode, so open with both deasserted and let it boot the app.
        self.ser = serial.Serial()
        self.ser.port = port
        self.ser.baudrate = baud
        self.ser.timeout = 0.2
        self.ser.write_timeout = 10
        self.ser.dtr = False
        self.ser.rts = False
        self.ser.open()
        self.timeout = timeout
        self.pending = b""

    def close(self):
        self.ser.close()

    def _read_until(self, needles, timeout=None):
        deadline = time.monotonic() + (self.timeout if timeout is None else timeout)
        buf, self.pending = self.pending, b""
        while time.monotonic() < deadline:
            chunk = self.ser.read(4096)
            if chunk:
                buf += chunk
                for needle in needles:
                    if needle in buf:
                        return buf
        raise TimeoutError("timeout waiting for %r; got %r" % (needles, buf[-200:]))

    def sync(self, timeout=None):
        # The chip reboots when the port is opened, so probe until the prompt or
        # the boot banner shows up instead of waiting for a single prompt.
        deadline = time.monotonic() + (self.timeout if timeout is None else timeout)
        buf = b""
        while time.monotonic() < deadline:
            self.ser.write(b"\n")
            chunk = self.ser.read(4096)
            if chunk:
                buf += chunk
                if b"> " in buf or b"k10lua ready" in buf:
                    return buf
            time.sleep(0.2)
        raise TimeoutError("no prompt; got %r" % buf[-200:])

    def _reply(self, expected, *, errors=(b"ERR ",), timeout=None):
        deadline = time.monotonic() + (self.timeout if timeout is None else timeout)
        output = bytearray()
        while time.monotonic() < deadline:
            raw, newline, rest = self.pending.partition(b"\n")
            if not newline:
                self.pending += self.ser.read(4096)
                continue
            self.pending = rest
            output.extend(raw + newline)
            line = raw.rstrip(b"\r")
            if line.startswith(b"> "):
                line = line[2:]
            if any(line.startswith(prefix) for prefix in errors):
                raise ProtocolError(line.decode(errors="replace"))
            if expected(line):
                return bytes(output)
        raise TimeoutError("no command reply; last bytes: %r" % ((output + self.pending)[-200:],))

    def command(self, line, wait=(b"OK ", b"ERR "), timeout=None):
        self.ser.write(line.encode() + b"\n")
        if wait == (b">>>EOF", b"ERR "):
            return self._reply(lambda reply: reply == b">>>EOF", errors=(b"ERR open ",), timeout=timeout)
        success, failure = wait
        def matches(reply):
            return reply == success or reply.startswith(success.rstrip() + b" ")
        return self._reply(matches, errors=(failure,), timeout=timeout)

    def put(self, remote, data, timeout=None):
        encoded = remote.encode()
        if not encoded or len(encoded) > 191 or any(c <= 32 or c == 127 for c in encoded):
            raise ValueError("upload path must be 1–191 bytes with no whitespace/control characters")
        if len(data) > MAX_UPLOAD_BYTES:
            raise ValueError(f"upload exceeds the {MAX_UPLOAD_BYTES}-byte firmware limit")
        size = str(len(data)).encode()
        self.ser.write(b"#put " + encoded + b" " + size + b"\n")
        self._reply(lambda line: line == b"READY", timeout=timeout)
        if data and self.ser.write(data) != len(data):
            raise ProtocolError("serial payload write was incomplete")
        expected = b"OK put " + encoded + b" " + size
        return self._reply(lambda line: line == expected, timeout=timeout)

    def exec(self, code, timeout=None):
        # A bare "> " is already buffered when the line is sent, so wait for an
        # explicit end marker queued behind the code instead of the prompt.
        self.ser.write(code.encode() + b"\n")
        self.ser.write(b'print("K10END")\n')
        return self._read_until([b"K10END", b"ERR "], timeout=timeout)

    def repl(self):
        while True:
            chunk = self.ser.read(4096)
            if chunk:
                sys.stdout.write(chunk.decode(errors="replace"))
                sys.stdout.flush()


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--port", default=None)
    ap.add_argument("--baud", type=int, default=115200)
    sub = ap.add_subparsers(dest="cmd", required=True)

    sub.add_parser("ls")
    p_put = sub.add_parser("put")
    p_put.add_argument("local")
    p_put.add_argument("remote", nargs="?")
    p_put.add_argument("--run", action="store_true", help="run the script after upload")
    for name in ("run", "cat", "rm"):
        p = sub.add_parser(name)
        p.add_argument("path")
    p_exec = sub.add_parser("exec")
    p_exec.add_argument("code")
    sub.add_parser("repl")

    args = ap.parse_args()
    dev = None
    try:
        dev = Device(args.port or find_port(), args.baud)
        dev.sync()
        if args.cmd == "ls":
            out = dev.command("#ls", wait=(b"OK ls", b"ERR "))
        elif args.cmd == "put":
            remote = args.remote or ("/storage/" + os.path.basename(args.local))
            with open(args.local, "rb") as f:
                data = f.read(MAX_UPLOAD_BYTES + 1)
            out = dev.put(remote, data, timeout=30.0)
            if args.run:
                out += dev.command("#run " + remote, wait=(b"OK run", b"ERR run"), timeout=30.0)
        elif args.cmd == "run":
            out = dev.command("#run " + args.path, wait=(b"OK run", b"ERR run"), timeout=30.0)
        elif args.cmd == "cat":
            out = dev.command("#cat " + args.path, wait=(b">>>EOF", b"ERR "))
        elif args.cmd == "rm":
            out = dev.command("#rm " + args.path)
        elif args.cmd == "exec":
            out = dev.exec(args.code)
        else:
            dev.ser.write(b"\n")
            dev.repl()
            return 0
        sys.stdout.write(out.decode(errors="replace"))
        return 0
    except (OSError, ProtocolError, ValueError, serial.SerialException) as exc:
        print(f"k10lua: {exc}", file=sys.stderr)
        return 1
    finally:
        if dev is not None:
            try:
                dev.close()
            except (OSError, serial.SerialException):
                pass


if __name__ == "__main__":
    sys.exit(main())

"""Send shell commands to the board over serial and print the replies.

Usage:
  python tools/shell_probe.py COM5 [baud] [cmd1 cmd2 ...]
  (without explicit commands it runs: help pwd ls sd)

Assumes the board is already running (hard-reset it first if needed).
"""
import sys
import time

import serial

import io
import sys

if hasattr(sys.stdout, "reconfigure"):
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
else:  # pragma: no cover
    sys.stdout = io.TextIOWrapper(sys.stdout.buffer, encoding="utf-8", errors="replace")

port = sys.argv[1] if len(sys.argv) > 1 else "COM5"
baud = int(sys.argv[2]) if len(sys.argv) > 2 else 115200
cmds = sys.argv[3:] if len(sys.argv) > 3 else ["help", "pwd", "ls", "sd"]

ser = serial.Serial(port, baud, timeout=0.5)
time.sleep(0.3)
ser.reset_input_buffer()

# Wait for the shell prompt (i.e. boot finished).
buf = b""
deadline = time.time() + 8
while time.time() < deadline:
    buf += ser.read(4096)
    if b"esp32-div:" in buf:
        break
sys.stdout.write(buf.decode("utf-8", "replace"))

for cmd in cmds:
    ser.write((cmd + "\r\n").encode())
    time.sleep(0.7)
    out = b""
    deadline = time.time() + 1.5
    while time.time() < deadline:
        chunk = ser.read(8192)
        out += chunk
        if b"esp32-div:" in chunk:
            break
    print(">>> " + cmd)
    sys.stdout.write(out.decode("utf-8", "replace"))

ser.close()

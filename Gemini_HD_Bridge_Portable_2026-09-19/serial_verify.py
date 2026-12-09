import argparse
import sys
import time

import serial


def read_for(port: serial.Serial, seconds: float) -> str:
    deadline = time.monotonic() + seconds
    chunks = []
    while time.monotonic() < deadline:
        data = port.read(4096)
        if data:
            chunks.append(data)
    return b"".join(chunks).decode(errors="replace")


parser = argparse.ArgumentParser()
parser.add_argument("--port", default="COM3")
parser.add_argument("--initial", type=float, default=5.0)
parser.add_argument("--after", type=float, default=10.0)
parser.add_argument("commands", nargs="*")
args = parser.parse_args()
sys.stdout.reconfigure(errors="replace")

with serial.Serial(args.port, 115200, timeout=0.05) as port:
    port.dtr = False
    port.rts = False
    print(read_for(port, args.initial), end="")
    for command in args.commands:
        port.write((command + "\n").encode())
        time.sleep(0.25)
    print(read_for(port, args.after), end="")

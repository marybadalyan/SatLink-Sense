#!/usr/bin/env python3
"""Log one collection session from a node's serial port to data/<session>_<condition>.csv.

    python3 tools/logger.py --port /dev/cu.usbserial-0001 --condition wall --minutes 5
    python3 tools/logger.py --port ... --condition far --tx-dbm 2     # forced failure run

Plug it into GROUND for end-to-end data, or into SAT1 for hop data (the node that runs the model).
Needs: pip install pyserial
"""
import argparse
import datetime
import pathlib
import time

import serial

CONDITIONS = ["clear", "wall", "body", "water", "interference", "far", "node_off", "low_power"]

ap = argparse.ArgumentParser()
ap.add_argument("--port", required=True)
ap.add_argument("--baud", type=int, default=115200)
ap.add_argument("--condition", required=True, choices=CONDITIONS)
ap.add_argument("--tx-dbm", type=float, default=None, help="2..20, lower = force failures")
ap.add_argument("--minutes", type=float, default=5)
ap.add_argument("--out", default="data")
args = ap.parse_args()

session = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
out_dir = pathlib.Path(args.out)
out_dir.mkdir(exist_ok=True)
path = out_dir / f"{session}_{args.condition}.csv"

ser = serial.Serial(args.port, args.baud, timeout=1)
time.sleep(2)                 # opening the port resets the ESP32; let it boot
ser.reset_input_buffer()


def cmd(s):
    ser.write((s + "\n").encode())
    time.sleep(0.1)


cmd(f"s {session}")
cmd(f"c {args.condition}")
if args.tx_dbm is not None:
    cmd(f"p {args.tx_dbm}")
cmd("h")                      # ask for the CSV header

rows = ok = 0
header_written = False
end = time.time() + args.minutes * 60
print(f"logging to {path} for {args.minutes} min (Ctrl+C to stop)")
with open(path, "w") as f:
    try:
        while time.time() < end:
            line = ser.readline().decode(errors="ignore").strip()
            if line.startswith("HDR,") and not header_written:
                f.write(line[4:] + "\n")
                header_written = True
            elif line.startswith("CSV,") and header_written:
                f.write(line[4:] + "\n")
                rows += 1
                ok += line.split(",")[-6] == "1"   # 'delivered' column
                if rows % 20 == 0:
                    print(f"  {rows} sends, {100 * ok / rows:.0f}% delivered")
            elif line.startswith("#"):
                print(line)               # node status / debug
    except KeyboardInterrupt:
        pass
print(f"done: {rows} rows -> {path}")

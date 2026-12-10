"""Reset the ESP32 on a serial port and capture its boot log for a few seconds.

Usage:
    python scripts/_serial_boot.py COM5 8

Resets into normal boot (GPIO0 high, EN pulsed) and prints everything the
device sends. Requires pyserial (available in the PlatformIO penv).
"""

import sys
import time

try:
    import serial
except ImportError:
    print("pyserial not available in this interpreter")
    sys.exit(2)

port = sys.argv[1] if len(sys.argv) > 1 else "COM5"
seconds = float(sys.argv[2]) if len(sys.argv) > 2 else 8.0

try:
    ser = serial.Serial(port, 115200, timeout=0.2)
except Exception as exc:  # noqa: BLE001
    print("open failed: %s" % exc)
    sys.exit(1)

# Normal-boot reset: keep GPIO0 high (DTR off), pulse EN (RTS).
ser.setDTR(False)
ser.setRTS(True)
time.sleep(0.15)
ser.reset_input_buffer()
ser.setRTS(False)

deadline = time.time() + seconds
buf = bytearray()
while time.time() < deadline:
    chunk = ser.read(4096)
    if chunk:
        buf.extend(chunk)
ser.close()

sys.stdout.buffer.write(bytes(buf))
sys.stdout.write("\n--- captured %d bytes ---\n" % len(buf))

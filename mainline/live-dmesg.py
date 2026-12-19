#!/usr/bin/env python3
# Stream mainline's kernel log live over the USB telnet link into a file, until the link drops.
# usage: python live-dmesg.py OUTFILE [wait_secs]   (env ML_HOST / ML_PORT as ml-shell.py)
# For tests that may hard-hang: whatever reached the PC before the hang is kept.
import os, socket, sys, time
HOST, PORT = os.environ.get("ML_HOST", "10.15.19.82"), int(os.environ.get("ML_PORT", "23"))
out, wait = sys.argv[1], int(sys.argv[2]) if len(sys.argv) > 2 else 120
end = time.time() + wait
while True:
    try:
        s = socket.create_connection((HOST, PORT), timeout=4); break
    except OSError:
        if time.time() > end: print("UNREACHABLE"); sys.exit(2)
        time.sleep(1)
s.sendall(b"dmesg; dmesg -w\r\n")
s.settimeout(30)
with open(out, "ab", buffering=0) as f:
    f.write(("\n=== connected %s ===\n" % time.strftime("%H:%M:%S")).encode())
    while True:
        try:
            d = s.recv(65536)
        except socket.timeout:
            f.write(b"\n=== 30 s silence %s ===\n" % time.strftime("%H:%M:%S").encode()); continue
        except OSError as e:
            f.write(("\n=== link error %s %s ===\n" % (e, time.strftime("%H:%M:%S"))).encode()); break
        if not d:
            f.write(("\n=== link closed %s ===\n" % time.strftime("%H:%M:%S")).encode()); break
        f.write(bytes(b for b in d if b < 0xf0 or b > 0xff) if False else d)
print("done")

"""Run shell commands on the mainline test kernel's busybox telnetd (10.15.19.82:23, USB link only).
Usage: python ml-shell.py [--wait SECONDS] "cmd1" "cmd2" ...   (prints all output; exit 2 if unreachable)
Minimal telnet: refuses every option the server offers, then talks plain text."""
import socket, sys, time

import os
HOST, PORT = os.environ.get("ML_HOST", "10.15.19.82"), int(os.environ.get("ML_PORT", "23"))
IAC, DONT, DO, WONT, WILL, SB, SE = 255, 254, 253, 252, 251, 250, 240


def strip_iac(sock, data):
    out, i = bytearray(), 0
    while i < len(data):
        b = data[i]
        if b == IAC and i + 1 < len(data):
            c = data[i + 1]
            if c in (DO, DONT, WILL, WONT) and i + 2 < len(data):
                opt = data[i + 2]
                sock.sendall(bytes([IAC, WONT if c in (DO, DONT) else DONT, opt]))
                i += 3
                continue
            if c == SB:
                j = data.find(bytes([IAC, SE]), i)
                i = len(data) if j < 0 else j + 2
                continue
            i += 2
            continue
        out.append(b)
        i += 1
    return bytes(out)


def read_for(sock, secs):
    sock.settimeout(0.3)
    buf, end = bytearray(), time.time() + secs
    while time.time() < end:
        try:
            d = sock.recv(65536)
            if not d:
                break
            buf += strip_iac(sock, d)
        except socket.timeout:
            pass
    return buf.decode("utf-8", "replace")


def main():
    args = sys.argv[1:]
    wait = 0
    if args[:1] == ["--wait"]:
        wait, args = int(args[1]), args[2:]
    deadline = time.time() + wait
    while True:
        try:
            s = socket.create_connection((HOST, PORT), timeout=4)
            break
        except OSError as e:
            if time.time() > deadline:
                print("UNREACHABLE:", e)
                sys.exit(2)
            time.sleep(3)
    read_for(s, 1.5)
    for c in args:
        s.sendall((c + "\n").encode())
        print(read_for(s, 3 if not c.startswith("sleep") else 3 + int(c.split()[1])), end="")
    s.close()


if __name__ == "__main__":
    main()

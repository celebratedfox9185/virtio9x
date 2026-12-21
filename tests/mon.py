#!/usr/bin/env python3
"""mon.py - send one command to a QEMU monitor socket and print the answer.

    tests/mon.py /tmp/mon.sock "info registers"
"""
import socket
import sys
import time


def mon(sockpath, cmd, wait=0.7):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(10)
    s.connect(sockpath)
    time.sleep(0.2)
    try:
        s.recv(65536)          # banner
    except socket.timeout:
        pass
    for line in cmd.split("\n"):
        s.sendall((line + "\n").encode())
        time.sleep(wait)
    out = b""
    s.settimeout(2.0)
    try:
        while True:
            chunk = s.recv(65536)
            if not chunk:
                break
            out += chunk
    except socket.timeout:
        pass
    s.close()
    return out.decode("utf-8", "replace")


if __name__ == "__main__":
    print(mon(sys.argv[1], sys.argv[2]))

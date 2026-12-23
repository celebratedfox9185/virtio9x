#!/usr/bin/env python3
"""vcon_peer.py - the host side of a virtio-console test.

    tests/vcon_peer.py --sock /tmp/vcon.sock --greet 90
    tests/vcon_peer.py --sock /tmp/vcon.sock --send PING --expect PONG --timeout 60

The guest driver (win9x/serial/vserial9x.c, and the DOS VIRTCON$ device) writes
a greeting when it comes up and answers PING with PONG, so a test needs a peer
that (a) waits for the guest's greeting and (b) can push a line into the guest
and see the answer.  QEMU's side of that is a unix socket chardev
(`-chardev socket,...,server=on,wait=off`), which is what the 9x rig attaches;
this is the client end.

Both directions matter and they fail differently, which is why the tool reports
them separately:

    gave up waiting for the greeting    guest -> host never happened
    greeting OK, no answer to PING      host -> guest never happened

Exit code 0 means everything asked for happened.
"""
import argparse
import os
import socket
import sys
import time


def connect(path, timeout):
    end = time.time() + timeout
    while time.time() < end:
        try:
            s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            s.settimeout(2)
            s.connect(path)
            return s
        except OSError:
            time.sleep(1)
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--sock", required=True)
    ap.add_argument("--greet", type=int, default=0,
                    help="seconds to wait for the guest's greeting")
    ap.add_argument("--greet-text", default="ready",
                    help="what the greeting has to contain")
    ap.add_argument("--send", help="a line to push into the guest")
    ap.add_argument("--expect", help="what the guest's answer has to contain")
    ap.add_argument("--timeout", type=int, default=60)
    args = ap.parse_args()

    rc = 0
    if os.path.exists(args.sock) is False and not args.send:
        print("vcon_peer: %s does not exist (is the VM running?)" % args.sock)
        return 1

    s = connect(args.sock, args.timeout if not args.send else 20)
    if s is None:
        print("vcon_peer: cannot connect to %s" % args.sock)
        return 1

    heard = b""
    if args.greet:
        end = time.time() + args.greet
        s.settimeout(2)
        while time.time() < end:
            try:
                data = s.recv(4096)
            except socket.timeout:
                continue
            except OSError:
                break
            if not data:
                break
            heard += data
            sys.stdout.write(data.decode("latin1"))
            sys.stdout.flush()
            if args.greet_text.encode() in heard:
                print("\nvcon_peer: greeting seen (%r)"
                      % args.greet_text)
                break
        else:
            print("\nvcon_peer: gave up waiting for the greeting; heard %d "
                  "byte(s)" % len(heard))
            rc = 1
        if args.greet_text.encode() not in heard and rc == 0:
            rc = 1

    if args.send:
        line = args.send.encode() + b"\r\n"
        print("vcon_peer: sending %r" % args.send)
        s.send(line)
        if args.expect:
            end = time.time() + args.timeout
            answer = b""
            s.settimeout(2)
            while time.time() < end:
                try:
                    data = s.recv(4096)
                except socket.timeout:
                    continue
                except OSError:
                    break
                if not data:
                    break
                answer += data
                sys.stdout.write(data.decode("latin1"))
                sys.stdout.flush()
                if args.expect.encode() in answer:
                    print("\nvcon_peer: the guest answered (%r)"
                          % args.expect)
                    break
            else:
                print("\nvcon_peer: no answer containing %r" % args.expect)
                rc = 1
            if args.expect.encode() not in answer and rc == 0:
                rc = 1

    s.close()
    print("vcon_peer: %s" % ("ok" if rc == 0 else "FAILED"))
    return rc


if __name__ == "__main__":
    sys.exit(main())

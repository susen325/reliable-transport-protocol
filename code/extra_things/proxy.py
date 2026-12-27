#!/usr/bin/env python3
"""
UDP fault-injection proxy for testing the reliable transport.

Sits between two ./reliable processes and forwards every datagram, randomly
dropping, corrupting (one flipped bit), duplicating or delaying (reordering)
packets in both directions.

    A (port PA)  <-->  proxy (PXA | PXB)  <-->  B (port PB)

Run A as:  ./reliable PA localhost:PXA
Run B as:  ./reliable PB localhost:PXB

usage: proxy.py PA PXA PB PXB LOSS CORRUPT DUP REORDER [SEED] [SECONDS]
       probabilities are 0.0 .. 1.0; SEED defaults to 1, SECONDS to 120.
Statistics are printed to stderr when the proxy exits.
"""
import random
import select
import socket
import sys
import time

if len(sys.argv) < 9:
    sys.exit(__doc__)

pa, pxa, pb, pxb = map(int, sys.argv[1:5])
loss, corrupt, dup, reorder = map(float, sys.argv[5:9])
random.seed(int(sys.argv[9]) if len(sys.argv) > 9 else 1)
end = time.time() + (float(sys.argv[10]) if len(sys.argv) > 10 else 120)

sa = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
sa.bind(("127.0.0.1", pxa))
sb = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
sb.bind(("127.0.0.1", pxb))

held = []   # delayed packets: (release_time, socket, data, destination)
stats = dict(forwarded=0, dropped=0, corrupted=0, duplicated=0, delayed=0)

try:
    while time.time() < end:
        ready, _, _ = select.select([sa, sb], [], [], 0.02)
        now = time.time()
        for s in ready:
            try:
                data, _ = s.recvfrom(2048)
            except ConnectionRefusedError:   # an endpoint already exited
                continue
            out, dst = (sb, ("127.0.0.1", pb)) if s is sa else (sa, ("127.0.0.1", pa))

            if random.random() < loss:
                stats["dropped"] += 1
                continue
            if random.random() < corrupt:
                b = bytearray(data)
                i = random.randrange(len(b))
                b[i] ^= 1 << random.randrange(8)
                data = bytes(b)
                stats["corrupted"] += 1
            copies = 2 if random.random() < dup else 1
            if copies == 2:
                stats["duplicated"] += 1
            for _ in range(copies):
                if random.random() < reorder:
                    held.append((now + random.uniform(0.05, 0.3), out, data, dst))
                    stats["delayed"] += 1
                else:
                    out.sendto(data, dst)
                    stats["forwarded"] += 1

        still = []
        for h in held:
            if h[0] <= now:
                try:
                    h[1].sendto(h[2], h[3])
                except OSError:
                    pass
            else:
                still.append(h)
        held = still
except KeyboardInterrupt:
    pass
finally:
    print("proxy stats:", stats, file=sys.stderr)

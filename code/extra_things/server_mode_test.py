#!/usr/bin/env python3
"""
Server-mode test: several TCP clients tunnelled over one UDP server port.

    TCP client i --> reliable -c (TCP CPORT) ==UDP==> reliable -s (UDP SPORT)
                 --> TCP sink (port DPORT) which saves what each connection sent

usage: server_mode_test.py BINARY [N_CLIENTS] [BYTES]
Starts the two reliable processes itself, sends a different random payload
from each client at the same time, and checks every payload arrived intact.
"""
import hashlib, os, socket, subprocess, sys, threading, time

binary = sys.argv[1]
n = int(sys.argv[2]) if len(sys.argv) > 2 else 3
size = int(sys.argv[3]) if len(sys.argv) > 3 else 40000
DPORT, SPORT, CPORT = 9201, 9101, 9301

received = []
lock = threading.Lock()

def sink():
    ls = socket.socket(); ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    ls.bind(("127.0.0.1", DPORT)); ls.listen(16); ls.settimeout(60)
    def handle(c):
        data = b""
        while True:
            b = c.recv(65536)
            if not b: break
            data += b
        c.close()
        with lock: received.append(hashlib.sha256(data).hexdigest())
    for _ in range(n):
        try: c, _ = ls.accept()
        except socket.timeout: break
        threading.Thread(target=handle, args=(c,), daemon=True).start()

threading.Thread(target=sink, daemon=True).start()
time.sleep(0.3)
srv = subprocess.Popen([binary, "-w", "5", "-s", str(SPORT), f"localhost:{DPORT}"],
                       stderr=subprocess.DEVNULL)
cli = subprocess.Popen([binary, "-w", "5", "-c", str(CPORT), f"localhost:{SPORT}"],
                       stderr=subprocess.DEVNULL)
time.sleep(0.5)

payloads = [os.urandom(size) for _ in range(n)]
def client(p):
    try:
        s = socket.create_connection(("127.0.0.1", CPORT))
        s.sendall(p); s.shutdown(socket.SHUT_WR)
        while s.recv(65536): pass
        s.close()
    except OSError as e:
        print(f"client error: {e}", file=sys.stderr)

threads = [threading.Thread(target=client, args=(p,)) for p in payloads]
for t in threads: t.start()
for t in threads: t.join(60)

deadline = time.time() + 30
while time.time() < deadline and len(received) < n: time.sleep(0.2)
srv.kill(); cli.kill()

want = sorted(hashlib.sha256(p).hexdigest() for p in payloads)
ok = sorted(received) == want
print(f"server mode, {n} simultaneous clients x {size} bytes: {'PASS' if ok else 'FAIL'}"
      f" ({len(received)}/{n} connections delivered intact)")
sys.exit(0 if ok else 1)

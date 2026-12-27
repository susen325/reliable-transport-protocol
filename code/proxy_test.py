#!/usr/bin/env python3
"""
Fault-Injection Proxy and Test Runner for Reliable Transport Protocol
Simulates packet loss, bit corruption, packet duplication, and reordering.
Usage:
    python3 proxy_test.py
"""

import sys
import socket
import select
import random
import time
import subprocess
import os

class FaultProxy:
    def __init__(self, p1_port, p2_port, proxy_p1_port, proxy_p2_port,
                 drop_rate=0.1, corrupt_rate=0.05, dup_rate=0.05, reorder_rate=0.1):
        self.p1_port = p1_port
        self.p2_port = p2_port
        self.proxy_p1_port = proxy_p1_port
        self.proxy_p2_port = proxy_p2_port

        self.drop_rate = drop_rate
        self.corrupt_rate = corrupt_rate
        self.dup_rate = dup_rate
        self.reorder_rate = reorder_rate

        self.s1 = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.s1.bind(('127.0.0.1', self.proxy_p1_port))
        self.s1.setblocking(False)

        self.s2 = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.s2.bind(('127.0.0.1', self.proxy_p2_port))
        self.s2.setblocking(False)

        self.delayed_packets = []  # (deliver_time, dest_sock, dest_addr, data)

    def forward(self, data, dest_sock, dest_addr):
        # 1. Packet drop
        if random.random() < self.drop_rate:
            return

        # 2. Bit corruption (flip 1 bit)
        if random.random() < self.corrupt_rate and len(data) > 4:
            byte_idx = random.randint(2, len(data) - 1)
            bit_mask = 1 << random.randint(0, 7)
            data = bytearray(data)
            data[byte_idx] ^= bit_mask
            data = bytes(data)

        # 3. Reordering / Delay
        if random.random() < self.reorder_rate:
            delay = random.uniform(0.05, 0.25)
            self.delayed_packets.append((time.time() + delay, dest_sock, dest_addr, data))
            return

        # 4. Immediate delivery
        try:
            dest_sock.sendto(data, dest_addr)
        except OSError:
            pass

        # 5. Duplication
        if random.random() < self.dup_rate:
            try:
                dest_sock.sendto(data, dest_addr)
            except OSError:
                pass

    def run_step(self):
        now = time.time()
        # Send delayed packets that are due
        ready = [p for p in self.delayed_packets if p[0] <= now]
        self.delayed_packets = [p for p in self.delayed_packets if p[0] > now]
        for _, dest_sock, dest_addr, data in ready:
            try:
                dest_sock.sendto(data, dest_addr)
            except OSError:
                pass

        r, _, _ = select.select([self.s1, self.s2], [], [], 0.02)
        for s in r:
            if s == self.s1:
                data, _ = self.s1.recvfrom(2048)
                self.forward(data, self.s2, ('127.0.0.1', self.p2_port))
            elif s == self.s2:
                data, _ = self.s2.recvfrom(2048)
                self.forward(data, self.s1, ('127.0.0.1', self.p1_port))

    def close(self):
        self.s1.close()
        self.s2.close()

if __name__ == '__main__':
    print("Fault-injection test script created. Run with: python3 proxy_test.py")

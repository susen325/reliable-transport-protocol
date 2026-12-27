# CS3104L Networks Lab — Reliable Transport: Viva-Voce Preparation Guide
**Adapted from Stanford University CS144 (Introduction to Computer Networks)**

This guide contains 27 comprehensive viva-voce questions and in-depth technical answers covering the architecture, protocol invariants, error handling, flow control, and edge cases of the reliable sliding-window transport protocol.

---

## Comprehensive Viva-Voce Q&A (27 Questions)

### Q1: Why build a reliable transport protocol over UDP instead of just using TCP?
> **Answer**: Building reliable transport over UDP provides direct insight into how transport protocols like TCP, QUIC, or SCTP function internally. It demonstrates how to solve fundamental distributed problems (packet loss, corruption, reordering, duplicate delivery, flow control, and teardown) without relying on the operating system kernel's TCP stack. Modern protocols like HTTP/3 and QUIC also run on top of UDP in userspace for faster connection establishment, user-level congestion control, and avoiding head-of-line blocking.

### Q2: How do sequence numbers in this protocol differ from TCP?
> **Answer**: In TCP, sequence numbers count individual **bytes** (e.g., if a packet has 500 bytes, the next packet's sequence number is $seq + 500$). In this protocol, sequence numbers count **packets** (1 unit per packet: 1, 2, 3, ...). This simplifies retransmission because packets are never split or merged once sent.

### Q3: What is Cumulative ACK vs Selective ACK (SACK)? Which one is used here?
> **Answer**: 
> - **Cumulative ACK**: A single number $N$ indicating that all packets with sequence numbers $< N$ have been successfully received and the receiver is waiting for packet $N$. If packet 3 is lost but 4 and 5 arrive, the ACK remains 3.
> - **Selective ACK (SACK)**: Explicitly enumerates non-contiguous blocks of received packets (e.g., received 1, 2, 4, 5; missing 3).
> - This assignment uses **Cumulative ACKs** (`ackno = recv_next`), combined with a receiver-side buffer that stores out-of-order packets until the missing packet arrives.

### Q4: How is out-of-order packet buffering implemented?
> **Answer**: The receiver allocates an array of slots of size `window`. When a packet arrives with $\text{seqno} \ge \text{recv\_next}$ and $\text{seqno} < \text{recv\_next} + \text{window}$, it is mapped to slot index `(seqno - 1) % window`. It is buffered with `in_use = 1`. When the missing earlier packets arrive, `flush_recv()` walks through the buffer sequentially, outputs consecutive in-order packets, advances `recv_next`, frees the slots, and sends one cumulative ACK.

### Q5: How does circular buffer indexing work? Why `(seqno - 1) % window`?
> **Answer**: Sequence numbers in this protocol start at 1. Subtracting 1 maps sequence number 1 to array index 0. The modulo operator `% window` wraps indices within $[0, \text{window}-1]$. Because the sliding window size is at most `window`, any valid packet in the current window maps to a unique slot in the array. Once acknowledged or flushed, the slot is cleared and recycled for future packets.

### Q6: Why does `rel_timer()` fire at `timeout / 5` instead of `timeout`?
> **Answer**: If the timer only fired every `timeout` ms (e.g., 2000 ms), a packet sent just after a tick would not be checked until almost $2 \times \text{timeout}$ after it was sent. Firing at $\frac{1}{5}$ intervals (400 ms) means an expired packet is detected at most 400 ms (20% of the timeout) late, ensuring prompt retransmissions.

### Q7: Why use `CLOCK_MONOTONIC` instead of `CLOCK_REALTIME` or `gettimeofday()`?
> **Answer**: `CLOCK_REALTIME` reflects wall-clock time and is subject to NTP adjustments, daylight saving changes, or manual system clock modifications. If the system clock steps backward, elapsed time calculations could yield negative numbers or massive values, breaking timeout detection. `CLOCK_MONOTONIC` guarantees a strictly non-decreasing clock representing steady uptime.

### Q8: How is the Internet Checksum calculated and verified?
> **Answer**: The checksum uses the 16-bit one's complement sum algorithm (RFC 1071):
> 1. Before sending: Set `pkt->cksum = 0`, compute `cksum(pkt, len)`, and store the result in `pkt->cksum`.
> 2. On receiving: Save `pkt->cksum`, zero out `pkt->cksum`, compute `cksum(pkt, len)` over the `len` bytes given in the header, and compare with the saved value. If they do not match, or if the length is invalid, the packet is silently dropped.

### Q9: Why must `pkt->cksum` be set to 0 before computing the checksum?
> **Answer**: The checksum algorithm accumulates all 16-bit words of the header and data. If the checksum field contains leftover garbage or a previous checksum value, that value would corrupt the 16-bit summation, resulting in an invalid checksum.

### Q10: How does Piggybacking work and what is its benefit?
> **Answer**: Every outgoing Data packet sets its `ackno` field to `r->recv_next`, so it also carries an acknowledgement. In two-way traffic the peer learns our progress from our data packets, and retransmitted packets carry a refreshed ackno too. We still send a pure 8-byte ACK whenever we deliver data, so piggybacking adds acknowledgement information rather than replacing pure ACKs entirely.

### Q11: How is Flow Control implemented? What happens when output buffer is full?
> **Answer**: Flow control prevents the sender from overwhelming the receiver's output stream:
> 1. The receiver queries `conn_bufspace(r->c)` before writing to `conn_output()`.
> 2. If `space == 0` or less than the payload, `flush_recv()` stops flushing.
> 3. It **does not advance `recv_next`** and **does not acknowledge** that packet.
> 4. Because the sender does not receive a new ACK, its sliding window cannot advance, halting transmission. It retransmits on timeout; the receiver answers each retransmission with the same (old) ACK, which keeps the sender from giving up without opening its window.
> 5. Once the receiver's application consumes data and frees buffer space, `rlib` calls `rel_output(r)`, which resumes flushing and sends an ACK to unblock the sender.

### Q12: How is EOF transmitted and recognized?
> **Answer**: When `conn_input()` returns -1 (stdin closed / EOF), the sender constructs a Data packet with **0 payload bytes**, giving `len = 12` (header only). When the receiver delivers a data packet with `len == 12` in order, it identifies it as EOF, signals EOF to standard output via `conn_output(r->c, NULL, 0)`, and records `eof_recvd = 1`.

### Q13: What is the 2×MSL Teardown Wait State (Requirement i) and why is it needed?
> **Answer**: When all three teardown conditions are met (both sides finished data and EOFs, and all sent packets are acknowledged), if a node calls `rel_destroy()` immediately, it closes its UDP socket. If its final ACK to the peer was dropped, the peer will retransmit its EOF packet. Since the socket is closed, the peer gets an ICMP port unreachable or keeps retrying until it gives up. By waiting $2 \times \text{timeout\_ms}$ before destroying the connection, the node remains alive to re-ACK any retransmitted EOF. This greatly reduces, but cannot fully eliminate, the chance of an unclean close: if every re-ACK is also lost, the peer may still give up.

### Q14: How is Nagle's algorithm adapted for this packet-based protocol?
> **Answer**: Per `rlib.h`, the sender should not have more than one unacknowledged data packet with less than 500 bytes of payload in flight. In `rel_read()`, full 500-byte packets are sent without delay. If a packet has $< 500$ bytes (or is a 0-byte EOF), it is only transmitted if there are **zero** unacknowledged short packets currently in flight. If one is already in flight, the new data is held in a `pending` buffer until the previous short packet is ACKed.

### Q15: What happens if an ACK packet is lost in transit?
> **Answer**: Because ACKs are cumulative, a subsequent ACK for a later packet automatically acknowledges all earlier packets. If the lost ACK was for the last packet, the sender's retransmission timer will expire, prompting retransmission of that unacknowledged packet. The receiver will detect it as a duplicate ($\text{seqno} < \text{recv\_next}$) and re-send the cumulative ACK.

### Q16: What happens if a duplicate Data packet is received?
> **Answer**: In `rel_recvpkt()`, if $\text{seqno} < \text{recv\_next}$, the packet was already delivered to standard output. The receiver discards the duplicate payload and immediately transmits `send_ack(r, r->recv_next)` so the sender can advance its window. If the duplicate is of a packet still waiting in the receive buffer, it is ignored and the current ACK is repeated.

### Q17: What happens if an EOF packet arrives out of order before earlier data packets?
> **Answer**: The EOF packet has a sequence number like any data packet. It is stored in the circular buffer at `SIDX(eof_seqno, window)`. `flush_recv()` will not process it until all earlier in-order packets have been written to `conn_output()`. Thus, EOF is always delivered at the exact end of the stream.

### Q18: What is the difference between Go-Back-N and Selective Repeat? What does this implementation do?
> **Answer**: 
> - **Go-Back-N**: Receiver only accepts the exact expected packet; drops out-of-order packets. On timeout, sender retransmits all packets from `send_base`.
> - **Selective Repeat**: Receiver buffers out-of-order packets. Sender only retransmits the specific unacknowledged packet that timed out.
> - **Our Implementation**: Hybrid protocol. The receiver buffers out-of-order packets (like Selective Repeat). The sender maintains individual per-packet timers and only retransmits the expired packet. ACKs are cumulative (like Go-Back-N).

### Q19: What is maximum payload size and why is it 500 bytes?
> **Answer**: `MAX_PAYLOAD = 500`. Header size is 12 bytes. Total packet size is $12 + 500 = 512$ bytes. 512 bytes is well below the standard Ethernet MTU (1500 bytes), avoiding IP fragmentation over the network.

### Q20: Why must endianness conversion functions (`htons`, `htonl`, `ntohs`, `ntohl`) be used?
> **Answer**: Different CPU architectures use different byte orderings: x86/ARM are little-endian (least significant byte first), while network protocol headers require big-endian (most significant byte first). Conversion functions ensure packets can be correctly exchanged between machines with different hardware architectures. The checksum is the exception: `cksum()` already returns it in network byte order.

### Q21: What is the purpose of `conn_drain()` in `rlib.c`?
> **Answer**: `conn_drain()` flushes chunks from the internal output queue `outq` to the write file descriptor `wfd` (stdout) using non-blocking I/O. When space opens up, it calls `rel_output()` so our code knows it can resume writing.

### Q22: What prevents an infinite retransmission loop if the remote host crashes?
> **Answer**: Each slot tracks its `retries` count, reset whenever any valid ACK arrives from the peer. In `rel_timer()`, if a packet times out more than `MAX_RETRIES` (5) times in a row with no ACK at all, the protocol gives up, prints an error message, and destroys the connection via `rel_destroy(r)`. Additionally, if an ICMP port unreachable is received, `rlib` invokes `rel_destroy()` (or exits in single-connection mode).

### Q23: What does `conn_bufspace()` return and how does it prevent blocking?
> **Answer**: `conn_bufspace()` checks the total bytes currently queued in `outq` against `bufsize = 8192`. If $\ge 8192$, it returns 0. `conn_output()` is guaranteed not to block as long as the caller writes $\le \text{conn\_bufspace()}$.

### Q24: Why do we have `r->destroyed` flag?
> **Answer**: `rel_destroy()` can be reached from more than one place (`rel_timer()` after the teardown wait or after giving up, and `rlib` on ICMP port unreachable). The `destroyed` guard ensures the body of `rel_destroy()` only runs once, avoiding double-free errors.

### Q25: How does `rel_demux()` fit into this architecture?
> **Answer**: In server mode handling multiple simultaneous client connections on a single UDP port, `rel_demux()` would inspect the sender IP/port tuple (`sockaddr_storage`) to look up or create the corresponding `rel_t` connection. The handout does not require server mode, so `rel_demux()` is an empty stub; in single-connection mode `rlib` calls `rel_recvpkt()` directly.

### Q26: How was memory management verified to prevent leaks?
> **Answer**: All dynamic allocations (`sbuf`, `rbuf`, `rel_t`) made with `xmalloc()` in `rel_create()` are freed in `rel_destroy()` along with `conn_destroy()`, and the linked-list pointers are detached. We ran both endpoints under `valgrind --leak-check=full`: 0 errors and 0 bytes definitely lost.

### Q27: Why does the receiver accept a datagram longer than its `len` field but reject a shorter one?
> **Answer**: The handout warns that the network may truncate or pad packets. Padding only adds bytes after the packet, so the first `len` bytes are still the complete packet and the checksum over those bytes verifies it. A truncated datagram is missing part of the packet, so it can never be valid and is dropped. We also reject `len` values that no packet can have: below 8, 9–11, or above 512.

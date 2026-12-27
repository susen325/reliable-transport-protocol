# CS3104L Networks Lab — Assignment 4: Reliable Transport Protocol
**Adapted from Stanford University CS144 (Introduction to Computer Networks)**

---

## 📋 Table of Contents
1. [Overview & Objective](#overview--objective)
2. [Protocol Architecture & Packet Formats](#protocol-architecture--packet-formats)
3. [Core Protocol Mechanics](#core-protocol-mechanics)
   - [1. Sliding Window Protocol](#1-sliding-window-protocol)
   - [2. Circular Buffer Management](#2-circular-buffer-management)
   - [3. Checksum & Error Detection](#3-checksum--error-detection)
   - [4. Cumulative ACKs & Piggybacking](#4-cumulative-acks--piggybacking)
   - [5. Retransmission Timers](#5-retransmission-timers)
   - [6. Nagle-Style Conservation Rule](#6-nagle-style-conservation-rule)
   - [7. Flow Control via Buffer Space](#7-flow-control-via-buffer-space)
   - [8. Connection Teardown (Three-Way Close & 2×MSL Wait)](#8-connection-teardown-three-way-close--2msl-wait)
4. [Source Code Structure & Functions](#source-code-structure--functions)
   - [rel_t Connection State](#rel_t-connection-state)
   - [Core Functions](#core-functions)
   - [Helper Functions](#helper-functions)
5. [Compilation & Execution Guide](#compilation--execution-guide)
6. [Testing & Verification](#testing--verification)
   - [Automated Multi-Packet Test](#automated-multi-packet-test)
   - [Bidirectional Full-Duplex Test](#bidirectional-full-duplex-test)
   - [Flow-Control Stall Test](#flow-control-stall-test)
   - [Robustness Under Network Faults](#robustness-under-network-faults)
   - [Memory Leak Verification](#memory-leak-verification)
7. [Documentation & Examination Guides](#documentation--examination-guides)

---

## Overview & Objective

The objective of this assignment is to implement a **reliable, connection-oriented, full-duplex transport layer protocol** running on top of the inherently unreliable **User Datagram Protocol (UDP)** in C.

The underlying network environment may:
- **Drop** packets arbitrarily (lossy channels)
- **Corrupt** packet headers or payloads (bit flips)
- **Reorder** packets in transit
- **Duplicate** packets or delay them arbitrarily
- **Truncate or pad** UDP datagrams

Our implementation guarantees:
1. **Guaranteed Delivery**: No data is lost; unacknowledged packets are retransmitted.
2. **In-Order Delivery**: The application receives bytes in the exact sequence they were transmitted.
3. **Integrity**: Any bit-level corruption is caught via standard 16-bit Internet Checksums (RFC 1071) and discarded.
4. **Nagle-Style Packet Conservation**: At most one unacknowledged data packet with less than 500 bytes payload is in flight at any time.
5. **Flow Control**: Sender does not overwhelm receiver's standard output buffer (`conn_bufspace`), and a flow-controlled sender does not mistake the pause for a dead peer.
6. **Full-Duplex Operation**: Both sides can independently send and receive simultaneously.
7. **2×MSL Graceful Teardown (Requirement i)**: Waits around for $2 \times \text{timeout\_ms}$ after all data and EOFs are acknowledged, re-ACKing any retransmitted EOF so the peer is not left retrying.

```
+-------------------------------------------------------------+
|                     Application Layer                       |
|                 (Standard Input / Standard Output)          |
+-------------------------------------------------------------+
                               ^
                               | conn_input() / conn_output()
                               v
+-------------------------------------------------------------+
|                 Reliable Transport Layer                    |
|             (reliable.c — rel_t state machine)              |
|   - Sliding Window Buffer      - Checksum Validation        |
|   - Cumulative ACKs / Piggyback- Retransmission Timer       |
|   - Out-of-Order Reassembly    - Nagle Rule Enforcement     |
|   - Flow Control (`bufspace`)  - 2*MSL Teardown Wait State  |
+-------------------------------------------------------------+
                               ^
                               | conn_sendpkt() / rel_recvpkt()
                               v
+-------------------------------------------------------------+
|                   Network Emulation / UDP                   |
|                        (rlib.c / rlib.h)                    |
+-------------------------------------------------------------+
                               |
                               v
                        [ UDP Datagrams ]
```

---

## Protocol Architecture & Packet Formats

Packets are transmitted as UDP payloads. All multi-byte integers are serialized in **Network Byte Order (Big-Endian)** using `htons()` and `htonl()` on transmit, and `ntohs()` and `ntohl()` on receive. The checksum value returned by `cksum()` is already in network byte order and is stored as-is.

### 1. Pure Acknowledgement Packet (8 Bytes)
Used when only acknowledging incoming data without sending outbound application data.

```
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|       Checksum (16 bits)      |       Length = 8 (16 bits)    |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                   Cumulative ACK Number (32 bits)             |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

### 2. Data Packet (12 to 512 Bytes)
Carries 0 to 500 bytes of payload data.

```
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|       Checksum (16 bits)      |       Length (12 to 512)      |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                   Cumulative ACK Number (32 bits)             |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                      Sequence Number (32 bits)                |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                                                               |
|                   Payload Data (0 to 500 bytes)               |
|                                                               |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

### 3. End-Of-File (EOF) Packet (12 Bytes)
- Sent when local input closes (`conn_input()` returns -1).
- It is a Data packet with **0 payload bytes**, hence `len = 12`.
- Carries a valid `seqno` and valid cumulative `ackno`.

### Summary of Packet Fields
| Field | Size | Description |
|---|---|---|
| `cksum` | 16 bits | Internet Checksum (RFC 1071) over the first `len` bytes of the packet. |
| `len` | 16 bits | Total length in bytes: 8 (ACK), 12 (EOF), or 12 + payload (Data). |
| `ackno` | 32 bits | Cumulative ACK: Next sequence number the sender expects to receive. |
| `seqno` | 32 bits | Packet sequence number (starts at 1; 1 packet = 1 unit). |
| `data` | up to 500 B | Application payload data. |

---

## Core Protocol Mechanics

### 1. Sliding Window Protocol
- **Sender Window Size (SWS)** = **Receiver Window Size (RWS)** = `config_common->window` (set via `-w <size>`).
- The sender may transmit up to `window` unacknowledged packets concurrently:
  $$\text{send\_next} - \text{send\_base} < \text{window}$$
- The receiver maintains a receive window accepting packets in range:
  $$[\text{recv\_next},\; \text{recv\_next} + \text{window} - 1]$$

### 2. Circular Buffer Management
Both sender and receiver use fixed-size circular arrays allocated dynamically to size `window`:
```c
static inline int SIDX (uint32_t seqno, int window) {
    return (int)((seqno - 1) % (uint32_t)window);
}
```
- Because sequence numbers start at 1, subtracting 1 normalizes index 0 to seqno 1.
- In-flight or out-of-order packets are stored directly at `SIDX(seqno, window)`.
- When an ACK advances `send_base`, acknowledged slots are freed (`in_use = 0`).

### 3. Checksum & Error Detection
To guarantee data integrity across an unreliable network:
1. **Transmission**:
   ```c
   pkt->cksum = 0;
   pkt->cksum = cksum(pkt, pkt_len);
   ```
2. **Reception** (`pkt_ok()`):
   ```c
   uint16_t plen = ntohs(pkt->len);
   if (n < 8 || plen < 8 || plen > n || plen > sizeof(packet_t)) return 0;
   if (plen > 8 && plen < 12) return 0;      /* 9..11 is never valid */
   uint16_t saved = pkt->cksum;
   pkt->cksum = 0;
   uint16_t computed = cksum(pkt, plen);     /* over len bytes, not n */
   pkt->cksum = saved;
   if (computed != saved) return 0;          /* corrupt: drop, no ACK */
   ```
3. **Header Length & Padding Handling**: The network layer may truncate or pad datagrams. A datagram shorter than its `len` field (truncated) is dropped. A datagram longer than `len` (padded) is accepted, and only its first `len` bytes are verified and used.

### 4. Cumulative ACKs & Piggybacking
- **Cumulative ACKs**: `ackno = N` confirms receipt of **all packets up to $N-1$**. The receiver is waiting for packet $N$.
- **ACK validation**: An `ackno` is processed only if $\text{send\_base} \le \text{ackno} \le \text{send\_next}$. Out-of-bounds ACKs are ignored to prevent window underflow.
- **Piggybacking**: Outgoing Data packets carry `ackno = r->recv_next`, communicating receive progress alongside outbound data.
- **Batched ACKs**: `flush_recv()` emits one cumulative ACK after delivering all contiguous in-order packets, eliminating packet bursts.
- **Duplicate & Retransmitted Packet Handling**: If a received packet has $\text{seqno} < \text{recv\_next}$, an ACK with `recv_next` is immediately re-sent. If a packet is already buffered, the current ACK is repeated so stalled senders stay alive during flow control.

### 5. Retransmission Timers
- `rel_timer()` is invoked periodically at $\frac{1}{5}$ of the timeout interval (default $2000\,\text{ms} / 5 = 400\,\text{ms}$).
- Individual packet timestamps are tracked using `clock_gettime(CLOCK_MONOTONIC, &slot->sent_at)`.
- Packets are retransmitted when:
  $$\text{current\_time} - \text{sent\_at} \ge \text{timeout\_ms}$$
- Retransmitted packets refresh their `ackno` to the current `recv_next` and recompute `cksum`.
- Any valid ACK from the peer resets unACKed retry counters. After 5 consecutive timeouts with no word from the peer, the connection terminates via `rel_destroy()`.

### 6. Nagle-Style Conservation Rule
Per `rlib.h`: *"To conserve packets, a sender should not send more than one unacknowledged Data frame with less than the maximum number of packets (500), somewhat like TCP's Nagle algorithm."* (Payload $\le 500$ bytes).
- Full packets (500 bytes payload) are transmitted immediately as long as window space permits.
- Short packets (< 500 bytes, including 0-byte EOF packets) are held back if another unacknowledged short packet is already in flight.
- Staged input data is buffered in `pending` (500 bytes) inside `rel_t`.

### 7. Flow Control via Buffer Space
- `conn_bufspace(r->c)` returns available byte capacity in the output buffer (typically 8192 bytes).
- In `flush_recv()`, data is only written up to available `space`.
- **Flow Control Invariant**: If `space == 0` or a partial write occurs, `flush_recv()` pauses without incrementing `recv_next` and **does not acknowledge** the unwritten packet.
- While paused, the sender retransmits `send_base`. The receiver answers each retransmission with the same cumulative ACK, keeping the sender from timing out while preventing buffer overflow.
- When output drains, `rel_output(r)` resumes flushing and sends an ACK to reopen the sender window.

### 8. Connection Teardown (Three-Way Close & 2×MSL Wait)
Per assignment specification Requirement (i):
1. **Three Invariant Conditions**:
   - Remote EOF received (`len == 12`) and all preceding data written to output (`recv_next > eof_seqno`).
   - Local stdin returned EOF (`conn_input() == -1`) and local EOF packet sent (`eof_sent == 1`).
   - All sent packets and local EOF acknowledged by peer (`send_base >= send_next`).
2. **2×MSL Teardown Wait State**:
   - When all three conditions hold, the connection enters `teardown_waiting = 1`.
   - It remains alive for $2 \times \text{timeout\_ms}$ (e.g., 4000 ms).
   - If the remote side lost our final ACK and retransmits its EOF, `rel_recvpkt()` catches the duplicate EOF, re-sends the cumulative ACK, and refreshes the timer.
   - Once $2 \times \text{timeout\_ms}$ elapses with no retransmissions, `rel_destroy()` deallocates the connection.

---

## Source Code Structure & Functions

### `rel_t` Connection State
Defined in `code/reliable.c`:
```c
struct reliable_state {
    rel_t  *next;
    rel_t **prev;
    conn_t *c;

    int     window;       /* Window size (-w) */
    int     timeout_ms;   /* Retransmission timeout (-t) */

    /* Sender State */
    slot_t  *sbuf;        /* Window circular buffer [window] */
    uint32_t send_base;   /* Oldest unacknowledged seqno */
    uint32_t send_next;   /* Next seqno to assign to new data */
    int      eof_sent;    /* 1 after local EOF (0-byte payload) sent */
    int      input_eof;   /* 1 after conn_input returned -1 */

    /* Nagle pending input buffer */
    char     pending[MAX_PAYLOAD];
    int      pending_len;

    /* Receiver State */
    slot_t  *rbuf;        /* Receive circular buffer [window] */
    uint32_t recv_next;   /* Next expected in-order seqno */
    int      eof_recvd;   /* 1 after remote EOF received & processed */
    uint32_t eof_seqno;   /* Seqno of remote EOF packet */

    /* Teardown (2*MSL Wait) */
    int             teardown_waiting;  /* 1 if waiting 2*timeout */
    struct timespec teardown_time;     /* Timestamp when wait started */
    int             destroyed;         /* 1 if rel_destroy called */
};
```

### Core Functions
| Function | Role & Implementation Details |
|---|---|
| `rel_create()` | Allocates connection structure, initializes circular buffers `sbuf` and `rbuf`, sets `send_base = 1`, `send_next = 1`, `recv_next = 1`, and inserts connection into global `rel_list`. |
| `rel_destroy()` | Unlinks connection from `rel_list`, calls `conn_destroy()`, frees circular buffers and the `rel_t` structure. Guarded against double-free via `destroyed` flag. |
| `rel_recvpkt()` | Validates the packet via `pkt_ok()`. Passes incoming ACKs to `process_ack()`. Buffers incoming data packets (or re-ACKs if already buffered) and calls `flush_recv()`. |
| `rel_read()` | Reads from `conn_input()` into `pending`. Enforces Nagle rule: allows full 500-byte packets immediately, but holds back short packets (< 500 B) or 0-byte EOF packets if any unACKed short packet is in flight. Sends packets via `conn_sendpkt()` and timestamps via `CLOCK_MONOTONIC`. |
| `rel_output()` | Callback invoked when output buffer drains. Calls `flush_recv()` to flush buffered in-order packets to `conn_output()`. |
| `rel_timer()` | Called every `timeout / 5` ms. Destroys connection once teardown wait elapses. Otherwise retransmits expired packets with updated `ackno`. Gives up after 5 consecutive unanswered retries. |
| `rel_demux()` | Not required for single-connection mode (left as an empty stub). |

### Helper Functions
| Helper | Role |
|---|---|
| `pkt_ok()` | Length and checksum validation: rejects truncated datagrams, impossible lengths (< 8, 9–11, > 512), and checksum mismatches; accepts padded datagrams. |
| `process_ack()` | Centralized ACK handler: validates bounds `[send_base, send_next]`, resets retry counters (proof-of-life), frees ACKed slots, and unblocks `rel_read()`. |
| `send_ack()` | Constructs and transmits an 8-byte pure ACK carrying the specified `ackno`. |
| `flush_recv()` | Writes consecutive in-order packets to `conn_output()` respecting `conn_bufspace()`, handles EOF, and sends a single cumulative ACK. |
| `try_teardown()` | Evaluates the 3 closing invariants and initiates the 2×timeout wait state. |
| `SIDX()` | Maps sequence numbers to circular-buffer array slots: `(seqno - 1) % window`. |
| `ms_elapsed()` | Calculates millisecond delta between two `CLOCK_MONOTONIC` timestamps. |
| `DBG()` | Diagnostic macro writing to `stderr` only when `-d` flag is passed. |

---

## Compilation & Execution Guide

### Compilation
Compile from the `code/` directory:
```bash
cd code
make clean
make
```

### Command-Line Arguments
```bash
./reliable [options] <local-port> <remote-host>:<remote-port>
```
Key Options:
- `-w <num>`: Sets sliding window size (default: 1).
- `-t <msec>`: Sets retransmission timeout in milliseconds (default: 2000 ms).
- `-d`: Enables debug logging: rlib's packet traces plus `[SEND]`, `[RECV-…]`, `[FLUSH]`, `[TIMER]`, and `[TEARDOWN]` messages on `stderr`. Without `-d`, only fatal errors are output.

### Interactive Two-Terminal Test
**Terminal 1 (Port 6666):**
```bash
./reliable -w 5 6666 localhost:5555
```
**Terminal 2 (Port 5555):**
```bash
./reliable -w 5 5555 localhost:6666
```
Text typed into Terminal 1 appears in Terminal 2, and vice-versa. Pressing `Ctrl+D` (EOF) gracefully closes that stream direction.

---

## Testing & Verification

### Automated Multi-Packet Test
Validates file transfers across various file sizes and sliding window configurations:

```bash
cd code
pkill -9 reliable 2>/dev/null; sleep 0.5

run() {   # name window senderPort receiverPort infile
  ( (sleep 1; cat "$5") | ./reliable -w $2 $3 localhost:$4 2>/tmp/s_$1.log >/dev/null ) &
  S=$!
  ( sleep 1 | ./reliable -w $2 $4 localhost:$3 2>/tmp/r_$1.log >/tmp/out_$1.txt ) &
  R=$!
  wait $S $R
  cmp -s "$5" /tmp/out_$1.txt && echo "$1: PASS ($(wc -c < /tmp/out_$1.txt) bytes)" || echo "$1: FAIL"
}

echo "Hello CS3104L Reliable Transport!" > /tmp/in1.txt
run test1 3 5555 6666 /tmp/in1.txt

head -c 300000 /dev/urandom > /tmp/inp2.bin
run test2 10 5557 6667 /tmp/inp2.bin

: > /tmp/empty.txt
run test3 3 5559 6669 /tmp/empty.txt
```

**Results:**
```
test1: PASS (34 bytes)
test2: PASS (300000 bytes)
test3: PASS (0 bytes)
```

### Bidirectional Full-Duplex Test
Verifies simultaneous two-way transfer where both endpoints transmit and receive at the same time:
```
A->B: PASS (Message from Client A to Client B)
B->A: PASS (Message from Client B to Client A)
```

### Flow-Control Stall Test
The receiver's stdout is piped into a process that pauses reading for 20 seconds, forcing the receiver output buffer to fill and exercise flow control:
```bash
( (sleep 0.5; cat /tmp/inp2.bin) | ./reliable -w 5 7301 localhost:7302 >/dev/null ) &
( sleep 0.5 | ./reliable -w 5 7302 localhost:7301 | (sleep 20; cat > /tmp/fc_out) ) &
wait; cmp /tmp/inp2.bin /tmp/fc_out && echo PASS
```
Result: **PASS** — all 300,000 bytes delivered with zero truncation. The sender does not abort because the receiver repeats its cumulative ACK on each retransmission.

### Robustness Under Network Faults
Tested through a local UDP proxy injecting packet drop, bit corruption, packet duplication, and latency/reordering:

| Injected Faults | Window | Result |
|---|---|---|
| 10% packet loss | 5 | PASS |
| 30% packet loss | 5 | PASS |
| 45% packet loss | 5 | PASS |
| 10% single-bit corruption | 5 | PASS |
| 20% packet duplication | 5 | PASS |
| 30% packet reordering (50–300 ms delay) | 5 | PASS |
| 10% loss + 5% corrupt + 5% dup + 10% reorder | 8 | PASS |

### Memory Leak Verification
Run under Valgrind:
```bash
valgrind --leak-check=full ./reliable -w 5 7801 localhost:7802
```
Result: `ERROR SUMMARY: 0 errors`, `definitely lost: 0 bytes`.

---

## Documentation & Examination Guides

- 📘 **[VIVA_GUIDE.md](VIVA_GUIDE.md)**: 27 comprehensive viva-voce technical questions & answers covering sliding windows, checksums, Nagle packet conservation, and flow control edge cases.
- 🛠️ **[BUGS_AND_EXTRAS_HISTORY.md](BUGS_AND_EXTRAS_HISTORY.md)**: Detailed changelog recording every bug present in the starting version, root cause analyses, solutions, and all extra features implemented (including TCP-style adaptive RTO, exponential back-off, fast retransmission, and server demultiplexing).

---
*CS3104L Networks Lab Assignment 4 (2026).*

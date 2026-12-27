# Assignment 4 — Optional Extensions (`reliable_extra.c`)

These features go **beyond the handout**. They live in a separate file and build into a separate binary, so the graded submission (`code/reliable.c` → `./reliable`) is unchanged.

| File | Purpose |
|---|---|
| `code/reliable_extra.c` | Extended implementation: everything in `reliable.c` plus the four features below |
| `code/Makefile.extra` | Builds `./reliable_extra` (and `./reliable_asan`); does not touch the normal `Makefile` |
| `tests/proxy.py` | UDP fault-injection proxy: drops, corrupts, duplicates and reorders packets |
| `tests/run_fault_tests.sh` | Runs 7 fault scenarios plus a flow-control stall test against any binary |
| `tests/server_mode_test.py` | Runs several TCP clients through `-c` / `-s` server mode at once |

`rlib.c` and `rlib.h` are not modified.

---

## Build and run

```bash
cd code
make                          # graded build  -> ./reliable
make -f Makefile.extra        # extended      -> ./reliable_extra
make -f Makefile.extra asan   # AddressSanitizer build -> ./reliable_asan
```

`./reliable_extra` takes exactly the same options as `./reliable` (`-w`, `-t`, `-d`) and speaks the same packet format. The two binaries interoperate.

```bash
# Terminal 1                               # Terminal 2
./reliable_extra -w 5 6666 localhost:5555  ./reliable_extra -w 5 5555 localhost:6666
```

Run the test suites:

```bash
tests/run_fault_tests.sh code/reliable          # graded version
tests/run_fault_tests.sh code/reliable_extra    # extended version
python3 tests/server_mode_test.py code/reliable_extra 3 40000
```

---

## 1. Adaptive retransmission timeout

**What:** instead of always waiting the fixed `-t` value, the sender measures round-trip times and computes its timeout from them, like TCP (RFC 6298).

**How** (`rtt_sample()`, all values in ms):

```
first sample R:   SRTT = R          RTTVAR = R / 2
later samples:    RTTVAR = 3/4 RTTVAR + 1/4 |SRTT - R|
                  SRTT   = 7/8 SRTT   + 1/8 R
RTO = SRTT + 4 * RTTVAR,  clamped to [timer tick, -t value]
```

- A sample is taken when an ACK advances `send_base`, from the newest packet it covers (`first_sent` → now).
- **Karn's rule:** no sample from a packet that was ever retransmitted, because we cannot tell which copy the ACK answers.
- **Lower bound** = the `rel_timer()` tick (`timeout / 5`, 400 ms by default). The timer cannot notice an expiry sooner than that anyway.
- **Upper bound** = the `-t` value, so a first transmission is never left unacknowledged for longer than the handout's timeout.
- New packets record the current RTO in `slot->rto_cur`; `rel_timer()` compares each packet's age against its own `rto_cur`.

## 2. Exponential back-off

Each time the same packet times out, its `rto_cur` doubles, capped at `8 × timeout` (16 s by default). This stops a sender flooding a congested link or a stalled receiver. A packet's first retransmission still happens after one RTO. The give-up rule is unchanged: 5 consecutive timeouts with no ACK at all from the peer.

## 3. Fast retransmit

**Receiver side:** when a packet arrives out of order (a gap before it), the receiver immediately sends an ACK for `recv_next`. That is a duplicate of its previous ACK and tells the sender something is missing.

**Sender side:** on the 3rd duplicate pure ACK for `send_base` (`DUPACK_THRESH`), the sender resends `send_base` at once instead of waiting for the timer. The counter resets when `send_base` advances, so this fires at most once per lost packet. Fast retransmissions do not count towards the give-up limit.

ACKs stay cumulative, as requirement (d) demands; no selective-ACK information is added.

## 4. Server mode (`rel_demux()`)

`rlib` has two extra modes: `-c` (accept TCP connections and tunnel each over UDP) and `-s` (one UDP port serving many peers, relaying each to a TCP server). In server mode all packets arrive on one socket, so `rlib` calls `rel_demux()` instead of `rel_recvpkt()`.

`rel_demux()`:
1. Looks for a connection whose stored peer address matches the sender (`addreq()`).
2. If none exists, it accepts only a valid data packet with seqno 1 (the start of a connection), and calls `rel_create(NULL, addr, cc)`. `rel_create()` then calls `conn_create()` and stores the peer address.
3. Passes the packet to `rel_recvpkt()`.

```bash
./reliable_extra -s 9101 localhost:9201   # UDP 9101 -> TCP server on 9201
./reliable_extra -c 9301 localhost:9101   # TCP clients connect to 9301
```

Limitation: if a peer reuses the same address and port after its connection was torn down, a fresh seqno-1 packet starts a new connection. That is the intended behaviour, but a very late duplicate of an old seqno-1 packet would also open one.

---

## Test results (18 Oct 2026, Linux x86-64, gcc)

**Fault-injection suite** (`run_fault_tests.sh`, 50 KB random file):

| Scenario | `reliable` | `reliable_extra` |
|---|---|---|
| Clean, window 1 | PASS | PASS |
| 10% loss | PASS | PASS |
| 30% loss | PASS | PASS |
| 10% single-bit corruption | PASS | PASS |
| 20% duplication | PASS | PASS |
| 30% reordering | PASS | PASS |
| Mixed 10/5/5/10%, window 8 | PASS | PASS |
| Flow-control stall (stdout not read for 20 s) | PASS | PASS |

**Speed under loss** (200 KB, window 8, only loss injected, two random seeds each):

| Loss | `reliable` | `reliable_extra` | Fast retransmits (extra) |
|---|---|---|---|
| 5% | 32.5 s, 40.5 s | 5.6 s, 4.8 s | 16, 15 |
| 15% | 72.6 s, 68.6 s | 13.6 s, 15.2 s | 40, 49 |

The extended version is about 5–7× faster. On localhost the measured RTT is under 1 ms, so the adaptive RTO drops to its 400 ms floor instead of 2000 ms, and fast retransmit repairs most single losses without any timeout.

**Other checks:**

| Check | Result |
|---|---|
| Server mode, 3 simultaneous clients × 40 KB | PASS (3/3 intact); graded `reliable` fails as expected (stub `rel_demux`) |
| `reliable_extra` ↔ graded `reliable`, mixed faults, both directions | PASS |
| AddressSanitizer build, 100 KB under 10% loss + corruption + reorder | PASS, 0 ASan / LeakSanitizer reports |

---

## Why these are not in the graded `reliable.c`

- Requirement (g) describes retransmitting after the configured timeout. The adaptive RTO retransmits *sooner* than `-t` on fast links, which is better engineering but differs from the letter of the spec.
- Requirement (h)'s "retry at least 5 times" still holds, but back-off makes those retries take much longer (up to ~62 s instead of ~12 s).
- `rel_demux()` is explicitly not required.

If the evaluator asks for extras, demo `./reliable_extra` side by side with `./reliable` using `run_fault_tests.sh` and the speed table above.

---

## Viva questions on the extensions

**Q: Why multiply RTTVAR by 4 in the RTO?**
RTT varies. Adding four mean deviations keeps spurious timeouts rare even when delay jumps, while SRTT alone would fire on roughly half of all packets.

**Q: What is Karn's rule and why is it needed?**
If a packet was sent twice and an ACK comes back, we cannot tell whether it answers the first or second copy. Using such a sample could badly underestimate or overestimate the RTT, so retransmitted packets are never sampled.

**Q: Why wait for 3 duplicate ACKs instead of 1?**
Reordering alone can produce one or two duplicates. Three duplicates make it likely the packet is really lost rather than just late, which avoids needless retransmissions.

**Q: Why does fast retransmit need the receiver to ACK out-of-order packets?**
In `reliable.c` the receiver only ACKs when it delivers data, so a gap produces no ACKs at all and the sender learns of loss only by timeout. ACKing every out-of-order arrival gives the sender the duplicate ACKs it needs.

**Q: Why cap the back-off?**
Without a cap the timeout would grow without limit (2, 4, 8, 16, 32 s…). A cap keeps recovery reasonably quick once the network or receiver recovers.

**Q: How does `rel_demux()` tell connections apart?**
By the peer's full address (IP and UDP port) via `addreq()`. Each client in `-c` mode uses its own UDP socket, so each has a distinct source port.

#!/usr/bin/env bash
# Fault-injection test suite for the reliable transport.
#
# usage: tests/run_fault_tests.sh [path/to/reliable-binary] [size-in-bytes]
#   default binary: code/reliable      default size: 50000
#
# Each test sends a random binary file from A to B through tests/proxy.py,
# which drops / corrupts / duplicates / reorders packets, then checks the
# output with cmp.  It also runs a flow-control stall test (B's stdout is
# not read for 20 s).  Needs python3.

HERE="$(cd "$(dirname "$0")" && pwd)"
BIN="${1:-$HERE/../code/reliable}"
SIZE="${2:-50000}"
TMP="$(mktemp -d)"
trap 'pkill -P $$ 2>/dev/null; rm -rf "$TMP"' EXIT

[ -x "$BIN" ] || { echo "binary not found: $BIN (run make first)"; exit 1; }
head -c "$SIZE" /dev/urandom > "$TMP/in.bin"
PASS=0; FAIL=0

# run_case NAME LOSS CORRUPT DUP REORDER WINDOW BASEPORT
run_case() {
  local name=$1 p=$7 k=$7   # k: filename key (names may contain /)
  python3 "$HERE/proxy.py" $p $((p+100)) $((p+1)) $((p+101)) $2 $3 $4 $5 7 150 \
      2>"$TMP/proxy_$k.log" &
  local P=$!
  sleep 0.3
  ( (sleep 0.5; cat "$TMP/in.bin") | timeout 140 "$BIN" -w $6 $p localhost:$((p+100)) \
      2>"$TMP/a_$k.log" >/dev/null ) &
  local A=$!
  ( sleep 0.5 | timeout 140 "$BIN" -w $6 $((p+1)) localhost:$((p+101)) \
      2>"$TMP/b_$k.log" >"$TMP/out_$k" ) &
  local B=$!
  wait $A $B
  kill $P 2>/dev/null; wait $P 2>/dev/null
  if cmp -s "$TMP/in.bin" "$TMP/out_$k"; then
    printf "%-34s PASS\n" "$name"; PASS=$((PASS+1))
  else
    printf "%-34s FAIL (%s of %s bytes)\n" "$name" "$(wc -c < "$TMP/out_$k")" "$SIZE"
    FAIL=$((FAIL+1))
  fi
}

echo "Binary: $BIN   file size: $SIZE bytes"
echo "-------------------------------------------------"
run_case "clean, window 1"              0    0    0    0    1 7100 &
run_case "10% loss"                     0.10 0    0    0    5 7110 &
run_case "30% loss"                     0.30 0    0    0    5 7120 &
run_case "10% bit corruption"           0    0.10 0    0    5 7130 &
run_case "20% duplication"              0    0    0.20 0    5 7140 &
run_case "30% reordering"               0    0    0    0.30 5 7150 &
run_case "mixed (10/5/5/10%), window 8" 0.10 0.05 0.05 0.10 8 7160 &
wait

# Flow-control stall: B's output is not read for 20 s
( (sleep 0.5; cat "$TMP/in.bin") | timeout 120 "$BIN" -w 5 7201 localhost:7202 \
    2>"$TMP/fc_a.log" >/dev/null ) &
A=$!
( sleep 0.5 | timeout 120 "$BIN" -w 5 7202 localhost:7201 2>"$TMP/fc_b.log" \
    | (sleep 20; cat > "$TMP/out_fc") ) &
B=$!
wait $A $B
if cmp -s "$TMP/in.bin" "$TMP/out_fc"; then
  printf "%-34s PASS\n" "flow-control stall (20 s)"
else
  printf "%-34s FAIL\n" "flow-control stall (20 s)"
fi
echo "-------------------------------------------------"
echo "Done.  (Individual case results above; parallel cases print in finish order.)"

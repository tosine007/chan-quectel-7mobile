#!/bin/bash
# shellcheck disable=SC2034 # variables read by the checks, which are eval-ed strings
# 7mobile: tools/7mobile/7mobile-quectel-id against a fake sysfs tree and the simulated EC25 (test/sim/fake_ec25.py).
# No udev needed. Exit status 0 when every check passed.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
ID="$ROOT/tools/7mobile/7mobile-quectel-id"
T=$(mktemp -d)
PIDS=()
trap 'kill "${PIDS[@]}" $(jobs -p) 2>/dev/null; rm -rf "$T"' EXIT
export SYSFS="$T/sys" CACHE="$T/run" AT_TIMEOUT=1
IMEI=861234567890002
ok=0
fail=0
check() { if eval "$1"; then ok=$((ok + 1)); echo "  ok    $2"; else fail=$((fail + 1)); echo "  FAIL  $2"; fi; }

# A module in USB socket 1-1.3 (device number 7): its AT port, interface 2, and its sound card, interface 4
USB=/devices/pci0000:00/0000:00:14.0/usb1/1-1/1-1.3
TTY=$USB/1-1.3:1.2/ttyUSB2/tty/ttyUSB2
CARD=$USB/1-1.3:1.4/sound/card1
mkdir -p "$SYSFS$USB/1-1.3:1.2/ttyUSB2/tty/ttyUSB2" "$SYSFS$CARD"
echo 7 > "$SYSFS$USB/devnum"
echo Android > "$SYSFS$CARD/id"

modem() { # starts the simulated module (in this shell, so it is stopped at the end); sets PORT to its AT port
    python3 "$ROOT/test/sim/fake_ec25.py" --iccid 8923401000000000012 --imsi 621300000000011 --imei "$1" --state "$T/modem-$1.json" > "$T/ports-$1" 2>/dev/null &
    PIDS+=($!)
    for _ in $(seq 50); do [ -s "$T/ports-$1" ] && break; sleep 0.1; done
    PORT=$(python3 -c "import json,sys;print(json.load(open(sys.argv[1]))['data'])" "$T/ports-$1")
}

echo "the sound card announced first: nothing to name it with yet"
"$ID" card "$CARD"
check '[ "$(cat "$SYSFS$CARD/id")" = Android ]' 'the card keeps its name'

echo "the AT port: asked once"
modem $IMEI
OUT=$("$ID" tty "$PORT" "$TTY")
check '[ "$OUT" = "QUECTEL_IMEI=$IMEI" ]' "QUECTEL_IMEI printed ($OUT)"
check '[ "$(cat "$CACHE/1-1.3-7.imei")" = $IMEI ]' 'the IMEI cached under the USB device and its number'
check '[ "$(cat "$SYSFS$CARD/id")" = Q61234567890002 ]' 'the sound card named Q<IMEI[1:]>'
check 'grep -q "AT+CGSN" "$T/modem-$IMEI.json"' 'the module asked AT+CGSN'

echo "a later event (udevadm trigger) while the port is held: the cache, the port never opened"
python3 -c "
import fcntl, os, sys, termios, time
fd = os.open(sys.argv[1], os.O_RDWR | os.O_NOCTTY)
fcntl.ioctl(fd, termios.TIOCEXCL)  # as chan_quectel does (tty.c): exclusive, and locked
fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
open(sys.argv[2], 'w').close()
time.sleep(30)" "$PORT" "$T/held" 2>/dev/null &
PIDS+=($!)
HELD=$PORT
for _ in $(seq 50); do [ -e "$T/held" ] && break; sleep 0.1; done
BEFORE=$(python3 -c "import json,sys;print(len(json.load(open(sys.argv[1]))['seen']))" "$T/modem-$IMEI.json")
OUT=$("$ID" tty "$PORT" "$TTY")
AFTER=$(python3 -c "import json,sys;print(len(json.load(open(sys.argv[1]))['seen']))" "$T/modem-$IMEI.json")
check '[ "$OUT" = "QUECTEL_IMEI=$IMEI" ]' 'the same IMEI'
check '[ "$BEFORE" = "$AFTER" ]' 'nothing sent to the module'

echo "held and not cached: no IMEI, and quickly"
rm -f "$CACHE"/*.imei
START=$(date +%s)
OUT=$("$ID" tty "$HELD" "$TTY")
check '[ -z "$OUT" ]' 'no QUECTEL_IMEI (no symlink rather than a wrong one)'
check '[ "$(python3 -c "import json,sys;print(len(json.load(open(sys.argv[1]))[\"seen\"]))" "$T/modem-$IMEI.json")" = "$AFTER" ]' 'nothing sent to the held port, even as root'
check '[ $(( $(date +%s) - START )) -le 3 ]' 'answered within 3 s'

echo "unplugged, and another module put in the same socket (a new device number)"
"$ID" forget "$TTY"
check '! ls "$CACHE"/1-1.3-*.imei >/dev/null 2>&1' 'the cache forgotten'
IMEI2=861234567890010
modem $IMEI2
PORT2=$PORT
echo 8 > "$SYSFS$USB/devnum"
echo "1-1.3-7 stale" > /dev/null
echo $IMEI > "$CACHE/1-1.3-7.imei" # a stale entry from before, as if the remove was missed
OUT=$("$ID" tty "$PORT2" "$TTY")
check '[ "$OUT" = "QUECTEL_IMEI=$IMEI2" ]' "the new module's own IMEI ($OUT)"
check '[ "$(cat "$SYSFS$CARD/id")" = Q61234567890010 ]' 'its sound card renamed'

echo "an answer that is not an IMEI (bad check digit)"
echo 9 > "$SYSFS$USB/devnum"
modem 861234567890001
PORT3=$PORT
OUT=$("$ID" tty "$PORT3" "$TTY")
check '[ -z "$OUT" ]' 'refused'
check '[ ! -e "$CACHE/1-1.3-9.imei" ]' 'not cached'

echo "not a USB device"
OUT=$("$ID" tty /dev/null /devices/virtual/tty/ttyS0)
check '[ -z "$OUT" ]' 'nothing'

echo "done $((ok + fail)) checks: $ok OK $fail FAILS"
[ $fail -eq 0 ]

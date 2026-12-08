#!/bin/bash
# shellcheck disable=SC2034 # variables read by the checks, which are eval-ed strings
# 7mobile: tools/7mobile/7mobile-ec25-preflight against the simulated EC25 (test/sim/fake_ec25.py). Exit status 0 when
# every check passed.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
PF="$ROOT/tools/7mobile/7mobile-ec25-preflight"
T=$(mktemp -d)
PIDS=()
trap 'kill "${PIDS[@]}" 2>/dev/null; rm -rf "$T"' EXIT
export STATE="$T/state" SETTINGS="$T/ec25.conf" AT_TIMEOUT=1
IMEI=861234567890002
ok=0
fail=0
check() { if eval "$1"; then ok=$((ok + 1)); echo "  ok    $2"; else fail=$((fail + 1)); echo "  FAIL  $2"; fi; }

N=0
modem() { # starts a simulated module with these options; sets PORT and MS (its state file)
    N=$((N + 1))
    MS="$T/modem$N.json"
    python3 "$ROOT/test/sim/fake_ec25.py" --iccid 8923401000000000012 --imsi 621300000000011 --imei "$IMEI" --state "$MS" "$@" > "$T/ports$N" 2>/dev/null &
    PIDS+=($!)
    for _ in $(seq 50); do [ -s "$T/ports$N" ] && break; sleep 0.1; done
    PORT=$(python3 -c "import json,sys;print(json.load(open(sys.argv[1]))['data'])" "$T/ports$N")
}
mq() { python3 -c "import json,sys;m=json.load(open(sys.argv[1]));print(eval(sys.argv[2]))" "$MS" "$1"; }
sq() { python3 -c "import json,sys;m=json.load(open(sys.argv[1]));print(eval(sys.argv[2]))" "$STATE/$IMEI.json" "$1"; }
no_sim_commands() { [ "$(mq "[c for c in m['seen'] if c.startswith(('AT+CPIN','AT+CLCK','AT+CPWD','AT+QPINC'))]")" = "[]" ]; }

echo "a module as from the factory, checked only"
modem
OUT=$("$PF" --check "$PORT"); RC=$?
check '[ $RC = 1 ]' "--check: something to change (exit $RC)"
check 'grep -q "would send AT+QCFG=\"USBCFG\",0x2C7C,0x0125,1,1,1,1,1,0,1" <<<"$OUT"' 'it would switch USB audio on, the other USB functions kept'
check 'grep -q "would send AT+QMBNCFG=\"AutoSel\",1" <<<"$OUT" && grep -q "would send AT+QCFG=\"ims\",1" <<<"$OUT" && grep -q "would send AT+CGDCONT=5,\"IPV4V6\",\"ims\"" <<<"$OUT"' 'and VoLTE: the MBN profile, IMS, the IMS context'
check 'grep -q "would send AT+QRXGAIN=16384" <<<"$OUT" && grep -q "would send AT+QMIC=4096,4096" <<<"$OUT"' 'and the gains'
check '[ "$(mq "m[\"nv\"][\"uac\"], \"AT&W\" in m[\"seen\"]")" = "(0, False)" ]' 'nothing written'

echo "the same module, set up"
OUT=$("$PF" "$PORT"); RC=$?
check '[ $RC = 2 ]' "restarting (exit $RC)"
V=$(mq "m['nv'] == {**m['nv'], 'uac': 1, 'autosel': 1, 'ims': 1, 'ctx5': ['IPV4V6', 'ims'], 'rxgain': 16384, 'mic': [4096, 4096], 'urcport': 'usbat'}")
check '[ "$V" = True ]' 'every setting made'
V=$(mq "m['seen'][-2:] == ['AT&W', 'AT+CFUN=1,1']")
check '[ "$V" = True ]' 'saved (AT&W), then the module restarted'
check '[ "$(mq "m[\"resets\"]")" = 1 ] && [ "$(cat "$STATE/$IMEI.resets")" = 1 ]' 'one restart, counted'
check '[ "$(sq "m[\"status\"]")" = restarting ]' 'its state: restarting'
V=$(sq "m['iccid']")
check '[ "$V" = 8923401000000000012 ]' 'with the ICCID already'
check 'no_sim_commands' 'no SIM command sent'

echo "back from its restart: nothing to change, ready"
OUT=$("$PF" "$PORT"); RC=$?
check '[ $RC = 0 ]' "ready (exit $RC)"
check '[ "$(mq "m[\"resets\"]")" = 1 ]' 'not restarted again'
V=$(mq "m['seen'][-3:] == ['AT+QPCMV=0', 'AT+QPCMV=1,2', 'AT+QCFG=\"ims\"']")
check '[ "$V" = True ]' 'USB audio voice cycled (QPCMV 0, then 1,2)'
V=$(sq "(m['status'], m['imei'], m['eux'], m['uac'], m['volte'], m['ims_registered']) == ('ready', '$IMEI', True, True, True, False)")
check '[ "$V" = True ]' 'its state: ready, EC25-EUX, USB audio, VoLTE (IMS not registered: its SIM is locked)'
check '[ ! -e "$STATE/$IMEI.resets" ]' 'its restart count cleared'
V=$(sq "m['iccid']")
check '[ "$V" = 8923401000000000012 ]' "the SIM's ICCID recorded (before its PIN): $V"
check '[ "$("$PF" --check "$PORT" >/dev/null; echo $?)" = 0 ]' '--check: nothing to change'
check 'no_sim_commands' 'still no SIM command'

echo "a module set up already"
modem --configured
OUT=$("$PF" "$PORT"); RC=$?
check '[ $RC = 0 ] && [ "$(mq "\"AT&W\" in m[\"seen\"], m[\"resets\"]")" = "(False, 0)" ]' "ready at once, not restarted (exit $RC)"

echo "a module that does not keep its settings"
rm -rf "$STATE"
modem --stubborn
R1=$("$PF" "$PORT" >/dev/null; echo $?)
R2=$("$PF" "$PORT" >/dev/null; echo $?)
OUT=$("$PF" "$PORT"); R3=$?
check '[ "$R1 $R2 $R3" = "2 2 6" ]' "restarted twice, then failed ($R1 $R2 $R3)"
check '[ "$(mq "m[\"resets\"]")" = 2 ]' 'never a third restart'
check '[ "$(sq "m[\"status\"]")" = failed ]' 'its state: failed'

echo "a port chan_quectel holds"
rm -rf "$STATE"
modem --configured
python3 -c "
import fcntl, os, sys, termios, time
fd = os.open(sys.argv[1], os.O_RDWR | os.O_NOCTTY)
fcntl.ioctl(fd, termios.TIOCEXCL)
fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
open(sys.argv[2], 'w').close()
time.sleep(30)" "$PORT" "$T/held" 2>/dev/null &
PIDS+=($!)
for _ in $(seq 50); do [ -e "$T/held" ] && break; sleep 0.1; done
OUT=$("$PF" "$PORT"); RC=$?
check '[ $RC = 3 ] && [ "$(mq "m[\"seen\"]")" = "[]" ]' "busy: nothing sent, even as root (exit $RC)"

echo "a module not answering"
modem --no-reply
START=$(date +%s)
OUT=$("$PF" "$PORT"); RC=$?
check '[ $RC = 4 ] && [ $(( $(date +%s) - START )) -le 4 ]' "not answering, given up quickly (exit $RC)"

echo "another module"
modem --model EG91 --configured
OUT=$("$PF" "$PORT"); RC=$?
check '[ $RC = 5 ] && ! grep -q "AT+Q" <<<"$(mq "m[\"seen\"]")"' "not an EC25: left as it is (exit $RC)"

echo "an EC25 that is not an EUX"
modem --configured --firmware EC25EFAR06A11M4G
OUT=$("$PF" "$PORT"); RC=$?
check '[ $RC = 0 ] && grep -q "not an EC25-EUX" <<<"$OUT" && [ "$(sq "m[\"eux\"]")" = False ]' "set up, with a warning (exit $RC)"

echo "USB audio off by setting (UAC=0)"
echo UAC=0 > "$SETTINGS"
modem --configured
OUT=$("$PF" "$PORT"); RC=$?
check '[ $RC = 2 ] && [ "$(mq "m[\"nv\"][\"uac\"]")" = 0 ]' "USB audio switched off, the module restarted (exit $RC)"
OUT=$("$PF" "$PORT"); RC=$?
check '[ $RC = 0 ] && [ "$(mq "[c for c in m[\"seen\"] if c.startswith(\"AT+QPCMV=\")]")" = "[]" ]' 'then ready, with no USB voice cycle'
rm -f "$SETTINGS"

echo "several modules: the worst status"
modem --configured
P1=$PORT
modem --no-reply
P2=$PORT
"$PF" "$P1" "$P2" >/dev/null; RC=$?
check '[ $RC = 4 ]' "exit $RC"

echo "done $((ok + fail)) checks: $ok OK $fail FAILS"
[ $fail -eq 0 ]

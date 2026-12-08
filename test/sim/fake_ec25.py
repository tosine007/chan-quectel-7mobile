#!/usr/bin/env python3
"""A Quectel EC25-EUX with a SIM in it, on two pseudo-terminals (data and audio), for the SIM lock's end-to-end test
(test/sim/e2e.py): answers chan_quectel's start-up, holds a SIM with a PIN, 3 PIN attempts then its PUK, and re-locks
the SIM when reset (AT+CFUN=1,1), telling the driver so ("+CPIN: SIM PIN") as a rebooting modem does. Commands it
does not model (chan_quectel's many Quectel settings) are answered OK.

Prints {"data": "/dev/pts/N", "audio": "/dev/pts/M"} on its first line, then serves until killed. After each command it
writes its state (the SIM's PIN, attempts, lock, and every command it received) to --state as JSON.
"""
import argparse
import json
import os
import pty
import re
import select
import sys
import termios
import time
import tty


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--iccid', required=True)
    ap.add_argument('--imsi', required=True)
    ap.add_argument('--imei', required=True)
    ap.add_argument('--pin', default='1234')
    ap.add_argument('--puk', default='12345678')
    ap.add_argument('--pin-off', action='store_true')
    ap.add_argument('--tries', type=int, default=3)
    ap.add_argument('--state', required=True)
    a = ap.parse_args()

    sim = {'pin': a.pin, 'puk': a.puk, 'enabled': not a.pin_off, 'tries': a.tries, 'puk_tries': 10, 'unlocked': False, 'resets': 0}
    seen = []

    def state():
        if sim['puk_tries'] == 0:
            return 'BLOCKED'
        if sim['tries'] == 0:
            return 'SIM PUK'
        if not sim['enabled'] or sim['unlocked']:
            return 'READY'
        return 'SIM PIN'

    def iccid_swapped():
        padded = a.iccid.ljust(20, 'F')
        return ''.join(padded[i + 1] + padded[i] for i in range(0, 20, 2))

    dm, ds = pty.openpty()
    am, as_ = pty.openpty()
    for fd in (dm, am):
        tty.setraw(fd)
    for fd in (ds, as_):
        attrs = termios.tcgetattr(fd)
        attrs[3] &= ~termios.ECHO
        termios.tcsetattr(fd, termios.TCSANOW, attrs)
    print(json.dumps({'data': os.ttyname(ds), 'audio': os.ttyname(as_)}), flush=True)

    later = []  # (when, text): unsolicited lines

    def send(*lines):
        os.write(dm, ''.join(f'\r\n{x}\r\n' for x in lines).encode())

    def save():
        with open(a.state + '.tmp', 'w') as f:
            json.dump({**sim, 'state': state(), 'seen': seen}, f)
        os.replace(a.state + '.tmp', a.state)

    def answer(cmd):
        ok = lambda *xs: send(*xs, 'OK')
        err = lambda: send('ERROR')

        def wrong():
            sim['tries'] = max(0, sim['tries'] - 1)
            err()
        m = None
        if cmd in ('AT', 'ATZ', 'ATE0', 'AT+CMEE=0', 'AT+COPS=0,0', 'AT+CREG=2', 'AT+CSSN=1,1', 'AT+CMGF=0', 'AT+CLCC') or cmd.startswith('AT+CNMI=') or cmd.startswith('AT+CCWA'):
            return ok()
        if cmd == 'AT+CGMI':
            return ok('Quectel')
        if cmd == 'AT+CGMM':
            return ok('EC25')
        if cmd == 'AT+CGMR':
            return ok('EC25EUXGAR08A15M1G')
        if cmd == 'AT+CGSN':
            return ok(a.imei)
        if cmd == 'AT+CRSM=176,12258,0,0,10':
            return ok(f'+CRSM: 144,0,"{iccid_swapped()}"')
        if cmd == 'AT+QCCID':
            return ok(f'+QCCID: {a.iccid}')
        if cmd == 'AT+CPIN?':
            return ok(f'+CPIN: {state()}')
        if cmd == 'AT+QPINC="SC"':
            return ok(f'+QPINC: "SC",{sim["tries"]},{sim["puk_tries"]}')
        if (m := re.fullmatch(r'AT\+CPIN="(\d+)"', cmd)):
            if state() != 'SIM PIN':
                return err()
            if m[1] != sim['pin']:
                return wrong()
            sim['unlocked'] = True
            sim['tries'] = 3
            ok()
            later.append((time.time() + 0.3, '+CPIN: READY'))
            return
        if (m := re.fullmatch(r'AT\+CPWD="SC","(\d+)","(\d+)"', cmd)):
            if state() != 'READY' or not sim['enabled']:
                return err()
            if m[1] != sim['pin']:
                return wrong()
            sim['pin'] = m[2]
            sim['tries'] = 3
            return ok()
        if cmd == 'AT+CLCK="SC",2':
            return ok(f'+CLCK: {1 if sim["enabled"] else 0}') if state() == 'READY' else err()
        if cmd == 'AT+CIMI':
            return ok(a.imsi) if state() == 'READY' else err()
        if cmd == 'AT+CREG?':
            return ok('+CREG: 2,1,"1A2B","00C3D4E5"')
        if cmd == 'AT+CNUM':
            return ok('+CNUM: "","+2349025550211",145')
        if cmd == 'AT+QPCMV?':
            return ok('+QPCMV: 0,0')
        if cmd.startswith('AT+QPCMV='):
            return ok()
        if cmd == 'AT+CSCA?':
            return ok('+CSCA: "+2348020000000",145')
        if cmd.startswith('AT+CPMS='):
            return ok('+CPMS: 0,20,0,20,0,20')
        if cmd == 'AT+CSQ':
            return ok('+CSQ: 21,99')
        if cmd == 'AT+COPS?':
            return ok('+COPS: 0,0,"Airtel",7')
        if cmd == 'AT+CFUN=1,1':
            # A reboot: the SIM locks again; the modem says so a moment later.
            sim['unlocked'] = False
            sim['resets'] += 1
            ok()
            later.append((time.time() + 1.0, 'RDY'))
            later.append((time.time() + 1.2, f'+CPIN: {state()}'))
            return
        if cmd.startswith(('AT+CPIN', 'AT+CPWD', 'AT+CLCK', 'AT^CPIN', 'AT^ICCID')):
            return err()
        return ok()

    buf = b''
    save()
    while True:
        now = time.time()
        due = [x for x in later if x[0] <= now]
        for x in due:
            later.remove(x)
            send(x[1])
        r, _, _ = select.select([dm, am], [], [], 0.1)
        if am in r:
            try:
                os.read(am, 4096)  # audio: drained
            except OSError:
                pass
        if dm in r:
            try:
                chunk = os.read(dm, 4096)
            except OSError:
                time.sleep(0.1)
                continue
            buf += chunk
            while b'\r' in buf:
                line, buf = buf.split(b'\r', 1)
                cmd = line.decode(errors='replace').strip()
                if not cmd:
                    continue
                seen.append(cmd)
                answer(cmd)
                save()


if __name__ == '__main__':
    sys.exit(main())

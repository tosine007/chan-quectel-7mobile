#!/usr/bin/env python3
"""The SIM lock end to end: a real Asterisk with this module, a simulated EC25-EUX on pseudo-terminals
(fake_ec25.py), and a fake 7mobile agent on a Unix socket. Each scenario starts them afresh.

    ASTERISK=/path/to/sbin/asterisk CHAN_QUECTEL_SO=/path/to/chan_quectel.so test/sim/e2e.py [scenario ...]

Asterisk runs as the current user, from a temporary directory, with only this module loaded and debug at 10, and its
full log is searched for every PIN the agent gave. Exit status 0 when every check passed.
"""
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ASTERISK = os.environ.get('ASTERISK', 'asterisk')
MODULE = os.environ.get('CHAN_QUECTEL_SO', '')
# Asterisk's own data (its XML documentation, without which it does not start): from its install by default
DATADIR = os.environ.get('ASTERISK_DATADIR') or os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(ASTERISK))), 'var', 'lib', 'asterisk')
ICCID = '8923401000000000012'
IMSI = '621300000000011'
IMEI = '861234567890002'
PIN = '48213907'
NEW_PIN = '55551234'
WRONG_PIN = '11112222'

ok = 0
faults = 0


def check(cond, what):
    global ok, faults
    if cond:
        ok += 1
        print(f'  ok    {what}')
    else:
        faults += 1
        print(f'  FAIL  {what}')


def wait_for(fn, timeout=30.0, step=0.25):
    end = time.time() + timeout
    while time.time() < end:
        v = fn()
        if v:
            return v
        time.sleep(step)
    return fn()


class AMI:
    """A small AMI client. listen(): a second connection that keeps every event it is sent (Events: on)."""

    def __init__(self, port, user, secret):
        self.port, self.user, self.secret = port, user, secret
        self.seq = 0
        self.events_text = ''
        self.stop = False

    def _connect(self, events):
        s = socket.create_connection(('127.0.0.1', self.port), timeout=10)
        f = s.makefile('rb')
        f.readline()  # banner
        self._send(s, 'Login', {'Username': self.user, 'Secret': self.secret, 'Events': 'on' if events else 'off'})
        msg = self._read(f)
        while msg.get('Response') is None:
            msg = self._read(f)
        if msg.get('Response') != 'Success':
            raise RuntimeError(f'AMI login: {msg}')
        return s, f

    def _send(self, s, action, fields=None):
        self.seq += 1
        lines = [f'Action: {action}', f'ActionID: t{self.seq}'] + [f'{k}: {v}' for k, v in (fields or {}).items()]
        s.sendall(('\r\n'.join(lines) + '\r\n\r\n').encode())
        return f't{self.seq}'

    @staticmethod
    def _read(f):
        msg = {}
        while True:
            line = f.readline()
            if not line:
                return msg
            line = line.decode(errors='replace').rstrip('\r\n')
            if not line:
                if msg:
                    return msg
                continue
            if ':' in line:
                k, v = line.split(':', 1)
                msg[k.strip()] = v.strip()

    def action(self, action, fields=None):
        """The action's response and, for a list, its events: (response, [events])."""
        s, f = self._connect(False)
        try:
            aid = self._send(s, action, fields)
            response, events = None, []
            while True:
                m = self._read(f)
                if not m:
                    return response, events
                if m.get('ActionID') != aid:
                    continue
                if 'Response' in m and response is None:
                    response = m
                    if m.get('EventList') != 'start':
                        return response, events
                elif 'Event' in m:
                    if m.get('EventList') == 'Complete':
                        return response, events + [m]
                    events.append(m)
        finally:
            s.close()

    def listen(self):
        def run():
            while not self.stop:
                try:
                    s, f = self._connect(True)
                    break
                except (OSError, RuntimeError):
                    time.sleep(0.2)
            else:
                return
            s.settimeout(0.5)
            while not self.stop:
                try:
                    data = s.recv(65536)
                except socket.timeout:
                    continue
                except OSError:
                    break
                if not data:
                    break
                self.events_text += data.decode(errors='replace')
            s.close()
        threading.Thread(target=run, daemon=True).start()


class Agent:
    """The 7mobile agent's socket: one JSON line in, one out. answers: a list of answers to "pin" requests, in turn
    (the last one repeats); result: the answer to every "result"."""

    def __init__(self, path, answers, result=None, start_after=0.0):
        self.path = path
        self.answers = answers
        self.result = result or {'ok': True, 'reset': False}
        self.requests = []
        self.stop = False
        self.thread = threading.Thread(target=self.serve, args=(start_after,), daemon=True)
        self.thread.start()

    def serve(self, start_after):
        time.sleep(start_after)
        if self.stop:
            return
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        if os.path.exists(self.path):
            os.unlink(self.path)
        s.bind(self.path)
        s.listen(4)
        s.settimeout(0.2)
        pins = 0
        while not self.stop:
            try:
                c, _ = s.accept()
            except socket.timeout:
                continue
            with c:
                c.settimeout(5)
                data = b''
                while b'\n' not in data:
                    chunk = c.recv(4096)
                    if not chunk:
                        break
                    data += chunk
                try:
                    req = json.loads(data.decode().strip())
                except ValueError:
                    continue
                self.requests.append(req)
                if req.get('op') == 'pin':
                    answer = self.answers[min(pins, len(self.answers) - 1)]
                    pins += 1
                else:
                    answer = self.result
                c.sendall((json.dumps(answer) + '\n').encode())
        s.close()

    def results(self):
        return [r for r in self.requests if r.get('op') == 'result']

    def pins(self):
        return [r for r in self.requests if r.get('op') == 'pin']


class Rig:
    def __init__(self, name, modem_args, conf, agent_answers=None, agent_result=None, agent_after=0.0):
        self.dir = tempfile.mkdtemp(prefix=f'cq-sim-{name}-')
        self.sock = os.path.join(self.dir, 'agent.sock')
        self.state_file = os.path.join(self.dir, 'modem.json')
        self.modem = subprocess.Popen([sys.executable, os.path.join(HERE, 'fake_ec25.py'), '--iccid', ICCID, '--imsi', IMSI, '--imei', IMEI,
                                       '--state', self.state_file] + modem_args, stdout=subprocess.PIPE, text=True)
        ports = json.loads(self.modem.stdout.readline())
        self.agent = Agent(self.sock, agent_answers, agent_result, agent_after) if agent_answers is not None else None
        for d in ('etc', 'mod', 'run', 'log', 'lib', 'spool'):
            os.makedirs(os.path.join(self.dir, d))
        os.symlink(MODULE, os.path.join(self.dir, 'mod', 'chan_quectel.so'))
        etc = os.path.join(self.dir, 'etc')
        self.conf = os.path.join(etc, 'asterisk.conf')
        with open(self.conf, 'w') as f:
            f.write(f"""[directories]
astetcdir => {etc}
astmoddir => {self.dir}/mod
astvarlibdir => {self.dir}/lib
astdbdir => {self.dir}/lib
astkeydir => {self.dir}/lib
astdatadir => {DATADIR}
astagidir => {self.dir}/lib
astspooldir => {self.dir}/spool
astrundir => {self.dir}/run
astlogdir => {self.dir}/log
[options]
debug = 10
verbose = 5
""")
        # AMI: the agent's user with the rights a box gives it (box/rootfs/etc/asterisk/manager.conf in 7mobile-c2c), and
        # a listener that hears every event
        with socket.socket() as probe:
            probe.bind(('127.0.0.1', 0))
            self.ami_port = probe.getsockname()[1]
        with open(os.path.join(etc, 'manager.conf'), 'w') as f:
            f.write(f"""[general]
enabled = yes
port = {self.ami_port}
bindaddr = 127.0.0.1

[sevenmobile]
secret = agent-test
deny = 0.0.0.0/0.0.0.0
permit = 127.0.0.1/255.255.255.255
read = reporting
write = reporting,config

[listener]
secret = listener-test
deny = 0.0.0.0/0.0.0.0
permit = 127.0.0.1/255.255.255.255
read = all
write = reporting
""")
        with open(os.path.join(etc, 'modules.conf'), 'w') as f:
            f.write('[modules]\nautoload = no\nload = chan_quectel.so\n')
        with open(os.path.join(etc, 'logger.conf'), 'w') as f:
            f.write('[general]\n[logfiles]\nfull => notice,warning,error,debug,verbose,dtmf\n')
        with open(os.path.join(etc, 'quectel.conf'), 'w') as f:
            f.write(f"""[general]
interval=1
smsdb=:memory:

[defaults]
context=default
group=1
initstate=start
resetmodem=yes
{conf.replace('@SOCK@', self.sock)}

[quectel0]
audio={ports['audio']}
data={ports['data']}
""")
        self.ast = subprocess.Popen([ASTERISK, '-C', self.conf, '-f', '-n'], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.ami = AMI(self.ami_port, 'sevenmobile', 'agent-test')
        self.listener = AMI(self.ami_port, 'listener', 'listener-test')
        self.listener.listen()

    def devices(self):
        """QuectelShowDevices, as the agent asks it: {device: entry}, and the list's end."""
        for _ in range(40):
            try:
                resp, events = self.ami.action('QuectelShowDevices')
                break
            except (OSError, RuntimeError):
                time.sleep(0.25)
        else:
            return {}, {}
        entries = {e['Device']: e for e in events if e.get('Event') == 'QuectelDeviceEntry'}
        done = next((e for e in events if e.get('Event') == 'QuectelShowDevicesComplete'), {})
        return entries, done

    def cli(self, cmd):
        r = subprocess.run([ASTERISK, '-C', self.conf, '-rx', cmd], capture_output=True, text=True, timeout=15)
        return r.stdout

    def state(self):
        out = self.cli('quectel show device state quectel0')
        fields = {}
        for line in out.splitlines():
            if ':' in line:
                k, v = line.split(':', 1)
                fields[k.strip()] = v.strip()
        return fields

    def modem_state(self):
        try:
            with open(self.state_file) as f:
                return json.load(f)
        except (OSError, ValueError):
            return {}

    def log(self):
        try:
            with open(os.path.join(self.dir, 'log', 'full')) as f:
                return f.read()
        except OSError:
            return ''

    def close(self):
        self.listener.stop = True
        try:
            self.cli('core stop now')
        except Exception:
            pass
        try:
            self.ast.wait(timeout=30)
            check(self.ast.returncode == 0 and 'still running' not in self.log(), 'Asterisk stopped cleanly, no PIN helper left behind')
        except subprocess.TimeoutExpired:
            self.ast.kill()
            check(False, 'Asterisk stopped cleanly, no PIN helper left behind')
        if self.agent:
            self.agent.stop = True
        self.modem.kill()
        self.modem.wait()
        if os.environ.get('KEEP'):
            print(f'  (kept {self.dir})')
        else:
            shutil.rmtree(self.dir, ignore_errors=True)


LOCKED = 'require_sim_lock=yes\npin_agent_socket=@SOCK@\npin_agent_user=' + __import__('pwd').getpwuid(os.getuid()).pw_name


def no_pin_in_log(rig, pins):
    log = rig.log()
    check(len(log) > 1000, 'the full log at debug 10 was written')
    for p in pins:
        check(p not in log, f'PIN {p[:2]}…{p[-2:]} nowhere in the log')
    check('(not logged)' in log or not pins, 'the PIN commands logged as "(not logged)"')


def scenario_unlock():
    """A: a locked SIM, unlocked with the PIN from the agent; start-up then goes on."""
    rig = Rig('unlock', ['--pin', PIN], LOCKED, [{'unlock_id': 12, 'pin': PIN}])
    try:
        res = wait_for(lambda: rig.agent.results(), 40)
        check(res and res[0].get('result') == 'unlocked', 'the agent told "unlocked"')
        check(res and res[0].get('unlock_id') == 12 and res[0].get('used') == 'pin', 'with its unlock_id and the PIN used')
        check(res and res[0].get('imsi') == IMSI and res[0].get('iccid') == ICCID, 'with the SIM\'s IMSI and ICCID')
        pins = rig.agent.pins()
        check(pins and pins[0].get('iccid') == ICCID and pins[0].get('imei') == IMEI and pins[0].get('device') == 'quectel0',
              'the PIN asked for with the device, the ICCID read before the PIN, and the IMEI')
        m = rig.modem_state()
        check(m.get('unlocked') and m.get('tries') == 3, 'the modem\'s SIM unlocked, no attempt spent')
        seen = m.get('seen', [])
        check('AT+QPINC="SC"' in seen, 'the attempts left read first (AT+QPINC)')
        check(seen.index('AT+CPIN?') < seen.index('AT+CIMI') if 'AT+CIMI' in seen else False, 'the IMSI read only after the PIN question')
        check(seen.index('AT+CIMI') < seen.index('AT+QTONEDET=1') if 'AT+QTONEDET=1' in seen and 'AT+CIMI' in seen else False,
              'the module\'s own initialization held back until the SIM was unlocked')
        st = wait_for(lambda: (lambda s: s if s.get('SIM') == 'READY' and s.get('IMSI') == IMSI else None)(rig.state()), 20) or rig.state()
        check(st.get('SIM') == 'READY', f'quectel show device state: SIM {st.get("SIM")}')
        check(st.get('ICCID') == ICCID and st.get('IMEI') == IMEI, 'ICCID and IMEI shown')
        settings = rig.cli('quectel show device settings quectel0')
        check('Require SIM lock        : Yes' in settings, 'the settings show the SIM lock')
        no_pin_in_log(rig, [PIN])

        # AMI, as the agent uses it (its box rights: read reporting, write reporting,config)
        entries, done = rig.devices()
        e = entries.get('quectel0', {})
        check(e.get('IMEIState') == IMEI and e.get('ICCIDState') == ICCID and e.get('IMSIState') == IMSI, 'QuectelShowDevices: IMEI, ICCID and IMSI')
        check(e.get('SIMState') == 'READY' and e.get('RequireSimLock') == 'Yes' and e.get('State') not in ('Stopped', None), f'QuectelShowDevices: SIM READY, state {e.get("State")}')
        check(done.get('ListItems') == '1', 'QuectelShowDevicesComplete: one device')
        ev = rig.listener.events_text
        check('Event: QuectelSimLocked' in ev and 'Event: QuectelSimUnlocked' in ev and f'ICCID: {ICCID}' in ev, 'AMI events QuectelSimLocked, QuectelSimUnlocked, with the ICCID')
        check(PIN not in ev, 'no PIN in any AMI event')
        resp, _ = rig.listener.action('QuectelReset', {'Device': 'quectel0'})
        check(resp and resp.get('Response') == 'Error' and 'ermission' in resp.get('Message', ''), 'QuectelReset refused to a user without the config right')
        resp, _ = rig.ami.action('QuectelReset', {'Device': 'nosuch'})
        check(resp and resp.get('Response') == 'Error', 'QuectelReset of an unknown device: an error')
        resp, _ = rig.ami.action('QuectelReset', {'Device': 'quectel0'})
        check(resp and resp.get('Response') == 'Success', 'QuectelReset: accepted with the agent\'s rights')
        m = wait_for(lambda: (lambda m: m if m.get('resets') else None)(rig.modem_state()), 20) or rig.modem_state()
        check(m.get('resets') == 1, 'the modem reset (AT+CFUN=1,1)')
        res = wait_for(lambda: (lambda r: r if len(r) >= 2 else None)(rig.agent.results()), 40) or rig.agent.results()
        check(len(rig.agent.pins()) >= 2 and len(res) >= 2 and res[-1].get('result') == 'unlocked', 'its SIM locked again, asked for afresh, and unlocked')
    finally:
        rig.close()


def scenario_rotate():
    """B: a PIN a person saw, changed by the gateway once unlocked."""
    rig = Rig('rotate', ['--pin', PIN], LOCKED, [{'unlock_id': 13, 'pin': PIN, 'new_pin': NEW_PIN}])
    try:
        res = wait_for(lambda: rig.agent.results(), 40)
        check(res and res[0].get('result') == 'rotated', 'the agent told "rotated"')
        m = rig.modem_state()
        check(m.get('pin') == NEW_PIN, 'the SIM now has the new PIN')
        no_pin_in_log(rig, [PIN, NEW_PIN])
    finally:
        rig.close()


def scenario_wrong():
    """C: a wrong PIN on record: one attempt, then the device stopped."""
    rig = Rig('wrong', ['--pin', PIN], LOCKED, [{'unlock_id': 14, 'pin': WRONG_PIN}])
    try:
        res = wait_for(lambda: rig.agent.results(), 40)
        check(res and res[0].get('result') == 'rejected' and res[0].get('rejected') == ['pin'], 'the agent told "rejected" (pin)')
        st = wait_for(lambda: (lambda s: s if s.get('State') == 'Stopped' else None)(rig.state()), 20) or rig.state()
        check(st.get('State') == 'Stopped', f'the device stopped (state {st.get("State")})')
        check(st.get('ICCID') == ICCID and st.get('IMEI') == IMEI, 'a stopped device keeps its IMEI and ICCID')
        m = rig.modem_state()
        check(m.get('tries') == 2, 'one attempt spent, never more')
        time.sleep(3)
        check(len(rig.agent.pins()) == 1, 'nothing asked again while stopped')
        no_pin_in_log(rig, [WRONG_PIN])
    finally:
        rig.close()


def scenario_pending():
    """G: a new PIN pending (refused by the SIM) then the PIN on record."""
    rig = Rig('pending', ['--pin', PIN], LOCKED, [{'unlock_id': 15, 'pin': PIN, 'pending': NEW_PIN}])
    try:
        res = wait_for(lambda: rig.agent.results(), 40)
        check(res and res[0].get('result') == 'unlocked' and res[0].get('used') == 'pin', 'unlocked with the PIN on record after the pending one')
        check(rig.modem_state().get('tries') == 3, 'the attempts back to 3 once unlocked')
        no_pin_in_log(rig, [PIN, NEW_PIN])
    finally:
        rig.close()


def scenario_last_attempt():
    """The SIM's last attempt is never used: nothing tried, the device stopped."""
    rig = Rig('last', ['--pin', PIN, '--tries', '1'], LOCKED, [{'unlock_id': 16, 'pin': PIN}])
    try:
        res = wait_for(lambda: rig.agent.results(), 40)
        check(res and res[0].get('result') == 'timeout', 'the agent told "timeout"')
        m = rig.modem_state()
        check(m.get('tries') == 1 and not any(s.startswith('AT+CPIN="') for s in m.get('seen', [])), 'no PIN sent to the SIM')
        st = wait_for(lambda: (lambda s: s if s.get('State') == 'Stopped' else None)(rig.state()), 20) or rig.state()
        check(st.get('State') == 'Stopped', 'the device stopped')
    finally:
        rig.close()


def scenario_pin_off():
    """D: a SIM whose PIN is off, with require_sim_lock: stopped, shown as PIN OFF, the agent never asked."""
    rig = Rig('pinoff', ['--pin-off'], LOCKED, [{'unlock_id': 17, 'pin': PIN}])
    try:
        st = wait_for(lambda: (lambda s: s if s.get('State') == 'Stopped' else None)(rig.state()), 30) or rig.state()
        check(st.get('State') == 'Stopped', 'the device stopped')
        check(st.get('SIM') == 'PIN OFF', f'its SIM shown as PIN OFF ({st.get("SIM")})')
        check(st.get('ICCID') == ICCID, 'its ICCID kept')
        check(not rig.agent.pins(), 'no PIN asked for')
        entries, _ = rig.devices()
        e = entries.get('quectel0', {})
        check(e.get('State') == 'Stopped' and e.get('SIMState') == 'PIN OFF', 'QuectelShowDevices: Stopped, PIN OFF')
        check(e.get('IMEIState') == IMEI and e.get('ICCIDState') == ICCID, 'QuectelShowDevices: a stopped device still names its modem and SIM')
        check('Event: QuectelSimRefused' in rig.listener.events_text, 'AMI event QuectelSimRefused')
        resp, _ = rig.ami.action('QuectelReset', {'Device': 'quectel0'})
        check(resp and resp.get('Response') == 'Error', 'QuectelReset of a stopped device: an error (its port is closed)')
        asked = rig.modem_state().get('seen', []).count('AT+CPIN?')
        resp, _ = rig.ami.action('QuectelStart', {'Device': 'quectel0'})
        check(resp and resp.get('Response') == 'Success', 'QuectelStart: accepted')
        again = wait_for(lambda: rig.modem_state().get('seen', []).count('AT+CPIN?') > asked, 20)
        check(again, 'started: the SIM read afresh')
        st = wait_for(lambda: (lambda s: s if s.get('State') == 'Stopped' and s.get('SIM') == 'PIN OFF' else None)(rig.state()), 20) or rig.state()
        check(st.get('State') == 'Stopped' and st.get('SIM') == 'PIN OFF', 'and stopped again: its PIN is still off')
    finally:
        rig.close()


def scenario_puk():
    """E: a SIM that needs its PUK: never automatic."""
    rig = Rig('puk', ['--pin', PIN, '--tries', '0'], LOCKED, [{'unlock_id': 18, 'pin': PIN}])
    try:
        st = wait_for(lambda: (lambda s: s if s.get('State') == 'Stopped' else None)(rig.state()), 30) or rig.state()
        check(st.get('State') == 'Stopped', 'the device stopped')
        check(st.get('SIM') == 'SIM PUK', f'its SIM shown as SIM PUK ({st.get("SIM")})')
        check(not rig.agent.pins(), 'no PIN asked for')
    finally:
        rig.close()


def scenario_refused_then_given():
    """F: the agent refuses first (retry_in 5 s), then gives the PIN."""
    rig = Rig('refused', ['--pin', PIN], LOCKED, [{'refused': 'modem_not_approved', 'retry_in': 5}, {'unlock_id': 19, 'pin': PIN}])
    try:
        res = wait_for(lambda: rig.agent.results(), 50)
        check(len(rig.agent.pins()) >= 2, 'asked again after the refusal')
        check(res and res[0].get('result') == 'unlocked', 'then unlocked')
    finally:
        rig.close()


def scenario_agent_away():
    """F2: the agent not there at power-up (its socket missing): asked again 30 s later."""
    rig = Rig('away', ['--pin', PIN], LOCKED, [{'unlock_id': 20, 'pin': PIN}], agent_after=5)
    try:
        res = wait_for(lambda: rig.agent.results(), 70)
        check(res and res[0].get('result') == 'unlocked', 'unlocked once the agent came')
        check('cannot be reached' in rig.log(), 'the wait logged')
    finally:
        rig.close()


def scenario_quarantine():
    """S14: the app says the SIM is not the one on record: the modem is reset, which locks the SIM again."""
    rig = Rig('reset', ['--pin', PIN], LOCKED, [{'unlock_id': 21, 'pin': PIN}, {'refused': 'quarantined', 'retry_in': 3600}],
              agent_result={'ok': True, 'reset': True})
    try:
        wait_for(lambda: rig.agent.results(), 40)
        m = wait_for(lambda: (lambda m: m if m.get('resets') else None)(rig.modem_state()), 20) or rig.modem_state()
        check(m.get('resets') == 1, 'the modem reset (AT+CFUN=1,1)')
        check(wait_for(lambda: len(rig.agent.pins()) >= 2, 30), 'its SIM locked again and asked for afresh (and refused)')
    finally:
        rig.close()


def scenario_no_lock():
    """Without the settings the module behaves as upstream: a SIM with its PIN off starts as before."""
    rig = Rig('nolock', ['--pin-off'], '')
    try:
        st = wait_for(lambda: (lambda s: s if s.get('IMSI') == IMSI and s.get('SIM') == 'READY' else None)(rig.state()), 30) or rig.state()
        check(st.get('IMSI') == IMSI, 'started, its IMSI read')
        seen = rig.modem_state().get('seen', [])
        check('AT+CRSM=176,12258,0,0,10' not in seen, 'no ICCID read before the PIN')
        check('AT+QTONEDET=1' in seen or 'AT+QTONEDET=0' in seen, 'the module\'s own initialization ran')
        check('Require SIM lock        : No' in rig.cli('quectel show device settings quectel0'), 'the settings show no SIM lock')
        opened = rig.modem_state().get('seen', []).count('ATE0')
        resp, _ = rig.ami.action('QuectelRestart', {'Device': 'quectel0', 'When': 'now'})
        check(resp and resp.get('Response') == 'Success', 'QuectelRestart: accepted')
        check(wait_for(lambda: rig.modem_state().get('seen', []).count('ATE0') > opened, 20), 'the device closed and opened again')
        resp, _ = rig.ami.action('QuectelStop', {'Device': 'quectel0', 'When': 'whenever'})
        check(resp and resp.get('Response') == 'Error', 'QuectelStop with a bad When: an error')
    finally:
        rig.close()


SCENARIOS = {
    'unlock': scenario_unlock,
    'rotate': scenario_rotate,
    'wrong': scenario_wrong,
    'pending': scenario_pending,
    'last': scenario_last_attempt,
    'pinoff': scenario_pin_off,
    'puk': scenario_puk,
    'refused': scenario_refused_then_given,
    'away': scenario_agent_away,
    'reset': scenario_quarantine,
    'nolock': scenario_no_lock,
}


def main():
    if not MODULE or not os.path.exists(MODULE):
        print('CHAN_QUECTEL_SO must name the built chan_quectel.so')
        return 2
    names = sys.argv[1:] or list(SCENARIOS)
    for n in names:
        print(f'{n}: {SCENARIOS[n].__doc__.strip().splitlines()[0]}')
        SCENARIOS[n]()
    print(f'done {ok + faults} checks: {ok} OK {faults} FAILS')
    return 1 if faults else 0


if __name__ == '__main__':
    sys.exit(main())

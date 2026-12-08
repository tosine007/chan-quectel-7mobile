# chan_quectel for 7mobile

The Asterisk channel driver for Quectel modules (EC25-EUX) used in 7mobile's gateways: the hubs at 7mobile's sites and
the boxes at businesses' premises (7mobile-c2c, `docs/GATEWAYS-AT-SCALE.md`).

**Where it comes from:** elkir0/asterisk-chan-quectel (`main` and its `homenichat-os/uac-ext` fixes: EC25 USB audio,
calls released cleanly, VoLTE settings; see [doc/EC25-UAC.md](doc/EC25-UAC.md)), which builds on RoEdAl's `ao2` work,
itself from IchthysMaranatha, t4rd15 and chan_dongle. GPLv2, as all of them. History and authors are kept.

**Branches:**
- `main`: elkir0's `main`, as it was (2026-09-14);
- `homenichat-os/uac-ext`: elkir0's October 2026 fixes, as they were;
- `upstream-elkir0`: a fixed mark of where this fork began;
- `sim-pin`: 7mobile's work. The three `uac-ext` fixes not on `main` (one already was), these documents, and SIM cards
  with their PIN on, unlocked with the PIN from the 7mobile agent (as 7mobile's chan_dongle fork does).

## SIM lock (7mobile)

This fork runs SIM cards with their PIN switched on, unlocked with the PIN the 7mobile agent gets from the 7mobile app
(7mobile-c2c, `docs/SIM-PINS.md`; the agent is `gateway/agent/`). A SIM taken out of its gateway is then useless, and
nobody at the gateway knows its PIN. It is the same design as 7mobile's chan_dongle fork (`sim-pin` branch), fitted to
this driver. Settings, in `[defaults]` or per device:

    require_sim_lock=yes                             ; refuse a SIM whose PIN is switched off
    pin_agent_socket=/run/7mobile/sim-security.sock  ; ask the agent for a SIM's PIN
    pin_agent_user=sevenmobile                       ; the user the agent runs as

Without them, the module behaves as upstream (apart from `PH-SIM PIN` and `SIM PIN2` no longer read as `SIM PIN`).
With either of the first two set, start-up runs in two stages:

1. **Up to the PIN question:** AT, ATZ, ATE0, CSCS, CGMI, CGMM, CGMR, CMEE, CGSN (the IMEI), the SIM's ICCID
   (`AT+CRSM=176,12258,0,0,10`, the SIM's own file, else `AT+QCCID`), then `AT+CPIN?`. The module's own initialization
   (the Quectel settings, chosen at `+CGMI`) is held back.
2. **The rest, from the IMSI**, then the module's own initialization, once the SIM is ready.

What the SIM's state means:

* **READY**: with `require_sim_lock`, its PIN must be switched on (`AT+CLCK="SC",2` answering 1); start-up goes on.
* **SIM PIN**: with no ICCID read, or no agent set, the device is stopped (a PIN is never guessed by a modem's
  position). Otherwise a helper thread (one per device; the device's own work never waits for it) asks the agent on its
  Unix socket, after checking the socket is the agent's (`SO_PEERCRED`). It reads the PIN attempts left (`AT+QPINC`) and
  never uses the SIM's last one: a PIN is tried only while 2 or more are left, or only once when the modem cannot tell.
  It enters the PIN, changes it when the agent says so (`AT+CPWD`, for a PIN a person has seen), waits for the SIM,
  lets start-up go on, and tells the agent what the SIM did (with its IMSI). When the agent refuses or cannot be reached,
  the device waits and asks again (nothing is kept here). A SIM that refuses its PIN stops the device. When the agent
  answers `reset` (the app's IMSI check failed), the modem is reset, which locks its SIM again.
* **SIM PUK**: never automatic: the device is stopped.
* **PH-SIM PIN, SIM PIN2** and other states: stopped. **NOT INSERTED**, **NOT READY**, or no answer: the device
  reconnects and the device manager tries again.

A stopped device stays stopped until `quectel start <device>`, and keeps its IMEI, its SIM's ICCID and the SIM's state
(`SIM PUK`, `PIN OFF` for a SIM refused by `require_sim_lock`, ...) so the agent's report can say which modem and SIM
stopped and why; start-up reads them afresh. A PIN is never written to a log, at any debug level: its commands are
logged as `(not logged)`, and every buffer that held one is wiped.

**Shown:** `quectel show device state` (`ICCID`, `SIM`), `quectel show device settings` (the three settings), and
`sim` in `QUECTEL_STATUS_EX`. **AMI events** (each with `Device`, `ICCID` and a `Message` saying why):
`QuectelSimLocked`, `QuectelSimUnlocked`, `QuectelSimPinRejected`, `QuectelSimPukRequired`, `QuectelSimRefused`.
Never a PIN.

**The agent's socket** (`src/sim_agent.h`): one JSON object per line, one answer per line.

    {"op":"pin","device":"quectel0","iccid":"8923...","imei":"8612..."}
      -> {"unlock_id":12,"pin":"..."}                     unlock with pin
      -> {"unlock_id":12,"pin":"...","pending":"..."}     try pending first (2 or more attempts left), then pin
      -> {"unlock_id":12,"pin":"...","new_pin":"..."}     unlock with pin, then change it to new_pin
      -> {"refused":"word","retry_in":30}                 nothing given: ask again in retry_in seconds
    {"op":"result","device":"quectel0","unlock_id":12,"iccid":"...","result":"unlocked","imsi":"...","used":"pin"}
      -> {"ok":true,"reset":false}                        reset: restart the modem (its SIM must not be used)

Results: `unlocked`, `rotated`, `rotate_failed`, `rejected` (with `"rejected":["pending","pin"]`), `timeout` (only
the last attempt left).

**Tests:**

* `ctest -L SIM` in the build directory: the parsers (42 checks) and the agent's socket client against a fake agent
  (40: answers, refusals, a socket served by another user, a silent agent, garbage).
* `test/sim/e2e.py`: a real Asterisk with this module, a simulated EC25-EUX on pseudo-terminals
  (`test/sim/fake_ec25.py`) and a fake agent, in 11 scenarios (85 checks): a locked SIM unlocked; a PIN changed; a
  wrong PIN (one attempt, then stopped); a pending PIN then the recorded one; only the last attempt left; PIN off; PUK;
  the agent refusing then giving; the agent away at power-up; a reset asked by the app; no SIM lock settings (upstream's
  start-up). In each, the full log at debug 10 is searched for the PINs, and Asterisk must stop cleanly. It also drives
  the AMI actions (below) with the agent's rights, and listens to every AMI event for the PINs.

      ASTERISK=/usr/sbin/asterisk ASTERISK_DATADIR=/var/lib/asterisk CHAN_QUECTEL_SO=build/src/chan_quectel.so test/sim/e2e.py

* Built with no new warnings against Asterisk 20.22.0, 21.12.3 and 22.12.0.
* **Not yet: a real EC25-EUX** with a locked MTN and a locked Airtel SIM (the ICCID read before the PIN, the attempts
  left, an unlock, a PIN change, a reset locking the SIM again). 7mobile-c2c's `docs/STAGING-GATES.md` lists it.

## AMI actions (7mobile)

Upstream had none; the 7mobile agent needs them (`src/manager.c`). Field names are those of chan_dongle's
`DongleShowDevices`, so the agent reads both alike.

| Action | Right | What it does |
| ------ | ----- | ------------ |
| `QuectelShowDevices` (`Device` optional) | `reporting` | One `QuectelDeviceEntry` per device (`Device`, `State`, `Group`, `DataSetting`, `AudioSetting`, `RequireSimLock`, `IMEIState`, `IMSIState`, `ICCIDState`, `SIMState`, `RSSI`, `ProviderName`, `AccessTechnology`, `Band`, `CurrentDeviceState`, `DesiredDeviceState`, ...), then `QuectelShowDevicesComplete` with `ListItems` |
| `QuectelReset` (`Device`) | `config` | `AT+CFUN=1,1`: the module restarts and its SIM asks for its PIN again. An error for a stopped device (its port is closed) |
| `QuectelRestart`, `QuectelStop` (`Device`, `When`: `now` (default), `gracefully`, `when convenient`) | `config` | The device closed and opened again, or stopped |
| `QuectelStart` (`Device`) | `config` | Starts a device, e.g. one stopped for its SIM once a person has seen to it |

A box gives the agent's AMI user `read = reporting` and `write = reporting,config`, which is all these need.

## Modems named by their IMEI (7mobile)

`ttyUSB2` today may be another module's port tomorrow, and every EC25's USB sound card is called `Android`. On a box
or hub with several modules, each is named by its IMEI instead, whichever USB socket it is in
(`tools/7mobile/70-7mobile-quectel.rules` and `tools/7mobile/7mobile-quectel-id`):

* `/dev/quectel/<IMEI>/at`: the module's AT port (USB `2c7c:0125`, interface 2): `data=`;
* the ALSA card `Q<IMEI without its first digit>` (15 characters, ALSA's limit): `alsadev=hw:CARD=Q...` (with `uac=on`,
  once the module's USB audio is enabled).

The IMEI is read once per plug-in, with `AT+CGSN` on the AT port only, and only an IMEI with a good check digit is
used. It is kept in `/run/7mobile-quectel` (a directory of its own: `/run/7mobile` is the agent's, removed by systemd
whenever the agent stops), keyed by the USB socket and the device number (new at each plug-in, so a
module put in another's socket never inherits its IMEI), and forgotten when the module is unplugged. A later event
(`udevadm trigger`) uses what was kept and never opens a port: chan_quectel locks its port (`flock`, which holds for
root, as udev runs, where `TIOCEXCL` does not), and the helper never writes to a locked port. The IMSI is not used: a
locked SIM gives none before its PIN.

Install: `70-7mobile-quectel.rules` in `/etc/udev/rules.d`, `7mobile-quectel-id` in `/usr/lib/udev`, then
`udevadm control --reload && udevadm trigger`. ModemManager must not run (it would take the ports). An example
`quectel.conf`, as the agent writes it: `tools/7mobile/quectel.conf.example`. The rules pass `udevadm verify`
(systemd 255).

**Tests:** `test/udev/test.sh` (16 checks), the helper against a fake sysfs tree and the simulated EC25: the sound
card first then the AT port, a later event while chan_quectel holds the port (nothing sent, even as root), held and not
known (no name rather than a wrong one, in under 3 s), another module in the same socket, an answer that is not an
IMEI. `test/sim/e2e.py` also drives the AMI actions with the agent's rights. **Not yet: real modules under udev** (the
staging gate).

## Each module set up before use (7mobile)

An EC25-EUX needs settings of its own before chan_quectel can use it well (they live in the module, not in this
driver; [doc/EC25-UAC.md](doc/EC25-UAC.md), "Required runtime EC25 settings"). `tools/7mobile/7mobile-ec25-preflight`
makes them, for each module, before chan_quectel opens it:

| Setting | Made with | Why |
| ------- | --------- | --- |
| USB audio on | `AT+QCFG="USBCFG",...,1` (its other USB functions kept as they are) | `uac=on`: the call's audio over USB |
| The MBN profile chosen by the module | `AT+QMBNCFG="AutoSel",1` | IMS registers (`+QCFG: "ims",1,1`) |
| The IMS context | `AT+CGDCONT=5,"IPV4V6","ims"` | calls stay on LTE (VoLTE) instead of falling back to 3G |
| IMS on | `AT+QCFG="ims",1` | the same |
| URCs on the AT port | `AT+QURCCFG="urcport","usbat"` | chan_quectel hears `+CPIN`, `+QIND`... on its port |
| Gains | `AT+QRXGAIN=16384`, `AT+QMIC=4096,4096` | capture at parity, no clipping on the way back |
| USB voice cycled | `AT+QPCMV=0` then `AT+QPCMV=1,2` (each run, with USB audio) | after a re-plug or restart the module says 1,2 while no audio flows |

It reads them first and changes only what differs. The first four take effect after a restart: they are saved
(`AT&W`) and the module restarted (`AT+CFUN=1,1`); when it comes back, udev runs the preflight again for it, which then
finds nothing to change. A module that does not keep them is restarted at most twice, then marked failed. It also
records the module's firmware (`AT+QGMR`; one that is not an EC25-EUX one is set up with a warning) and its bands
(`AT+QCFG="band"`), for the staging gate. Other modules are left alone.

**It never touches the SIM's PIN** (no PIN command; it reads the SIM's ICCID with `AT+QCCID`, which needs none),
**and never writes to a port chan_quectel holds** (its `flock`).

**When:** `70-7mobile-quectel.rules` starts `7mobile-ec25-preflight@<IMEI>.service` when a module's AT port appears:
at boot that is before Asterisk (`Before=asterisk.service`); a module plugged in later is set up then. The 7mobile
agent reports every module it finds in `/run/7mobile-ec25/<IMEI>.json` (with the SIM's `iccid`, so the app can match
it to its line and a custodian approve it), and adds a module to `quectel.conf` only once that file says
`"status": "ready"` (with its firmware, `eux`, `uac`, `volte`, `ims_registered`, `bands`) and the app has approved it,
so chan_quectel never takes a module before it is set up.
`7mobile-ec25-preflight --check` says what it would change, without writing anything.

**Settings:** `/etc/7mobile/ec25.conf` (`tools/7mobile/ec25.conf.example`): `UAC`, `VOLTE`, `IMS_APN`, `RXGAIN`,
`MICGAIN`, `MAX_RESETS`.

**Install:** `7mobile-ec25-preflight` in `/usr/local/sbin`, `7mobile-ec25-preflight@.service` in
`/etc/systemd/system`, with the udev rules above.

**Tests:** `test/preflight/test.sh` (31 checks) against the simulated EC25, which keeps these settings, saves them on
`AT&W` and loses the unsaved ones on a restart: a module from the factory checked only (nothing written) then set up
(saved, restarted once, then ready); one set up already (ready at once); one that does not keep its settings (two
restarts, then failed); a port chan_quectel holds (nothing sent, even as root); a module not answering; another
module (left alone); an EC25 that is not an EUX; USB audio off by setting; several modules at once. No SIM command is
ever sent. The scripts pass shellcheck. **Not yet: a real EC25-EUX** (the restart, IMS registering with an MTN and an
Airtel SIM, the audio levels): the staging gate.

----

# Asterisk channel driver for *Quectel* and *SimCOM* modules

See original [README](//github.com/IchthysMaranatha/asterisk-chan-quectel/blob/master/README.md) of this project.

----

Supported modules:

* Quectel *EC25-E*,
* SimCOM *SIM7600G-H*,
* SimCOM *SIM900* (analog input/output, see [here](//github.com/RoEdAl/asterisk-chan-quectel/wiki/Using-SIM900-board-with-analog-input-and-output) for more details),
* SimCOM *SIM800C* (analog input/output),
* SimCOM *A7670E* (analog input/output, see [here](//github.com/RoEdAl/asterisk-chan-quectel/wiki/SimCOM-A7670X-limitations) for more details).

# Changes

## General

* Minimal supported Asterisk version is **16** now.
* Using JSON-formatted channel variables.

  One may use [`JSON_DECODE`](https://docs.asterisk.org/Asterisk_21_Documentation/API_Documentation/Dialplan_Functions/JSON_DECODE/) function
  in dialplan in order to extract required field.

  * All `QUECTEL*` variables are wrapped into one JSON-formatted `QUECTEL` variable.
  * For SMS reporting `SMS` JSON-formatted variable is defined.

    ```ini
    [incoming-sms]
    exten => sms,1,NoOp(SMS from device ${JSON_DECODE(QUECTEL,name)})
    same => n,Set(SMS_TXT=${JSON_DECODE(SMS,msg)})
    same => n,GotoIf($[${EXISTS(${SMS_TXT})}]?smstxt:smsempty)
    same => n(smstxt),Verbose(2, [${JSON_DECODE(QUECTEL,name)}] Incoming SMS from ${CALLERID(num)} [${JSON_DECODE(SMS,ts)}]: ${SMS_TXT})
    same => n,Goto(smsbye)
    same => n(smsempty),Verbose(2, [${JSON_DECODE(QUECTEL,name)}] Empty incoming SMS from ${CALLERID(num)})
    same => n(smsbye),Hangup
    ```

  * For USSD rporting `USSD` JSON-formatted variable is defined.

    ```ini
    [incoming-ussd]
    exten => ussd,1,NoOp(USSD from device ${JSON_DECODE(QUECTEL,name)})
    same => n,Set(USSD_TXT=${JSON_DECODE(USSD,ussd)})
    same => n,Verbose(2, [${JSON_DECODE(QUECTEL,name)}] Incoming USSD [${JSON_DECODE(USSD,type_description)}]: ${USSD_TXT})
    same => n,Hangup
    ```

  * For reporting `REPORT` JSON-formatted variable is defined.

    ```ini
    [incoming-report]
    exten => report,1,NoOp(Report from device ${JSON_DECODE(QUECTEL,name)})
    same => n,Set(REPORT_SUBJECT=${JSON_DECODE(REPORT,subject)})
    same => n,Set(REPORT_DIRECTION=${JSON_DECODE(REPORT,direction)})
    same => n,Set(REPORT_SUCCESS=${JSON_DECODE(REPORT,success)})
    same => n,Set(REPORT_JSON=${JSON_DECODE(REPORT,report)})
    same => n,Set(REPORT_INFO=${JSON_DECODE(REPORT_JSON,info)})
    same => n,GotoIf($[${REPORT_SUCCESS} = 1]?reportsuccess:reportfail)
    same => n(reportsuccess),Verbose(2,${JSON_DECODE(QUECTEL,name)} - ${REPORT_SUBJECT} - ${REPORT_DIRECTION} - ${CALLERID(num)} - ${REPORT_INFO})
    same => n,Goto(reportbye)
    same => n(reportfail),Verbose(1,${JSON_DECODE(QUECTEL,name)} - ${REPORT_SUBJECT} - ${REPORT_DIRECTION} - ${CALLERID(num)} - ${REPORT_INFO})
    same => n,Goto(reportbye)
    same => n,Hangup
    ```
  
  * Renamed and reimplemented dialplan functions (applications).

    * `QuectelStatus` application renamed to `QUECTEL_STATUS` **function**.

        ```ini
        same => n,Set(QSTATUS=${QUECTEL_STATUS(quectel0)})
        same => Verbose(2,Device status: ${QSTATUS})
        ```

    * New `QUECTEL_STATUS_EX` **function**.

        Returns device status as JSON.

        ```ini
        same => n,Set(QQSTATUS=${QUECTEL_STATUS_EX(quectel0)})
        same => Verbose(2,Extended device status: ${QQSTATUS})
        ```

    * `QuectelSendSms` application renamed to `QUECTEL_SEND_SMS` one.

        The first parameter of this function may be a *resource string* e.g. `QUECTEL_SEND_SMS(g0,...)`.

    * `QuectelSendUssd` application renamed to `QUECTEL_SEND_USSD` one.

  * Standard `MessageSend` funcion (application) may be used to send SMS-es:

      Use `mobile` techonlogy. `MESSAGE(from)` field is ignored.

      ```ini
      same => n,Set(MESSAGE(body)=This is a short message)
      same => n,Set(MESSAGE(to)=XXXXXXXXX)
      same => n,MessageSend(mobile:quectel0)
      ```

  * Removed autodiscovery feature.

      If you want to access device via `IMEI` or `IMSI` then *udev* rules is a better approach.
      An example you may find in [tools/udev](tools/udev) folder.

## Configuration

* `quectel_uac` option renamed to `uac` and it's a on/**off**/ext switch now.

    `alsadev` option is also defaulted to `hw:Android` (when `uac=on`) or `hw:0` (when `uac=ext`).

* New `multiparty` option (on/**off**).

    Ability to handle multiparty calls wastly complicates audio handling.
    Without multiparty calls audio handling is much simpler and uses less resources (CPU, memory, synchronization objects).
    I decided to turn off multiparty calls support by default.
    You can enable it but remember that multiparty calls were never working in UAC mode and even in TTY (serial) mode this support should be considered as **unstable**.
    When `mutliparty` is *off* all multiparty calls are **actively rejected**.

* `dtmf` option is a on/**off** switch now.

    DTMF detection is now performed by module itself (`AT+QTONEDET` or `AT+DDET` command).

* New `dtmf_duration` option.

    Duration in miliseconds of generated *DTMF*.

* New `msg_direct` option (**none**/on/off).

    Specify how to receive messages (`AT+CNMI` command):

    | value | description |
    | :---: | ------- |
    | **none** | do not change |
    | on | messages are received directly by `+CMT:` *URC*  |
    | off | messages are received by `AT+CMGR` command in response to `+CMTI` *URC* |

* New `msg_storage` option (**auto**/sm/me/mt/sr).

    Setting prefered message storage (`AT+CPMS` command):

    | value | description |
    | :---: | ------- |
    | **auto** | do not change |
    | sm | (U)SIM message storage |
    | me | mobile equipment message storage |
    | mt | same as me storage |
    | sr | SMS status report storage location |

* New `msg_service` option (**-1**/0/1).

    Selecting `Message Service` (`AT+CSMS` command):

    | value | description |
    | :---: | ------ |
    | **-1** | do not change |
    | 0 | SMS AT commands are compatible with *GSM phase 2* |
    | 1 | SMS AT commands are compatible with *GSM phase 2+* |

* New `moh` option (**on**/off).

    Specify hold/unhold action:

    | value  | description |
    | :----: | ----------- |
    | **on** | play/stop MOH |
    | off    | disable/enable uplink voice using `AT+CMUT` command |

* `txgain` and `rxgain` options reimplented.

  * TX/RX gain is performed by module itself.

    This channel driver just sends `AT+QMIC`/`AT+QRXGAIN` (`AT+CMICGAIN`/`AT+COUTGAIN` for *SimCOM* module) commands.

  * Default value is **-1** now - use current module setting, do not change gain.
  * Range: **0-65535** or **0-100%**.

    See also `quectel autio gain tx` and `quectel audio gain rx` commands below.

* New `query_time` option (on/**off**).

    | value | description |
    | :---: | ----------- |
    | on | *ping* module with `AT+QLTS` (*Quectel*) or `AT+CCLK` (*SimCOM*) command |
    | **off** | *ping* module with standard `AT` command |

* New `slin16` option (on/**off**).

    Enable/disable 16kHz audio (default is 8kHz).\
    Currently only *SimCOM* SIM7600X module handles 16kHz audio.

* New `qhup` option (**on**/off).

    For *Quectel* modules hang up calls using `AT+QHUP` (*Hang up Call with a Specific Release Cause*)
    or standard `AT+CHUP` (*Hang up Voice Call*) command.

* New `dsci` option (on/**off**).

   For *Quectel* modules `ccinfo` (`AT+QINDCFG="ccinfo"` command) notifications are used by default.
   You can switch back to (less efficient) `dsci` (`AT^DSCI` command) notifications if your module does not support `ccinfo` notifications.

* Removed `disablesms` option.
* `smsdb` option in `[general]` section defaulted to `:memory:`

    Internal *SQLite3* database is stored in memory by default now.
    You can still put database into a file by specyfying its full path (not recommended).

    See also: [SQLIte3: In-Memory Databases](//www.sqlite.org/inmemorydb.html).

* New `smsdb_backup` option in `[general]` section.

    Path to backup of SMS database created via `quectel sms db backup` command (see below).

* Removed `imsi` and `imei` options.

    Autodiscovery feature was removed (see above),

## Commands

* `simcom` is an alias of `quectel` commands now.

    You may type `simcom…` command instead of `quectel…` one.
    For example `quectel show device status` command is the equivalent of `simcom show device status` one.

* More SMS commands.

  `quectel sms <device> <number> <msg>…` command was renamed to `quectel sms send <device> <number> <msg>…`.

  Additional commands:

  * `quectel sms list received unread <device>`
  * `quectel sms list received read <device>`
  * `quectel sms list all <device>`
  * `quectel sms delete received read <device>`
  * `quectel sms delete all <device>`
  * `quectel sms delete <device> <idx>`
  * `quectel sms direct on <device>`
  * `quectel sms direct off <device>`
  * `quectel sms direct auto <device>`
  * `quectel sms db backup`

    Backup of SMS database. Path to backup file is specified in configuration file via `smsdb_bakup` general option.

* Additional fields in `show device status` command.

  * Added `Access technology`, `Network Name`, `Short Network Name`, `Registered PLMN`, `Band` and `Module Time` fields:

    ```txt
        -------------- Status -------------
    Device                  : quectel0
    State                   : Free
    Audio UAC               : hw:Android
    Data                    : /dev/ttyUSB2
    Voice                   : Yes
    SMS                     : Yes
    Manufacturer            : Quectel
    Model                   : EC25
    Firmware                : EC25EXXXXXXXXXX
    IMEI                    : YYYYYYYYYYYYYYY
    IMSI                    : ZZZZZZZZZZZZZZZ
    GSM Registration Status : Registered, home network
    RSSI                    : 22, -69 dBm
    Access technology       : LTE
    Network Name            : Xxxxx
    Short Network Name      : Yxxxx
    Registered PLMN         : 26006
    Provider Name           : Zxxxxxx
    Band                    : LTE BAND 3
    Location area code      : 0000
    Cell ID                 : AAAAAAA
    Subscriber Number       : Unknown
    SMS Service Center      : +99000111222
    Module Time             : 2000/01/01,00:00:00+08,1
    Tasks in queue          : 0
    Commands in queue       : 0
    Call Waiting            : Disabled
    Current device state    : start
    Desired device state    : start
    When change state       : now
    Calls/Channels          : 0
        Active                : 0
        Held                  : 0
        Dialing               : 0
        Alerting              : 0
        Incoming              : 0
        Waiting               : 0
        Releasing             : 0
        Initializing          : 0
    ```

    Some of theese fields are constantly updated via `act` and `csq` notifications (see `AT+QINDCFG` command).

  * Additional fields in (JSON-formatted) `QUECTEL` variable are defined:

    * `network_name`,
    * `short_network_name`,
    * `privider`,
    * `plmn`,
    * `mcc`,
    * `mnc`,
    * `iccid`.

    `PLMN` (*Public Land Mobile Network Code*) combines `MCC` (*Mobile Country Code*) and `MNC` (*Mobile Network Code*).

  * `SMS Service Center` is now decoded from *UCS-2*.

* Additional fields ins `quectel show device settings` command.

    Displaying new configuration options:

    ````txt
        ------------- Settings ------------
    Device                  : quectel0
    Audio UAC               : hw:Android
    Data                    : /dev/ttyUSB2
    IMEI                    : 
    IMSI                    : 
    Channel Language        : en
    Context                 : quectel-incoming
    Exten                   : 
    Group                   : 0
    RX gain                 : -1
    TX gain                 : -1
    Use CallingPres         : Yes
    Default CallingPres     : Presentation Allowed, Passed Screen
    Disable SMS             : No
    Message Service         : 1
    Message Storage         : ME
    Direct Message          : On
    Auto delete SMS         : Yes
    Reset Quectel           : No
    Call Waiting            : auto
    Multiparty Calls        : No
    DTMF Detection          : No
    Hold/Unhold Action      : Mute
    Query Time              : Yes
    Initial device state    : start
    ````

* New `quectel audio` commands:

    These are just wrappers around few audio-related *AT* commands:

    | command | *AT* command |
    | :------ | ------------ |
    | `quectel audio mode` | `AT+QAUDMOD` |
    | `quectel audio gain tx` | `AT+QMIC` |
    | `quectel audio gain rx` | `AT+QRXGAIN` |
    | `quectel audio loop` | `AT+QAUDLOOP` |

* New `quectel uac apply` command:

    This command just sends `AT+QPCMV=0` and `AT+CFUN=1,1` commands.
    It is helpful if you change `TTY` mode to `UAC` or vice versa.

## Internal

* *UCS-2* encoding is mandatory now.
* Call handling is based on automatic call status contifications.

  * For *Quectel* modules `ccinfo` (default) or `dsci` notifications are used.
  * For *SimCOM* modules `clcc` notifications are used.

* Improved/extended *AT* commands response handler.

    Changes required to properly handle `AT+CMGL` command response.
    This command is now executed at initialization stage in order to receive unread messages.

* Simplyfying audio handling (when `mutliparty` is off, see above) in UAC and TTY mode.

  * Using less resources.
  * Much simpler error handling.
  * More debug messages.
  * Reorganized, improved and simplified code.

* Fixed `USSD` sending/receiving.
* Getting `ICCID` from SIM card.

    `ICCID`: Integrated Circuit Card Identifier.

    It is possible to address device by `ICCID` (`j:` prefix):

    ```ini
    exten => s,n,Dial(Quectel/j:898600700907A6019125/+79139131234)
    ```

* Code (re)formatted by `clang-format` utility.

  Links:

  * [ClangFormat](https://clang.llvm.org/docs/ClangFormat.html),
  * [Edit C++ in Visual Studio Code -- Code formatting](https://code.visualstudio.com/docs/cpp/cpp-ide#_code-formatting).

* Using [`CMake` build system](//github.com/RoEdAl/asterisk-chan-quectel/wiki/Building).
* Improved debug messages.

  * Non-printable characters are C escaped using custom function based on `ast_escape_c`:

    ```log
    DEBUG[11643]: at_read.c:93 at_read: [quectel0] [1][\r\n+QIND: "csq",27,99\r\n]
    DEBUG[11654]: at_read.c:93 at_read: [quectel0] [1][\r\n+CPMS: 0,25,0,25,0,25\r\n\r\nOK\r\n]
    DEBUG[11654]: at_read.c:93 at_read: [quectel0] [1][\r\n+QPCMV: 0,2\r\n\r\nOK\r\n]
    DEBUG[13411]: at_queue.c:181 at_write: [quectel0] [AT+QSPN;+QNWINFO\r]
    ```

  * Using *Unicode* characters in log messages.

    Mostly arrows are used:

    ```log
    DEBUG[20486]: src/at_queue.c:128 at_queue_add: [quectel0][AT+QLTS=1] ↵ [OK][AT+QLTS=1\r] after head
    DEBUG[20486]: src/at_queue.c:336 at_queue_run: [quectel0][AT+QLTS=1] → [AT+QLTS=1\r]
    DEBUG[20486]: src/at_response.c:2718 show_response: [quectel0][AT+QLTS=1] ← [+QLTS][+QLTS: "2000/01/01,00:00:00+00,1"]
    DEBUG[20486]: src/at_response.c:2718 show_response: [quectel0][AT+QLTS=1] ← [OK][OK]
    DEBUG[20486]: src/at_response.c:246 at_response_ok: [quectel0][AT+QLTS=1] ✓
    DEBUG[20486]: src/at_queue.c:72 at_queue_remove: [quectel0][AT+QLTS=1] ↳ [OK] tasks:0 

    ```

* Redesigned SMS database.

    Improved database locking.

* Using modern serial port locking methods:

  * `ioctl(fd, TIOCGEXCL, &locking_status)` and `ioctl(fd, TIOCEXCL)`,
  * `flock(fd, LOCK_EX | LOCK_NB)`.

* Heavy usage of *RAII* variables.

    Using `RAII_VAR` and related macros (variables with *destructors*).

* Using thread pools and task processors:

    Reading and processing modem responses are processed in separate threads.
    You may see basic statistics of used thread pools and task processors via `core show taskprocessors like chan-quectel` command.

    ```txt
    Asterisk*CLI> core show taskprocessors like chan-quectel

    Processor                                                               Processed   In Queue  Max Depth  Low water High water
    chan-quectel/pool                                                           16874          0          1        450        500
    chan-quectel/pool-control                                                   33749          0          1        450        500
    chan-quectel/simcom7600-00000051                                            39171          0          4        360        400

    3 taskprocessors
    ```

* Many small optimizations.

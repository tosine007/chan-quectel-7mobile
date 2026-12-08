/*
   7mobile: the SIM's PIN from the 7mobile agent. See sim_lock.h.

   The PIN helper is one thread per device, started when the SIM asks for its PIN. It never blocks the device: it
   queues one AT command at a time (at_enqueue_sim_step) and waits on pvt->sim_cond, which the response task signals
   when the command's OK, ERROR or timeout arrives (sim_step_done). Its waits (the agent's retry_in, the SIM settling)
   are condition waits too. A disconnect bumps pvt->sim_generation, which ends a helper at its next step; the helper
   holds a reference to the device, so the device's memory outlives it. A PIN is never logged: its commands carry
   ATQ_CMD_FLAG_NOLOG, and every buffer that held one is wiped.
*/
#include "ast_config.h"

#include <errno.h>
#include <pwd.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h> /* usleep() */

#include <asterisk/astobj2.h>
#include <asterisk/lock.h>
#include <asterisk/logger.h>
#include <asterisk/manager.h>
#include <asterisk/utils.h>

#include "sim_lock.h"

#include "at_command.h"
#include "chan_quectel.h"
#include "eventfd.h"
#include "sim_agent.h"
#include "sim_parse.h"

#define AGENT_TIMEOUT_MS 15000 /* the agent asks the app with a 10 s timeout */
#define RETRY_AGENT_GONE_S 30  /* the agent's socket cannot be reached */
#define RETRY_BAD_ANSWER_S 300
#define READY_WAIT_S 20
#define SETTLE_MS 3000 /* the SIM's files (SMS storage) after the PIN */
#define IMSI_WAIT_S 30

static volatile int helpers_running;
static volatile int unloading;

int sim_flow(const struct pvt* pvt) { return CONF_SHARED(pvt, require_sim_lock) || CONF_SHARED(pvt, pin_agent_socket)[0] != '\0'; }

const char* sim_state_str(const struct pvt* pvt) { return pvt->sim_state_name[0] ? pvt->sim_state_name : "unknown"; }

void sim_init(struct pvt* pvt)
{
    ast_mutex_init(&pvt->sim_mutex);
    ast_cond_init(&pvt->sim_cond, NULL);
    pvt->sim_lock_on   = -1;
    pvt->sim_pin_tries = -1;
    pvt->sim_step.cmd  = -1;
}

void sim_destroy(struct pvt* pvt)
{
    ast_cond_destroy(&pvt->sim_cond);
    ast_mutex_destroy(&pvt->sim_mutex);
}

static void sim_event(const struct pvt* pvt, const char* event, const char* detail)
{
    manager_event(EVENT_FLAG_SYSTEM, event, "Device: %s\r\nICCID: %s\r\nMessage: %s\r\n", PVT_ID(pvt), S_OR(pvt->iccid, "unknown"), detail);
}

/* The device starts again from its port: start-up reads the SIM afresh. */
static void sim_reconnect(struct pvt* pvt) { eventfd_signal(pvt->monitor_thread_event); }

/* A device whose SIM cannot be used here: stopped until a person starts it ("quectel start"). The device manager does
   the stopping, so this never waits on anything. */
static void sim_stop_device(struct pvt* pvt, const char* event, const char* why)
{
    ast_log(LOG_WARNING, "[%s] SIM %s: %s: the device is stopped (quectel start, once a person has seen to it)\n", PVT_ID(pvt), S_OR(pvt->iccid, "unknown"),
            why);
    sim_event(pvt, event, why);
    pvt->desired_state = DEV_STATE_STOPPED;
    pvt->restart_time  = RESTATE_TIME_NOW;
    pvt_try_restate(pvt);
}

/* Start-up goes on from the IMSI, then the module's own initialization (held back until now). */
static void sim_continue(struct pvt* pvt)
{
    if (at_enqueue_initialization(&pvt->sys_chan, AT_INIT_STAGE_B) || at_enqueue_initialization_vendor(pvt)) {
        ast_log(LOG_ERROR, "[%s] Error adding the rest of the initialization commands to the queue\n", PVT_ID(pvt));
        sim_reconnect(pvt);
    }
}

static void* sim_helper_main(void* data);

struct sim_helper_arg {
    struct pvt* pvt;
    unsigned int generation;
};

static void sim_start_helper(struct pvt* pvt)
{
    pthread_t tid;
    struct sim_helper_arg* arg;
    unsigned int gen;

    ast_mutex_lock(&pvt->sim_mutex);
    gen = pvt->sim_generation;
    ast_mutex_unlock(&pvt->sim_mutex);
    if (pvt->sim_helper && pvt->sim_helper_gen == gen) {
        return;
    }
    arg = ast_calloc(1, sizeof(*arg));
    if (!arg) {
        return;
    }
    arg->pvt        = ao2_bump(pvt);
    arg->generation = gen;
    pvt->sim_helper     = 1;
    pvt->sim_helper_gen = gen;
    ast_atomic_fetchadd_int(&helpers_running, 1);
    if (ast_pthread_create_detached_background(&tid, NULL, sim_helper_main, arg) < 0) {
        ast_atomic_fetchadd_int(&helpers_running, -1);
        pvt->sim_helper = 0;
        ao2_ref(pvt, -1);
        ast_free(arg);
        ast_log(LOG_ERROR, "[%s] Cannot start the SIM PIN helper\n", PVT_ID(pvt));
    }
}

/* ------------------------------------------------------------------------------------- the response task (locked) */

int sim_on_cpin_line(struct pvt* pvt, const char* str, size_t len)
{
    const sim_state_t st = sim_parse_state(str, len, pvt->sim_state_name, sizeof(pvt->sim_state_name));
    pvt->sim_state       = st;
    if (!sim_flow(pvt)) {
        /* upstream's behaviour: only logged */
        switch (st) {
            case SIM_STATE_READY:
                return 0;
            case SIM_STATE_PIN:
                ast_log(LOG_ERROR, "[%s] Needs PIN code!\n", PVT_ID(pvt));
                return 1;
            case SIM_STATE_PUK:
                ast_log(LOG_ERROR, "[%s] Needs PUK code!\n", PVT_ID(pvt));
                return 2;
            default:
                ast_log(LOG_ERROR, "[%s] SIM state '%s': not usable\n", PVT_ID(pvt), sim_state_str(pvt));
                return -1;
        }
    }
    /* With the SIM lock, the answer to start-up's AT+CPIN? is acted on at its OK; the PIN helper reads the state
       itself. Once the device is up, a SIM that leaves READY (taken out, reset) means starting over. */
    ast_debug(1, "[%s] SIM state: %s\n", PVT_ID(pvt), sim_state_str(pvt));
    if (pvt->initialized && st != SIM_STATE_READY) {
        ast_log(LOG_WARNING, "[%s] SIM state '%s' after start-up: reconnecting\n", PVT_ID(pvt), sim_state_str(pvt));
        sim_reconnect(pvt);
    }
    return 0;
}

void sim_after_cpin(struct pvt* pvt, int ok)
{
    if (!sim_flow(pvt)) {
        return;
    }
    if (!ok) {
        /* With CMEE=0 a SIM not inserted answers ERROR: the device manager tries again */
        ast_log(LOG_WARNING, "[%s] The modem cannot read the SIM's state: trying again later\n", PVT_ID(pvt));
        sim_reconnect(pvt);
        return;
    }
    switch (pvt->sim_state) {
        case SIM_STATE_READY:
            if (CONF_SHARED(pvt, require_sim_lock)) {
                /* Unlocked already (the modem kept power while Asterisk restarted), or its PIN is off? */
                pvt->sim_lock_on = -1;
                if (at_enqueue_clck_query(&pvt->sys_chan)) {
                    sim_reconnect(pvt);
                }
            } else {
                sim_continue(pvt);
            }
            return;
        case SIM_STATE_PIN:
            if (!pvt->iccid[0]) {
                /* docs/SIM-PINS.md S20: a PIN is never guessed by a modem's position */
                sim_stop_device(pvt, "QuectelSimRefused", "its ICCID cannot be read before its PIN (this module is not supported)");
                return;
            }
            if (!CONF_SHARED(pvt, pin_agent_socket)[0]) {
                sim_stop_device(pvt, "QuectelSimRefused", "it asks for its PIN and no agent is set (pin_agent_socket)");
                return;
            }
            ast_verb(3, "[%s] SIM %s asks for its PIN: asking the 7mobile agent\n", PVT_ID(pvt), pvt->iccid);
            sim_event(pvt, "QuectelSimLocked", "it asks for its PIN");
            sim_start_helper(pvt);
            return;
        case SIM_STATE_PUK:
            /* S7: never automatic */
            sim_stop_device(pvt, "QuectelSimPukRequired", "it needs its PUK (a SIM custodian enters it)");
            return;
        default:
            if (!strcmp(pvt->sim_state_name, "NOT INSERTED") || !strcmp(pvt->sim_state_name, "NOT READY") || pvt->sim_state == SIM_STATE_UNKNOWN) {
                ast_log(LOG_WARNING, "[%s] SIM state '%s': trying again later\n", PVT_ID(pvt), sim_state_str(pvt));
                sim_reconnect(pvt);
                return;
            }
            {
                char why[64];
                snprintf(why, sizeof(why), "its state is '%s'", sim_state_str(pvt));
                sim_stop_device(pvt, "QuectelSimRefused", why);
            }
            return;
    }
}

void sim_after_clck(struct pvt* pvt, int ok)
{
    if (ok && pvt->sim_lock_on == 1) {
        ast_debug(1, "[%s] SIM %s: PIN on, unlocked already\n", PVT_ID(pvt), pvt->iccid);
        sim_continue(pvt);
    } else if (ok && pvt->sim_lock_on == 0) {
        /* shown as the SIM's state while the device is stopped: the app alerts on it (its minute report) */
        ast_copy_string(pvt->sim_state_name, "PIN OFF", sizeof(pvt->sim_state_name));
        sim_stop_device(pvt, "QuectelSimRefused", "its PIN is switched off (require_sim_lock)");
    } else {
        sim_stop_device(pvt, "QuectelSimRefused", "the modem cannot tell whether its PIN is on (require_sim_lock)");
    }
}

void sim_on_line(struct pvt* pvt, int cmd, const char* str)
{
    switch (cmd) {
        case CMD_AT_SIM_ICCID:
            if (!pvt->iccid[0]) {
                char iccid[24];
                if (!sim_parse_iccid(str, iccid, sizeof(iccid))) {
                    ast_string_field_set(pvt, iccid, iccid);
                    ast_verb(2, "[%s] ICCID: %s\n", PVT_ID(pvt), pvt->iccid);
                }
            }
            break;
        case CMD_AT_CLCK:
            pvt->sim_lock_on = sim_parse_clck(str);
            break;
        case CMD_AT_PINC: {
            const int n = sim_parse_pin_tries(str);
            if (n >= 0) {
                pvt->sim_pin_tries = n;
            }
            break;
        }
        default:
            break;
    }
}

void sim_step_done(struct pvt* pvt, int cmd, int ok)
{
    ast_mutex_lock(&pvt->sim_mutex);
    if (pvt->sim_step.cmd == cmd && !pvt->sim_step.done) {
        pvt->sim_step.done = 1;
        pvt->sim_step.ok   = ok ? 1 : 0;
        ast_cond_broadcast(&pvt->sim_cond);
    }
    ast_mutex_unlock(&pvt->sim_mutex);
}

void sim_on_disconnect(struct pvt* pvt)
{
    ast_mutex_lock(&pvt->sim_mutex);
    pvt->sim_generation++;
    pvt->sim_step.done = 1;
    pvt->sim_step.ok   = 0;
    ast_cond_broadcast(&pvt->sim_cond);
    ast_mutex_unlock(&pvt->sim_mutex);

    /* A stopped device keeps its SIM's ICCID and state (and its IMEI, pvt_disconnect), so the agent's report still
       says which modem and SIM it was and why (SIM PUK, PIN OFF); start-up clears them (sim_on_connect). */
    if (pvt->desired_state != DEV_STATE_STOPPED) {
        pvt->sim_state_name[0] = '\0';
    }
    pvt->sim_state       = SIM_STATE_UNKNOWN;
    pvt->sim_lock_on     = -1;
    pvt->sim_pin_tries   = -1;
    pvt->sim_vendor_init = AT_VENDOR_INIT_NONE;
}

void sim_on_connect(struct pvt* pvt)
{
    ast_string_field_set(pvt, imei, NULL);
    ast_string_field_set(pvt, iccid, NULL);
    pvt->sim_state_name[0] = '\0';
    pvt->sim_state         = SIM_STATE_UNKNOWN;
    pvt->sim_lock_on       = -1;
    pvt->sim_pin_tries     = -1;
    pvt->sim_vendor_init   = AT_VENDOR_INIT_NONE;
}

void sim_helpers_shutdown(int wait_ms)
{
    unloading = 1;
    /* Each device's disconnect has already woken its helper; one in an agent call ends within its timeout. */
    while (ast_atomic_fetchadd_int(&helpers_running, 0) > 0 && wait_ms > 0) {
        usleep(100000);
        wait_ms -= 100;
    }
    if (ast_atomic_fetchadd_int(&helpers_running, 0) > 0) {
        ast_log(LOG_WARNING, "SIM PIN helpers still running at unload\n");
    }
}

/* ------------------------------------------------------------------------------------------------- the PIN helper */

/* pvt->sim_mutex held */
static int alive(const struct pvt* pvt, unsigned int gen) { return !unloading && pvt->sim_generation == gen; }

static void deadline_in(struct timespec* ts, long ms)
{
    struct timeval now;
    gettimeofday(&now, NULL);
    ts->tv_sec  = now.tv_sec + ms / 1000;
    ts->tv_nsec = now.tv_usec * 1000L + (ms % 1000) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec++;
        ts->tv_nsec -= 1000000000L;
    }
}

/* Waits ms, unless the helper must stop. 0: still wanted. */
static int sim_wait(struct pvt* pvt, unsigned int gen, long ms)
{
    struct timespec ts;
    int rc;
    deadline_in(&ts, ms);
    ast_mutex_lock(&pvt->sim_mutex);
    while (alive(pvt, gen)) {
        if (ast_cond_timedwait(&pvt->sim_cond, &pvt->sim_mutex, &ts) == ETIMEDOUT) {
            break;
        }
    }
    rc = alive(pvt, gen) ? 0 : -1;
    ast_mutex_unlock(&pvt->sim_mutex);
    return rc;
}

static int still_wanted(struct pvt* pvt, unsigned int gen)
{
    int rc;
    ast_mutex_lock(&pvt->sim_mutex);
    rc = alive(pvt, gen);
    ast_mutex_unlock(&pvt->sim_mutex);
    return rc;
}

/* One AT command, waited for. 1: OK, 0: ERROR, -1: the helper must stop. */
static int sim_step(struct pvt* pvt, unsigned int gen, int cmd, const char* data, int nolog, int timeout_s)
{
    struct timespec ts;
    int rc;

    ao2_lock(pvt);
    ast_mutex_lock(&pvt->sim_mutex);
    if (!alive(pvt, gen)) {
        ast_mutex_unlock(&pvt->sim_mutex);
        ao2_unlock(pvt);
        return -1;
    }
    pvt->sim_step.cmd  = cmd;
    pvt->sim_step.done = 0;
    pvt->sim_step.ok   = 0;
    ast_mutex_unlock(&pvt->sim_mutex);
    rc = at_enqueue_sim_step(&pvt->sys_chan, cmd, data, nolog, timeout_s);
    ao2_unlock(pvt);
    if (rc) {
        return -1;
    }

    /* the device reconnects on the modem's own timeout; this one is a backstop */
    deadline_in(&ts, (timeout_s + 5) * 1000L);
    ast_mutex_lock(&pvt->sim_mutex);
    while (alive(pvt, gen) && !pvt->sim_step.done) {
        if (ast_cond_timedwait(&pvt->sim_cond, &pvt->sim_mutex, &ts) == ETIMEDOUT) {
            break;
        }
    }
    rc = alive(pvt, gen) && pvt->sim_step.done ? (int)pvt->sim_step.ok : -1;
    pvt->sim_step.cmd = -1;
    ast_mutex_unlock(&pvt->sim_mutex);
    return rc;
}

/* The PIN attempts left: Quectel's +QPINC, else Huawei's ^CPIN. -1: the modem cannot tell. -2: the helper must stop. */
static int sim_read_tries(struct pvt* pvt, unsigned int gen)
{
    int tries;
    ao2_lock(pvt);
    pvt->sim_pin_tries = -1;
    ao2_unlock(pvt);
    if (sim_step(pvt, gen, CMD_AT_PINC, "AT+QPINC=\"SC\"\r", 0, 5) < 0) {
        return -2;
    }
    ao2_lock(pvt);
    tries = pvt->sim_pin_tries;
    ao2_unlock(pvt);
    if (tries < 0) {
        if (sim_step(pvt, gen, CMD_AT_PINC, "AT^CPIN?\r", 0, 5) < 0) {
            return -2;
        }
        ao2_lock(pvt);
        tries = pvt->sim_pin_tries;
        ao2_unlock(pvt);
    }
    return tries;
}

static uid_t agent_uid(const char* user)
{
    struct passwd pw, *res = NULL;
    char buf[1024];
    if (!user[0]) {
        return (uid_t)-1;
    }
    if (getpwnam_r(user, &pw, buf, sizeof(buf), &res) || !res) {
        return (uid_t)-2;
    }
    return pw.pw_uid;
}

/* Tells the agent what the SIM did. Returns its reset (0 or 1), or -1. */
static int sim_tell(struct pvt* pvt, const char* dev, const char* sock, uid_t uid, long unlock_id, const char* iccid, const char* result, const char* used,
                    const char* rejected)
{
    char req[512], err[160], imsi[17];
    struct sim_agent_reply r;

    ao2_lock(pvt);
    ast_copy_string(imsi, S_OR(pvt->imsi, ""), sizeof(imsi));
    ao2_unlock(pvt);
    if (sim_agent_result_request(req, sizeof(req), dev, unlock_id, iccid, imsi, result, used, rejected)) {
        return -1;
    }
    if (sim_agent_call(sock, uid, req, &r, AGENT_TIMEOUT_MS, err, sizeof(err))) {
        ast_log(LOG_WARNING, "[%s] SIM %s: the agent could not be told '%s': %s\n", dev, iccid, result, err);
        return -1;
    }
    if (!r.ok && r.refused[0]) {
        ast_log(LOG_WARNING, "[%s] SIM %s: the agent did not take '%s': %s\n", dev, iccid, result, r.refused);
    }
    return r.reset ? 1 : 0;
}

static void sim_stop_device_locked(struct pvt* pvt, unsigned int gen, const char* event, const char* why)
{
    ao2_lock(pvt);
    if (still_wanted(pvt, gen)) {
        sim_stop_device(pvt, event, why);
    }
    ao2_unlock(pvt);
}

/* The PIN given by the agent, entered; changed when it says so; start-up goes on; the agent told. */
static void sim_unlock(struct pvt* pvt, unsigned int gen, struct sim_agent_reply* r, const char* dev, const char* sock, uid_t uid, const char* iccid)
{
    const char* candidates[2];
    const char* used    = NULL;
    const char* current = NULL;
    char rejected[24]   = "";
    char cmd[64];
    const char* result = "unlocked";
    int n = 0, i, tries, rc, reset;

    tries = sim_read_tries(pvt, gen);
    if (tries == -2) {
        return;
    }
    if (r->pending[0]) {
        candidates[n++] = r->pending;
    }
    candidates[n++] = r->pin;
    for (i = 0; i < n; i++) {
        /* Never the SIM's last attempt: with the attempts known, a PIN is tried only while 2 or more are left;
           unknown, only one PIN is tried (docs/SIM-PINS.md S6). */
        if (tries >= 0 ? tries < 2 : i > 0) {
            break;
        }
        snprintf(cmd, sizeof(cmd), "AT+CPIN=\"%s\"\r", candidates[i]);
        rc = sim_step(pvt, gen, CMD_AT_CPIN_ENTER, cmd, 1, 15);
        sim_wipe(cmd, sizeof(cmd));
        if (rc < 0) {
            return; /* disconnected or stopped: the agent's hold on this release ends by itself */
        }
        if (rc == 1) {
            used    = candidates[i] == r->pending ? "pending" : "pin";
            current = candidates[i];
            break;
        }
        strcat(rejected, rejected[0] ? "," : "");
        strcat(rejected, candidates[i] == r->pending ? "pending" : "pin");
        ast_log(LOG_WARNING, "[%s] SIM %s refused the %s PIN\n", dev, iccid, candidates[i] == r->pending ? "new (pending)" : "recorded");
        {
            const int left = sim_read_tries(pvt, gen);
            if (left == -2) {
                return;
            }
            tries = left >= 0 ? left : tries > 0 ? tries - 1 : -1;
        }
        if (candidates[i] == r->pin) {
            break; /* the PIN on record refused: nothing more is tried */
        }
    }
    if (!used) {
        sim_tell(pvt, dev, sock, uid, r->unlock_id, iccid, rejected[0] ? "rejected" : "timeout", NULL, rejected);
        sim_stop_device_locked(pvt, gen, "QuectelSimPinRejected", rejected[0] ? "it refused its PIN" : "only its last PIN attempt is left");
        return;
    }
    if (r->new_pin[0]) {
        /* A person saw this PIN: it is changed now (the new one was stored by the app before it was given). */
        snprintf(cmd, sizeof(cmd), "AT+CPWD=\"SC\",\"%s\",\"%s\"\r", current, r->new_pin);
        rc = sim_step(pvt, gen, CMD_AT_CPWD, cmd, 1, 15);
        sim_wipe(cmd, sizeof(cmd));
        if (rc < 0) {
            return;
        }
        result = rc == 1 ? "rotated" : "rotate_failed";
        if (rc != 1) {
            ast_log(LOG_WARNING, "[%s] SIM %s: its PIN could not be changed; it keeps the old one\n", dev, iccid);
        }
    }
    sim_wipe(r->pin, sizeof(r->pin));
    sim_wipe(r->pending, sizeof(r->pending));
    sim_wipe(r->new_pin, sizeof(r->new_pin));
    ast_verb(3, "[%s] SIM %s unlocked%s\n", dev, iccid, !strcmp(result, "rotated") ? ", its PIN changed" : "");

    /* The SIM ready, and its files (SMS storage) settled, before start-up goes on. */
    for (i = 0; i < READY_WAIT_S; i++) {
        int st;
        if (sim_step(pvt, gen, CMD_AT_CPIN_Q, "AT+CPIN?\r", 0, 5) < 0) {
            return;
        }
        ao2_lock(pvt);
        st = pvt->sim_state;
        ao2_unlock(pvt);
        if (st == SIM_STATE_READY) {
            break;
        }
        if (sim_wait(pvt, gen, 1000)) {
            return;
        }
    }
    if (sim_wait(pvt, gen, SETTLE_MS)) {
        return;
    }
    ao2_lock(pvt);
    if (!still_wanted(pvt, gen)) {
        ao2_unlock(pvt);
        return;
    }
    ast_string_field_set(pvt, imsi, NULL);
    sim_continue(pvt);
    ao2_unlock(pvt);
    for (i = 0; i < IMSI_WAIT_S * 2; i++) {
        int have;
        ao2_lock(pvt);
        have = pvt->imsi && pvt->imsi[0];
        ao2_unlock(pvt);
        if (have) {
            break;
        }
        if (sim_wait(pvt, gen, 500)) {
            return;
        }
    }
    ao2_lock(pvt);
    sim_event(pvt, "QuectelSimUnlocked", !strcmp(result, "rotated") ? "unlocked, its PIN changed" : "unlocked");
    ao2_unlock(pvt);
    reset = sim_tell(pvt, dev, sock, uid, r->unlock_id, iccid, result, !strcmp(result, "unlocked") ? used : NULL, NULL);
    if (reset == 1) {
        /* S14: the SIM is not the one on record: quarantined; a reset locks it again, and no PIN is given */
        ao2_lock(pvt);
        if (still_wanted(pvt, gen)) {
            ast_log(LOG_WARNING, "[%s] SIM %s is quarantined by the app: resetting the modem\n", dev, iccid);
            sim_event(pvt, "QuectelSimRefused", "quarantined: it is not the SIM on record");
            at_enqueue_reset(&pvt->sys_chan);
        }
        ao2_unlock(pvt);
    }
}

static void* sim_helper_main(void* data)
{
    struct sim_helper_arg arg = *(struct sim_helper_arg*)data;
    struct pvt* const pvt     = arg.pvt;
    char sock[PATHLEN], user[32], dev[DEVNAMELEN + 1], iccid[24], imei[24], req[256], err[160];
    struct sim_agent_reply r;
    uid_t uid;

    ast_free(data);
    memset(&r, 0, sizeof(r));
    ao2_lock(pvt);
    ast_copy_string(sock, CONF_SHARED(pvt, pin_agent_socket), sizeof(sock));
    ast_copy_string(user, CONF_SHARED(pvt, pin_agent_user), sizeof(user));
    ast_copy_string(dev, PVT_ID(pvt), sizeof(dev));
    ast_copy_string(iccid, S_OR(pvt->iccid, ""), sizeof(iccid));
    ast_copy_string(imei, S_OR(pvt->imei, ""), sizeof(imei));
    ao2_unlock(pvt);

    uid = agent_uid(user);
    if (uid == (uid_t)-2) {
        ast_log(LOG_ERROR, "[%s] pin_agent_user '%s' is not a user on this machine: no PIN is asked for\n", dev, user);
    }
    while (uid != (uid_t)-2 && still_wanted(pvt, arg.generation)) {
        int rc;
        if (sim_agent_pin_request(req, sizeof(req), dev, iccid, imei)) {
            break;
        }
        rc = sim_agent_call(sock, uid, req, &r, AGENT_TIMEOUT_MS, err, sizeof(err));
        if (!still_wanted(pvt, arg.generation)) {
            break;
        }
        if (rc) {
            /* S9: nothing is kept here; the modem waits and asks again */
            ast_log(LOG_WARNING, "[%s] SIM %s: the 7mobile agent cannot be reached (%s): asking again in %d s\n", dev, iccid, err, RETRY_AGENT_GONE_S);
            if (sim_wait(pvt, arg.generation, RETRY_AGENT_GONE_S * 1000L)) {
                break;
            }
            continue;
        }
        if (r.refused[0]) {
            const int wait = r.retry_in < 5 ? 5 : r.retry_in;
            ast_log(LOG_NOTICE, "[%s] SIM %s: no PIN given (%s): asking again in %d s\n", dev, iccid, r.refused, wait);
            if (sim_wait(pvt, arg.generation, wait * 1000L)) {
                break;
            }
            continue;
        }
        if (r.unlock_id <= 0 || !sim_pin_valid(r.pin) || (r.pending[0] && !sim_pin_valid(r.pending)) || (r.new_pin[0] && !sim_pin_valid(r.new_pin))) {
            sim_wipe(&r, sizeof(r));
            ast_log(LOG_ERROR, "[%s] SIM %s: the agent's answer is not usable: asking again in %d s\n", dev, iccid, RETRY_BAD_ANSWER_S);
            if (sim_wait(pvt, arg.generation, RETRY_BAD_ANSWER_S * 1000L)) {
                break;
            }
            continue;
        }
        sim_unlock(pvt, arg.generation, &r, dev, sock, uid, iccid);
        break;
    }
    sim_wipe(&r, sizeof(r));
    sim_wipe(req, sizeof(req));

    ao2_lock(pvt);
    if (pvt->sim_helper_gen == arg.generation) {
        pvt->sim_helper = 0;
    }
    ao2_unlock(pvt);
    ao2_ref(pvt, -1);
    ast_atomic_fetchadd_int(&helpers_running, -1);
    return NULL;
}

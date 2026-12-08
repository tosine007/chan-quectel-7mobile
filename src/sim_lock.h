/*
   7mobile: the SIM's PIN from the 7mobile agent (docs/SIM-PINS.md of 7mobile-c2c, sections 5 and 15).

   With require_sim_lock or pin_agent_socket set, start-up stops at the PIN question (AT+CPIN?), having read the SIM's
   ICCID. Then:
     READY        with require_sim_lock, the PIN must be switched on (AT+CLCK="SC",2 answers 1); start-up goes on
     SIM PIN      the PIN helper thread asks the agent, enters the PIN (never the SIM's last attempt), changes it when
                  the agent says so, waits for the SIM, goes on with start-up, and tells the agent what the SIM did
     SIM PUK      never automatic: the device is stopped (QuectelSimPukRequired)
     other        PH-SIM PIN, SIM PIN2...: stopped; NOT INSERTED, NOT READY: reconnected, the device manager tries again
   A device stopped here stays stopped until "quectel start" (or a reset by the agent, once a person saw to it).

   Locks: the device's own lock (ao2) first, then pvt->sim_mutex. The helper never waits holding the device's lock.
*/
#ifndef CHAN_QUECTEL_SIM_LOCK_H_INCLUDED
#define CHAN_QUECTEL_SIM_LOCK_H_INCLUDED

#include <stddef.h>

struct pvt;

/* The SIM lock is in use on this device (require_sim_lock, or an agent socket). */
int sim_flow(const struct pvt* pvt);

/* From the response task, the device locked. */
int sim_on_cpin_line(struct pvt* pvt, const char* str, size_t len); /* +CPIN: 0, or -1 (upstream's "not usable") */
void sim_after_cpin(struct pvt* pvt, int ok);                       /* OK or ERROR to start-up's AT+CPIN? */
void sim_after_clck(struct pvt* pvt, int ok);                       /* OK or ERROR to AT+CLCK="SC",2 */
void sim_on_line(struct pvt* pvt, int cmd, const char* str);        /* an answer line to one of the SIM commands */
void sim_step_done(struct pvt* pvt, int cmd, int ok);               /* OK, ERROR or timeout to a helper's step */

/* The device locked. */
void sim_on_connect(struct pvt* pvt);    /* start-up: the SIM read afresh */
void sim_on_disconnect(struct pvt* pvt); /* the helper's steps end; the SIM's state forgotten (kept when stopped) */
void sim_init(struct pvt* pvt);          /* pvt_create() */
void sim_destroy(struct pvt* pvt);       /* pvt_destroy() */

/* Module unload: tells every helper to stop and waits for them (at most wait_ms). */
void sim_helpers_shutdown(int wait_ms);

const char* sim_state_str(const struct pvt* pvt);

#endif /* CHAN_QUECTEL_SIM_LOCK_H_INCLUDED */

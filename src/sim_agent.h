/*
   The 7mobile agent's socket (7mobile, docs/SIM-PINS.md of 7mobile-c2c, sections 5 and 14): chan_quectel asks the
   agent for a SIM's PIN and tells it what the SIM did. Plain C, no Asterisk: unit-tested in test/sim/agent.c.

   One JSON object per line, one answer per line:
     {"op":"pin","device":"quectel0","iccid":"8923...","imei":"8612..."}
       -> {"unlock_id":12,"pin":"..."}                    unlock with pin
       -> {"unlock_id":12,"pin":"...","pending":"..."}    try pending first (2 or more attempts left), then pin
       -> {"unlock_id":12,"pin":"...","new_pin":"..."}    unlock with pin, then change it to new_pin
       -> {"refused":"word","retry_in":30}                nothing given: ask again in retry_in seconds
     {"op":"result","device":"quectel0","unlock_id":12,"iccid":"...","imsi":"...","result":"unlocked","used":"pin","rejected":["pending"]}
       -> {"ok":true,"reset":false}                       reset: restart the modem (its SIM must not be used)
*/
#ifndef CHAN_QUECTEL_SIM_AGENT_H_INCLUDED
#define CHAN_QUECTEL_SIM_AGENT_H_INCLUDED

#include <stddef.h>
#include <sys/types.h>

#define SIM_PIN_MAX	16

struct sim_agent_reply
{
	long	unlock_id;			/* 0: none */
	char	pin[SIM_PIN_MAX];
	char	pending[SIM_PIN_MAX];
	char	new_pin[SIM_PIN_MAX];
	char	refused[40];			/* a word, or "" */
	int	retry_in;			/* seconds, with refused */
	int	ok;				/* a result taken */
	int	reset;				/* restart the modem */
};

/* Sends one request line, reads one answer line. agent_uid: the uid the agent runs as ((uid_t)-1: any): a socket
   served by anyone else is refused (SO_PEERCRED). Returns 0, or -1 with err set (the agent cannot be reached, or
   answered nothing usable). The reply is wiped first. */
int sim_agent_call(const char* path, uid_t agent_uid, const char* request, struct sim_agent_reply* reply, int timeout_ms, char* err, size_t errlen);

/* The requests (0, or -1 when buf is too small). rejected: "", "pin", "pending" or "pending,pin". */
int sim_agent_pin_request(char* buf, size_t len, const char* device, const char* iccid, const char* imei);
int sim_agent_result_request(char* buf, size_t len, const char* device, long unlock_id, const char* iccid, const char* imsi, const char* result,
	const char* used, const char* rejected);

/* One answer line into reply (0), or -1 when it is not a JSON object. Unknown keys are skipped. */
int sim_agent_parse_reply(const char* json, struct sim_agent_reply* reply);

/* Zeroes memory that held a PIN, in a way the compiler does not drop. */
void sim_wipe(void* p, size_t n);

/* A PIN fit to put in an AT command: 4 to 8 digits. */
int sim_pin_valid(const char* pin);

#endif /* CHAN_QUECTEL_SIM_AGENT_H_INCLUDED */

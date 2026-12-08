/*
   7mobile: the SIM's answers read before and around its PIN (docs/SIM-PINS.md of 7mobile-c2c, section 5).
   Plain C, no Asterisk: unit-tested in test/sim/parse.c.
*/
#ifndef CHAN_QUECTEL_SIM_PARSE_H_INCLUDED
#define CHAN_QUECTEL_SIM_PARSE_H_INCLUDED

#include <stddef.h>

/* The SIM's state from +CPIN. */
typedef enum {
    SIM_STATE_UNKNOWN = 0,
    SIM_STATE_READY,
    SIM_STATE_PIN,
    SIM_STATE_PUK,
    SIM_STATE_OTHER, /* PH-SIM PIN, SIM PIN2, NOT INSERTED, NOT READY... */
} sim_state_t;

/* A +CPIN answer, matched whole: "PH-SIM PIN" (a modem locked to another SIM) and "SIM PIN2" are not the SIM's own
   PIN. name, when not NULL, receives the state as the modem wrote it. */
sim_state_t sim_parse_state(const char* str, size_t len, char* name, size_t namelen);

/* The ICCID, digits only, its F padding dropped: "+QCCID: 8923...F" (Quectel), "+CCID:", "+ICCID:", "^ICCID:", or the
   SIM's own EF_ICCID file read with AT+CRSM=176,12258,0,0,10 ("+CRSM: 144,0,\"98...\"", digits in swapped pairs).
   0: an ICCID of 18 to 20 digits in out (outlen 21 or more); -1: none. */
int sim_parse_iccid(const char* str, char* out, size_t outlen);

/* The PIN attempts left: "+QPINC: \"SC\",3,10" (Quectel) or Huawei's "^CPIN: SIM PIN,3,10,3,10,3". -1: not said. */
int sim_parse_pin_tries(const char* str);

/* "+CLCK: <status>" (AT+CLCK="SC",2: is the SIM's PIN switched on?): 1 on, 0 off, -1 not a +CLCK line. */
int sim_parse_clck(const char* str);

#endif /* CHAN_QUECTEL_SIM_PARSE_H_INCLUDED */

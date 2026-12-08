/*
   7mobile: the SIM's parsers (src/sim_parse.c): the state matched whole, the ICCID before the PIN, the PIN attempts
   left, the PIN lock.
*/
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sim_parse.h"

static int ok = 0, faults = 0;

#define ITEMS(a) (sizeof(a) / sizeof((a)[0]))

static void test_state(void)
{
    static const struct {
        const char* input;
        sim_state_t state;
        const char* name;
    } cases[] = {
        {"+CPIN: READY", SIM_STATE_READY, "READY"},
        {"+CPIN: SIM PIN", SIM_STATE_PIN, "SIM PIN"},
        {"+CPIN: SIM PUK\r", SIM_STATE_PUK, "SIM PUK"},
        {"+CPIN: PH-SIM PIN", SIM_STATE_OTHER, "PH-SIM PIN"},
        {"+CPIN: SIM PIN2", SIM_STATE_OTHER, "SIM PIN2"},
        {"+CPIN: SIM PUK2", SIM_STATE_OTHER, "SIM PUK2"},
        {"+CPIN: NOT INSERTED", SIM_STATE_OTHER, "NOT INSERTED"},
        {"+CPIN: NOT READY", SIM_STATE_OTHER, "NOT READY"},
        {"+CPIN:READY", SIM_STATE_READY, "READY"},
        {"+CPIN: \"SIM PIN\"", SIM_STATE_PIN, "SIM PIN"},
        {"+CPIN: ", SIM_STATE_UNKNOWN, ""},
        {"ERROR", SIM_STATE_UNKNOWN, ""},
    };
    for (unsigned i = 0; i < ITEMS(cases); i++) {
        char name[32];
        const sim_state_t st = sim_parse_state(cases[i].input, strlen(cases[i].input), name, sizeof(name));
        const int good       = st == cases[i].state && !strcmp(name, cases[i].name);
        fprintf(stderr, "sim_parse_state(\"%s\") = %d \"%s\"\t%s\n", cases[i].input, st, name, good ? "OK" : "FAIL");
        good ? ok++ : faults++;
    }
    {
        char tiny[4];
        sim_parse_state("+CPIN: NOT INSERTED", 19, tiny, sizeof(tiny));
        const int good = !strcmp(tiny, "NOT");
        fprintf(stderr, "sim_parse_state into a small buffer = \"%s\"\t%s\n", tiny, good ? "OK" : "FAIL");
        good ? ok++ : faults++;
    }
}

static void test_iccid(void)
{
    static const struct {
        const char* input;
        const char* iccid;
    } cases[] = {
        {"+QCCID: 8923401000000000012F", "8923401000000000012"},
        {"+QCCID: 89234010000000000011", "89234010000000000011"},
        {"^ICCID: 89234010000000000011", "89234010000000000011"},
        {"+CCID: \"89234010000000000011\"", "89234010000000000011"},
        {"+ICCID: 89234010000000000011", "89234010000000000011"},
        {"+CRSM: 144,0,\"98324300000000000021\"", "89233400000000000012"},
        {"+CRSM: 144,0,\"983243010000000010F2\"", "8923341000000000012"},
        {"+CRSM: 148,4,\"\"", ""},
        {"+CRSM: 144,0,\"\"", ""},
        {"+QCCID: 12345", ""},
        {"+QCCID: 8923401000000000A012", ""},
        {"8923401000000000012", ""},
    };
    for (unsigned i = 0; i < ITEMS(cases); i++) {
        char out[32] = "";
        const int rv   = sim_parse_iccid(cases[i].input, out, sizeof(out));
        const int good = cases[i].iccid[0] ? (rv == 0 && !strcmp(out, cases[i].iccid)) : rv == -1;
        fprintf(stderr, "sim_parse_iccid(\"%s\") = %d \"%s\"\t%s\n", cases[i].input, rv, rv ? "" : out, good ? "OK" : "FAIL");
        good ? ok++ : faults++;
    }
    {
        char small[8];
        const int good = sim_parse_iccid("+QCCID: 89234010000000000011", small, sizeof(small)) == -1;
        fprintf(stderr, "sim_parse_iccid into a small buffer refused\t%s\n", good ? "OK" : "FAIL");
        good ? ok++ : faults++;
    }
}

static void test_tries_and_lock(void)
{
    static const struct {
        const char* input;
        int tries;
    } tries[] = {
        {"+QPINC: \"SC\",3,10", 3},
        {"+QPINC: \"SC\",1,10", 1},
        {"+QPINC: \"SC\",0,10", 0},
        {"+QPINC: \"P2\",3,10", -1},
        {"^CPIN: SIM PIN,3,10,3,10,3", 3},
        {"^CPIN: READY,,10,2,10,3", 2},
        {"^CPIN: SIM PUK,10,10,0,10,3", 0},
        {"^CPIN: READY", -1},
        {"+CPIN: SIM PIN", -1},
    };
    static const struct {
        const char* input;
        int on;
    } clcks[] = {
        {"+CLCK: 1", 1}, {"+CLCK: 0", 0}, {"+CLCK:1", 1}, {"+CLCK: 1,7", 1}, {"+CLCK: x", -1}, {"+CLCK: 10", -1}, {"+CLIP: 1", -1},
    };
    for (unsigned i = 0; i < ITEMS(tries); i++) {
        const int rv = sim_parse_pin_tries(tries[i].input);
        fprintf(stderr, "sim_parse_pin_tries(\"%s\") = %d\t%s\n", tries[i].input, rv, rv == tries[i].tries ? "OK" : "FAIL");
        rv == tries[i].tries ? ok++ : faults++;
    }
    for (unsigned i = 0; i < ITEMS(clcks); i++) {
        const int rv = sim_parse_clck(clcks[i].input);
        fprintf(stderr, "sim_parse_clck(\"%s\") = %d\t%s\n", clcks[i].input, rv, rv == clcks[i].on ? "OK" : "FAIL");
        rv == clcks[i].on ? ok++ : faults++;
    }
}

int main(void)
{
    test_state();
    test_iccid();
    test_tries_and_lock();
    fprintf(stderr, "done %d tests: %d OK %d FAILS\n", ok + faults, ok, faults);
    return faults ? 1 : 0;
}

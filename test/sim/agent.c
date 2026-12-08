/*
   The 7mobile agent's socket client (src/sim_agent.c): requests, answers, the socket's owner checked, timeouts.
   A fake agent serves a real Unix socket from a child process.
*/
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "sim_agent.h"

static int ok = 0, faults = 0;

#define CHECK(cond, what) do { if(cond) { ok++; } else { faults++; fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, what); } } while(0)
#define CHECK_STR(got, want, what) do { if(!strcmp((got), (want))) { ok++; } else { faults++; fprintf(stderr, "FAIL %s:%d %s: got '%s' want '%s'\n", __FILE__, __LINE__, what, (got), (want)); } } while(0)

static void test_requests(void)
{
	char buf[512];
	CHECK(sim_agent_pin_request(buf, sizeof(buf), "dongle0", "89234010000000000011", "861234567890001") == 0, "pin request built");
	CHECK_STR(buf, "{\"op\":\"pin\",\"device\":\"dongle0\",\"iccid\":\"89234010000000000011\",\"imei\":\"861234567890001\"}", "pin request");
	CHECK(sim_agent_pin_request(buf, sizeof(buf), "dong\"le\\1\n", "8923", "") == 0, "escaped");
	CHECK_STR(buf, "{\"op\":\"pin\",\"device\":\"dong\\\"le\\\\1\\u000a\",\"iccid\":\"8923\",\"imei\":\"\"}", "escaping");
	CHECK(sim_agent_pin_request(buf, 20, "dongle0", "89234010000000000011", "861234567890001") == -1, "too small");

	CHECK(sim_agent_result_request(buf, sizeof(buf), "dongle0", 12, "8923", "621300000000011", "unlocked", "pending", "") == 0, "result built");
	CHECK_STR(buf, "{\"op\":\"result\",\"device\":\"dongle0\",\"unlock_id\":12,\"iccid\":\"8923\",\"result\":\"unlocked\",\"imsi\":\"621300000000011\",\"used\":\"pending\"}", "result");
	CHECK(sim_agent_result_request(buf, sizeof(buf), "dongle1", 7, "8923", "", "rejected", "", "pending,pin") == 0, "rejected built");
	CHECK_STR(buf, "{\"op\":\"result\",\"device\":\"dongle1\",\"unlock_id\":7,\"iccid\":\"8923\",\"result\":\"rejected\",\"rejected\":[\"pending\",\"pin\"]}", "rejected list");
}

static void test_parse(void)
{
	struct sim_agent_reply r;
	CHECK(sim_agent_parse_reply("{\"unlock_id\":12,\"pin\":\"48213907\"}", &r) == 0 && r.unlock_id == 12, "pin answer");
	CHECK_STR(r.pin, "48213907", "pin");
	CHECK(r.pending[0] == 0 && r.new_pin[0] == 0 && r.refused[0] == 0, "nothing else");
	CHECK(sim_agent_parse_reply(" { \"pin\" : \"1111\" , \"pending\":\"2222\", \"unlock_id\": 3 } \n", &r) == 0, "spaces");
	CHECK_STR(r.pending, "2222", "pending");
	CHECK(sim_agent_parse_reply("{\"unlock_id\":9,\"pin\":\"1111\",\"new_pin\":\"33334444\"}", &r) == 0, "a change");
	CHECK_STR(r.new_pin, "33334444", "new_pin");
	CHECK(sim_agent_parse_reply("{\"refused\":\"busy\",\"retry_in\":60}", &r) == 0 && r.retry_in == 60, "refused");
	CHECK_STR(r.refused, "busy", "refused word");
	CHECK(sim_agent_parse_reply("{\"ok\":true,\"reset\":true,\"queued\":false}", &r) == 0 && r.ok == 1 && r.reset == 1, "result answer");
	CHECK(sim_agent_parse_reply("{\"refused\":\"revoked\",\"reset\":\"all\",\"error\":\"x\"}", &r) == 0 && r.reset == 0, "reset all is not ours");
	CHECK(sim_agent_parse_reply("{\"x\":[1,{\"y\":[\"z\"]},null],\"pin\":\"\\u0031234\",\"w\":-1.5e3}", &r) == 0, "unknown keys skipped");
	CHECK_STR(r.pin, "1234", "escaped digit");
	CHECK(sim_agent_parse_reply("{\"pin\":\"12345678901234567890\"}", &r) == -1, "a PIN too long for its buffer");
	CHECK(sim_agent_parse_reply("{\"pin\":\"1234\"", &r) == -1, "unclosed");
	CHECK(sim_agent_parse_reply("[\"pin\"]", &r) == -1, "not an object");
	CHECK(sim_agent_parse_reply("{\"pin\":1234}", &r) == -1, "a PIN must be a string");
	CHECK(sim_agent_parse_reply("{}", &r) == 0 && r.unlock_id == 0, "empty");
	CHECK(sim_pin_valid("1234") && sim_pin_valid("48213907") && !sim_pin_valid("123") && !sim_pin_valid("123456789") && !sim_pin_valid("12a4") && !sim_pin_valid("1234\"") , "PIN check");
	{
		char secret[9] = "48213907";
		sim_wipe(secret, sizeof(secret));
		CHECK(secret[0] == 0 && secret[7] == 0, "wiped");
	}
}

/* A fake agent: answers each connection's line with the next scripted answer (or never, for "SILENT"). */
static pid_t serve(const char* path, const char* const* answers, int n)
{
	struct sockaddr_un addr;
	int s = socket(AF_UNIX, SOCK_STREAM, 0);
	pid_t pid;
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	strcpy(addr.sun_path, path);
	unlink(path);
	if(bind(s, (struct sockaddr*)&addr, sizeof(addr)) || listen(s, 4))
	{
		perror("fake agent");
		exit(2);
	}
	pid = fork();
	if(pid == 0)
	{
		int i;
		for(i = 0; i < n; i++)
		{
			char line[1024];
			ssize_t got;
			int c = accept(s, NULL, NULL);
			if(c < 0)
				_exit(3);
			got = recv(c, line, sizeof(line) - 1, 0);
			(void)got;
			if(strcmp(answers[i], "SILENT"))
			{
				send(c, answers[i], strlen(answers[i]), MSG_NOSIGNAL);
				send(c, "\n", 1, MSG_NOSIGNAL);
			}
			else
				sleep(1);
			close(c);
		}
		_exit(0);
	}
	close(s);
	return pid;
}

static void test_socket(void)
{
	static const char* const answers[] = {
		"{\"unlock_id\":12,\"pin\":\"48213907\"}",
		"{\"refused\":\"modem_not_approved\",\"retry_in\":300}",
		"{\"ok\":true,\"reset\":true}",
		"{\"unlock_id\":13,\"pin\":\"1234\"}",	/* asked by someone expecting another uid: never read */
		"SILENT",
		"not json",
	};
	char path[64], err[160], req[256];
	struct sim_agent_reply r;
	struct timespec t0, t1;
	long ms;
	int status;
	pid_t pid;

	snprintf(path, sizeof(path), "/tmp/chan-quectel-agent-test-%d.sock", (int)getpid());
	pid = serve(path, answers, 6);
	sim_agent_pin_request(req, sizeof(req), "dongle0", "89234010000000000011", "861234567890001");

	CHECK(sim_agent_call(path, getuid(), req, &r, 2000, err, sizeof(err)) == 0 && r.unlock_id == 12, "a PIN through the socket");
	CHECK_STR(r.pin, "48213907", "the PIN");
	CHECK(sim_agent_call(path, getuid(), req, &r, 2000, err, sizeof(err)) == 0 && r.retry_in == 300, "a refusal");
	CHECK_STR(r.refused, "modem_not_approved", "its word");
	CHECK(sim_agent_call(path, (uid_t)-1, "{\"op\":\"result\"}", &r, 2000, err, sizeof(err)) == 0 && r.ok && r.reset, "a result: reset");
	CHECK(sim_agent_call(path, getuid() + 4242, req, &r, 2000, err, sizeof(err)) == -1 && strstr(err, "not the agent's") != NULL, "served by another user: refused");
	CHECK(r.pin[0] == 0, "nothing kept from a refused socket");
	clock_gettime(CLOCK_MONOTONIC, &t0);
	CHECK(sim_agent_call(path, getuid(), req, &r, 300, err, sizeof(err)) == -1 && strstr(err, "no answer") != NULL, "a silent agent: timeout");
	clock_gettime(CLOCK_MONOTONIC, &t1);
	ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
	CHECK(ms >= 250 && ms < 1500, "the timeout kept");
	CHECK(sim_agent_call(path, getuid(), req, &r, 2000, err, sizeof(err)) == -1 && strstr(err, "not JSON") != NULL, "garbage");
	waitpid(pid, &status, 0);
	unlink(path);
	CHECK(sim_agent_call(path, getuid(), req, &r, 500, err, sizeof(err)) == -1 && strstr(err, "connect") != NULL, "no agent");
}

int main(void)
{
	signal(SIGPIPE, SIG_IGN);
	test_requests();
	test_parse();
	test_socket();
	fprintf(stderr, "done %d tests: %d OK %d FAILS\n", ok + faults, ok, faults);
	return faults ? 1 : 0;
}

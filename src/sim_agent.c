/*
   The 7mobile agent's socket client (7mobile fork): see sim_agent.h. Never logs or keeps a PIN.
*/
#ifndef _GNU_SOURCE
#define _GNU_SOURCE			/* struct ucred */
#endif

#include "sim_agent.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

void sim_wipe(void* p, size_t n)
{
	volatile unsigned char* v = p;
	while(n--)
		*v++ = 0;
}

int sim_pin_valid(const char* pin)
{
	size_t n = strlen(pin), i;
	if(n < 4 || n > 8)
		return 0;
	for(i = 0; i < n; i++)
	{
		if(pin[i] < '0' || pin[i] > '9')
			return 0;
	}
	return 1;
}

/* A JSON string value: the characters that must be escaped are; anything else is copied. */
static int sa_put_str(char* buf, size_t len, size_t* at, const char* key, const char* value)
{
	size_t n = *at;
	const char* p;
	int w = snprintf(buf + n, len - n, "%s\"%s\":\"", n > 1 ? "," : "", key);
	if(w < 0 || (size_t)w >= len - n)
		return -1;
	n += w;
	for(p = value ? value : ""; *p; p++)
	{
		unsigned char c = *p;
		if(n + 7 >= len)
			return -1;
		if(c == '"' || c == '\\')
		{
			buf[n++] = '\\';
			buf[n++] = c;
		}
		else if(c < 0x20)
		{
			n += snprintf(buf + n, len - n, "\\u%04x", c);
		}
		else
			buf[n++] = c;
	}
	if(n + 2 >= len)
		return -1;
	buf[n++] = '"';
	buf[n] = '\0';
	*at = n;
	return 0;
}

int sim_agent_pin_request(char* buf, size_t len, const char* device, const char* iccid, const char* imei)
{
	size_t at = 0;
	if(len < 2)
		return -1;
	buf[at++] = '{';
	buf[at] = '\0';
	if(sa_put_str(buf, len, &at, "op", "pin") || sa_put_str(buf, len, &at, "device", device) || sa_put_str(buf, len, &at, "iccid", iccid)
		|| sa_put_str(buf, len, &at, "imei", imei) || at + 2 >= len)
		return -1;
	buf[at++] = '}';
	buf[at] = '\0';
	return 0;
}

int sim_agent_result_request(char* buf, size_t len, const char* device, long unlock_id, const char* iccid, const char* imsi, const char* result,
	const char* used, const char* rejected)
{
	size_t at = 0;
	int w;
	if(len < 2)
		return -1;
	buf[at++] = '{';
	buf[at] = '\0';
	if(sa_put_str(buf, len, &at, "op", "result") || sa_put_str(buf, len, &at, "device", device))
		return -1;
	w = snprintf(buf + at, len - at, ",\"unlock_id\":%ld", unlock_id);
	if(w < 0 || (size_t)w >= len - at)
		return -1;
	at += w;
	if(sa_put_str(buf, len, &at, "iccid", iccid) || sa_put_str(buf, len, &at, "result", result))
		return -1;
	if(imsi && *imsi && sa_put_str(buf, len, &at, "imsi", imsi))
		return -1;
	if(used && *used && sa_put_str(buf, len, &at, "used", used))
		return -1;
	if(rejected && *rejected)
	{
		/* "pending,pin" -> ["pending","pin"] */
		char one[16];
		const char* p = rejected;
		int first = 1;
		w = snprintf(buf + at, len - at, ",\"rejected\":[");
		if(w < 0 || (size_t)w >= len - at)
			return -1;
		at += w;
		while(*p)
		{
			size_t k = strcspn(p, ",");
			if(k == 0 || k >= sizeof(one))
				return -1;
			memcpy(one, p, k);
			one[k] = '\0';
			w = snprintf(buf + at, len - at, "%s\"%s\"", first ? "" : ",", one);
			if(w < 0 || (size_t)w >= len - at)
				return -1;
			at += w;
			first = 0;
			p += k;
			if(*p == ',')
				p++;
		}
		if(at + 2 >= len)
			return -1;
		buf[at++] = ']';
		buf[at] = '\0';
	}
	if(at + 2 >= len)
		return -1;
	buf[at++] = '}';
	buf[at] = '\0';
	return 0;
}

/* ---------------------------------------------------------------------------------------------- a small JSON reader */

static const char* sa_skip_ws(const char* p)
{
	while(*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
		p++;
	return p;
}

/* A string at p (after its opening quote) into out (may be NULL: skipped). Returns the character after the closing
   quote, or NULL. Escapes: \" \\ \/ \b \f \n \r \t, and \u00XX (anything wider is refused: no PIN or word needs it). */
static const char* sa_read_str(const char* p, char* out, size_t outlen)
{
	size_t n = 0;
	while(*p && *p != '"')
	{
		char c = *p++;
		if(c == '\\')
		{
			c = *p++;
			switch(c)
			{
				case '"': case '\\': case '/': break;
				case 'b': c = '\b'; break;
				case 'f': c = '\f'; break;
				case 'n': c = '\n'; break;
				case 'r': c = '\r'; break;
				case 't': c = '\t'; break;
				case 'u':
				{
					unsigned v;
					if(sscanf(p, "%4x", &v) != 1 || v > 0x7f)
						return NULL;
					c = (char)v;
					p += 4;
					break;
				}
				default:
					return NULL;
			}
		}
		if(out)
		{
			if(n + 1 >= outlen)
				return NULL;
			out[n++] = c;
		}
	}
	if(*p != '"')
		return NULL;
	if(out)
		out[n] = '\0';
	return p + 1;
}

/* Skips any value: string, number, true/false/null, array or object. */
static const char* sa_skip_value(const char* p, int depth)
{
	p = sa_skip_ws(p);
	if(depth > 8)
		return NULL;
	if(*p == '"')
		return sa_read_str(p + 1, NULL, 0);
	if(*p == '[' || *p == '{')
	{
		char close = *p == '[' ? ']' : '}';
		p = sa_skip_ws(p + 1);
		if(*p == close)
			return p + 1;
		for(;;)
		{
			if(close == '}')
			{
				if(*p != '"' || !(p = sa_read_str(p + 1, NULL, 0)))
					return NULL;
				p = sa_skip_ws(p);
				if(*p++ != ':')
					return NULL;
			}
			if(!(p = sa_skip_value(p, depth + 1)))
				return NULL;
			p = sa_skip_ws(p);
			if(*p == ',')
			{
				p = sa_skip_ws(p + 1);
				continue;
			}
			return *p == close ? p + 1 : NULL;
		}
	}
	if(*p == '-' || (*p >= '0' && *p <= '9'))
	{
		char* end;
		strtod(p, &end);
		return end == p ? NULL : end;
	}
	if(strncmp(p, "true", 4) == 0)
		return p + 4;
	if(strncmp(p, "false", 5) == 0)
		return p + 5;
	if(strncmp(p, "null", 4) == 0)
		return p + 4;
	return NULL;
}

int sim_agent_parse_reply(const char* json, struct sim_agent_reply* r)
{
	const char* p = sa_skip_ws(json);
	sim_wipe(r, sizeof(*r));
	if(*p++ != '{')
		return -1;
	p = sa_skip_ws(p);
	if(*p == '}')
		return 0;
	for(;;)
	{
		char key[24];
		p = sa_skip_ws(p);
		if(*p != '"' || !(p = sa_read_str(p + 1, key, sizeof(key))))
			return -1;
		p = sa_skip_ws(p);
		if(*p++ != ':')
			return -1;
		p = sa_skip_ws(p);
		if(!strcmp(key, "pin") || !strcmp(key, "pending") || !strcmp(key, "new_pin") || !strcmp(key, "refused"))
		{
			char* out = !strcmp(key, "pin") ? r->pin : !strcmp(key, "pending") ? r->pending : !strcmp(key, "new_pin") ? r->new_pin : r->refused;
			size_t outlen = !strcmp(key, "refused") ? sizeof(r->refused) : SIM_PIN_MAX;
			if(*p == 'n' && strncmp(p, "null", 4) == 0)
				p += 4;
			else if(*p != '"' || !(p = sa_read_str(p + 1, out, outlen)))
				return -1;
		}
		else if(!strcmp(key, "unlock_id") || !strcmp(key, "retry_in"))
		{
			char* end;
			double v = strtod(p, &end);
			if(end == p || v < 0 || v > 1e15)
				return -1;
			if(!strcmp(key, "unlock_id"))
				r->unlock_id = (long)v;
			else
				r->retry_in = v > 86400 ? 86400 : (int)v;
			p = end;
		}
		else if(!strcmp(key, "ok") || !strcmp(key, "reset"))
		{
			int v;
			if(strncmp(p, "true", 4) == 0)
			{
				v = 1;
				p += 4;
			}
			else if(strncmp(p, "false", 5) == 0)
			{
				v = 0;
				p += 5;
			}
			else if(!(p = sa_skip_value(p, 0)))	/* "reset":"all" and the like: not a boolean, not ours */
				return -1;
			else
				v = 0;
			if(!strcmp(key, "ok"))
				r->ok = v;
			else
				r->reset = v;
		}
		else if(!(p = sa_skip_value(p, 0)))
			return -1;
		p = sa_skip_ws(p);
		if(*p == ',')
		{
			p++;
			continue;
		}
		return *p == '}' ? 0 : -1;
	}
}

/* ---------------------------------------------------------------------------------------------------- the socket */

static long sa_ms_left(const struct timespec* deadline)
{
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return (deadline->tv_sec - now.tv_sec) * 1000L + (deadline->tv_nsec - now.tv_nsec) / 1000000L;
}

int sim_agent_call(const char* path, uid_t agent_uid, const char* request, struct sim_agent_reply* reply, int timeout_ms, char* err, size_t errlen)
{
	struct sockaddr_un addr;
	struct ucred cred;
	socklen_t clen = sizeof(cred);
	struct timespec deadline;
	char line[1024];
	size_t n = 0;
	int fd, rv = -1;
	size_t reqlen = strlen(request);

	sim_wipe(reply, sizeof(*reply));
	if(strlen(path) >= sizeof(addr.sun_path))
	{
		snprintf(err, errlen, "socket path too long");
		return -1;
	}
	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if(fd < 0)
	{
		snprintf(err, errlen, "socket: %s", strerror(errno));
		return -1;
	}
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	strcpy(addr.sun_path, path);
	if(connect(fd, (struct sockaddr*)&addr, sizeof(addr)) != 0)
	{
		snprintf(err, errlen, "connect %s: %s", path, strerror(errno));
		goto out;
	}
	/* Whoever serves the socket must be the agent's user (the kernel says who; a socket left by anyone else is not). */
	if(getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &clen) != 0)
	{
		snprintf(err, errlen, "SO_PEERCRED: %s", strerror(errno));
		goto out;
	}
	if(agent_uid != (uid_t)-1 && cred.uid != agent_uid)
	{
		snprintf(err, errlen, "the socket is served by uid %u, not the agent's (%u)", (unsigned)cred.uid, (unsigned)agent_uid);
		goto out;
	}
	clock_gettime(CLOCK_MONOTONIC, &deadline);
	deadline.tv_sec += timeout_ms / 1000;
	deadline.tv_nsec += (timeout_ms % 1000) * 1000000L;
	if(deadline.tv_nsec >= 1000000000L)
	{
		deadline.tv_sec++;
		deadline.tv_nsec -= 1000000000L;
	}
	if(send(fd, request, reqlen, MSG_NOSIGNAL) != (ssize_t)reqlen || send(fd, "\n", 1, MSG_NOSIGNAL) != 1)
	{
		snprintf(err, errlen, "send: %s", strerror(errno));
		goto out;
	}
	for(;;)
	{
		struct pollfd pfd = { fd, POLLIN, 0 };
		long left = sa_ms_left(&deadline);
		ssize_t got;
		char* nl;
		if(left <= 0)
		{
			snprintf(err, errlen, "no answer in %d ms", timeout_ms);
			goto out;
		}
		if(poll(&pfd, 1, (int)left) <= 0)
			continue;
		got = recv(fd, line + n, sizeof(line) - 1 - n, 0);
		if(got <= 0)
		{
			snprintf(err, errlen, "the agent closed the connection without an answer");
			goto out;
		}
		n += got;
		line[n] = '\0';
		nl = memchr(line, '\n', n);
		if(nl)
		{
			*nl = '\0';
			break;
		}
		if(n >= sizeof(line) - 1)
		{
			snprintf(err, errlen, "answer too long");
			goto out;
		}
	}
	if(sim_agent_parse_reply(line, reply) != 0)
	{
		snprintf(err, errlen, "the agent's answer is not JSON");
		goto out;
	}
	rv = 0;
out:
	sim_wipe(line, sizeof(line));
	close(fd);
	return rv;
}

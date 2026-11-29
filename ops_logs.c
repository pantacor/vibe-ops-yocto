/* logs: the journal on systemd, the syslog file or logread on init.d systems. */
#include "vibe_ops.h"
#include <ctype.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MAX_LINES 1000
#define CHUNK (1 << 20) /* log bytes read by one call on init.d systems */

static const char *const levels[] = {"emerg",	"alert",  "crit", "err",
				     "warning", "notice", "info", "debug"};

struct line {
	const char *service, *level;
	long pid;	/* 0 when unknown */
	long long usec; /* time since the epoch, -1 when the line has none */
	char cursor[300];
};

static void fmt_time(long long usec, char *out, size_t size)
{
	time_t sec = usec / 1000000;
	struct tm tm;
	size_t n;

	gmtime_r(&sec, &tm);
	n = strftime(out, size, "%Y-%m-%dT%H:%M:%S", &tm);
	snprintf(out + n, size - n, ".%06lldZ", usec % 1000000);
}

static void add_line(J lines, const struct line *l, const char *text, size_t n)
{
	J o = json_object_new_object();
	char *copy = xrealloc(NULL, n + 1), when[48];
	struct timespec now;

	clock_gettime(CLOCK_REALTIME,
		      &now); /* a line without a time of its own gets the read time */
	fmt_time(l->usec >= 0 ? l->usec : now.tv_sec * 1000000LL + now.tv_nsec / 1000, when,
		 sizeof when);
	memcpy(copy, text, n);
	utf8_clean(copy, n);
	if (l->service)
		json_object_object_add(o, "service", json_object_new_string(l->service));
	if (l->pid)
		json_object_object_add(o, "pid", json_object_new_int64(l->pid));
	json_object_object_add(o, "cursor", json_object_new_string(l->cursor));
	json_object_object_add(o, "time", json_object_new_string(when));
	json_object_object_add(o, "level", json_object_new_string(l->level));
	json_object_object_add(o, "text", json_object_new_string_len(copy, n));
	json_object_array_add(lines, o);
	free(copy);
}

/* Keeps the last n lines. */
static void keep_last(J lines, long n)
{
	long have = json_object_array_length(lines);

	if (have > n)
		json_object_array_del_idx(lines, 0, have - n);
}

/* Reads ".123456" and returns the microseconds; p moves past the digits. */
static long frac_usec(const char **p)
{
	long us = 0;
	int digits = 0;

	if (**p != '.')
		return 0;
	for ((*p)++; isdigit((unsigned char)**p); (*p)++, digits++)
		if (digits < 6)
			us = us * 10 + **p - '0';
	for (; digits < 6; digits++)
		us *= 10;
	return us;
}

/* Reads the time a log line starts with: RFC 3339, "2006/01/02 15:04:05" or "Nov 23 22:01:14".
 * Returns the text after it, or NULL when the line has no time. kind 2 is the Go style. */
static const char *line_time(const char *s, long long *usec, int *kind)
{
	struct tm tm = {.tm_isdst = -1};
	const char *p;
	time_t t, now = time(NULL);
	long us;

	*kind = 0;
	if ((p = strptime(s, "%Y-%m-%dT%H:%M:%S", &tm))) {
		long off = 0;

		us = frac_usec(&p);
		if (*p == 'Z')
			p++;
		else if ((*p == '+' || *p == '-') && isdigit((unsigned char)p[1])) {
			off = (atol(p + 1) * 60 + atol(p + 4)) * 60 * (*p == '-' ? -1 : 1);
			p += 6;
		}
		*usec = ((long long)timegm(&tm) - off) * 1000000 + us;
		return p;
	}
	if ((p = strptime(s, "%Y/%m/%d %H:%M:%S", &tm)))
		*kind = 2;
	else if ((p = strptime(s, "%b %d %H:%M:%S", &tm))) {
		struct tm cur, probe;

		localtime_r(&now, &cur);
		tm.tm_year = cur.tm_year;
		probe = tm;
		if (mktime(&probe) > now + 86400) /* it is last year's line */
			tm.tm_year--;
	}
	if (!p)
		return NULL;
	us = frac_usec(&p);
	if ((t = mktime(&tm)) == (time_t)-1)
		return NULL;
	*usec = (long long)t * 1000000 + us;
	return p;
}

/* BusyBox syslogd writes "fac.lvl" after the host name. */
static const char *fac_level(const char *s, const char **level)
{
	static const struct {
		const char *word;
		int idx;
	} names[] = {{"emerg", 0},  {"panic", 0}, {"alert", 1}, {"crit", 2},
		     {"err", 3},    {"error", 3}, {"warn", 4},	{"warning", 4},
		     {"notice", 5}, {"info", 6},  {"debug", 7}};
	const char *dot = memchr(s, '.', strcspn(s, " "));

	if (!dot)
		return NULL;
	for (size_t i = 0; i < sizeof names / sizeof *names; i++)
		if (strlen(names[i].word) == strcspn(dot + 1, " ") &&
		    !strncmp(dot + 1, names[i].word, strlen(names[i].word))) {
			*level = levels[names[i].idx];
			return dot + 1 + strlen(names[i].word);
		}
	return NULL;
}

/* A syslog line becomes a log line with the service (the tag), pid, level and time it carries. */
static void add_syslog(J lines, const char *line, const char *svc, const char *cursor)
{
	struct line l = {.level = "info", .usec = -1};
	char tag[64] = "";
	const char *p, *rest;
	int kind;

	snprintf(l.cursor, sizeof l.cursor, "%s", cursor);
	if ((p = line_time(line, &l.usec, &kind)) && !kind) { /* then "host [fac.lvl] tag[pid]: " */
		p += strspn(p, " ");
		p += strcspn(p, " ");
		p += strspn(p, " ");
		if ((rest = fac_level(p, &l.level)))
			p = rest + strspn(rest, " ");
		size_t n = strcspn(p, " [:");

		if (n < sizeof tag && (p[n] == ':' || (p[n] == '[' && strchr(p + n, ']')))) {
			snprintf(tag, sizeof tag, "%.*s", (int)n, p);
			if (p[n] == '[')
				l.pid = atol(p + n + 1);
			l.service = tag;
		}
	}
	if (svc && (!l.service || strcmp(tag, svc)))
		return;
	add_line(lines, &l, line, strlen(line));
}

static int logs_journal(const char *svc, const char *cursor, long tail, J lines, char *cursor_out)
{
	char unit[160], after[300], count[16];
	char *argv[12] = {"journalctl", "-o", "json", "--no-pager"};
	int n = 4, e = 0, got = 0;
	struct run_opts o = {.argv = argv, .timeout_s = 30, .cap = 4 << 20};
	struct run_res r;
	char *line, *save = NULL;

	if (svc) {
		snprintf(unit, sizeof unit, "%s%s", svc, strchr(svc, '.') ? "" : ".service");
		argv[n++] = "-u", argv[n++] = unit;
	}
	if (cursor) {
		snprintf(after, sizeof after, "--after-cursor=%s", cursor);
		argv[n++] = after;
	} else {
		snprintf(count, sizeof count, "%ld", tail);
		argv[n++] = "-n", argv[n++] = count;
	}
	argv[n] = NULL;
	if ((e = run(&o, &r)) || (r.code && !*r.out)) {
		e = e ? e : fail(E_FAILED, "journalctl failed: %.200s", r.err);
		run_free(&r);
		return e;
	}
	for (line = strtok_r(r.out, "\n", &save); line && got < MAX_LINES;
	     line = strtok_r(NULL, "\n", &save)) {
		J v = json_tokener_parse(line), f;
		struct line l = {.level = "info", .usec = -1};
		const char *msg = "(binary message)", *ts, *cur;
		long p;

		if (!v)
			continue; /* a line cut off by the output cap */
		if (json_object_object_get_ex(v, "MESSAGE", &f) &&
		    json_object_is_type(f, json_type_string))
			msg = json_object_get_string(f);
		if ((p = atol(arg_str(v, "PRIORITY") ? arg_str(v, "PRIORITY") : "6")) >= 0 && p < 8)
			l.level = levels[p];
		l.service = arg_str(v, "_SYSTEMD_UNIT");
		l.pid = atol(arg_str(v, "_PID") ? arg_str(v, "_PID") : "0");
		if ((ts = arg_str(v, "_SOURCE_REALTIME_TIMESTAMP")) ||
		    (ts = arg_str(v, "__REALTIME_TIMESTAMP")))
			l.usec = atoll(ts);
		if ((cur = arg_str(v, "__CURSOR")))
			snprintf(l.cursor, sizeof l.cursor, "%s", cur);
		add_line(lines, &l, msg, strlen(msg));
		if (cur)
			snprintf(cursor_out, 300, "%s", cur);
		json_object_put(v);
		got++;
	}
	run_free(&r);
	return 0;
}

static int logs_file(const char *path, const char *svc, const char *cursor, J lines,
		     char *cursor_out)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	struct stat st;
	unsigned long ino = 0;
	long long off = 0;
	char *buf, *end, *line, *save = NULL;
	ssize_t n;
	int resume;

	if (fd < 0 || fstat(fd, &st))
		return fail_errno(path);
	resume = cursor && sscanf(cursor, "%lu:%lld", &ino, &off) == 2 && ino == st.st_ino &&
		 off <= st.st_size;
	if (!resume) /* no cursor, or the file was rotated or cut: start at the top or the tail */
		off = !cursor && st.st_size > CHUNK ? st.st_size - CHUNK : 0;
	buf = xrealloc(NULL, CHUNK + 1);
	n = pread(fd, buf, CHUNK, off);
	close(fd);
	if (n < 0)
		n = 0;
	buf[n] = 0;
	if (!resume && off && (line = memchr(buf, '\n', n))) /* started inside a line */
		off += line + 1 - buf, memmove(buf, line + 1, n -= line + 1 - buf);
	end = n ? memrchr(buf, '\n', n) : NULL;
	n = end ? end - buf + 1 : 0; /* only whole lines; the rest is read next time */
	buf[n] = 0;
	snprintf(cursor_out, 300, "%lu:%lld", (unsigned long)st.st_ino, off + n);
	for (line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
		char cur[300];

		snprintf(cur, sizeof cur, "%lu:%lld", (unsigned long)st.st_ino,
			 off + (line - buf) + (long long)strlen(line) + 1);
		add_syslog(lines, line, svc, cur);
	}
	free(buf);
	return 0;
}

static unsigned long long hash_line(const char *s)
{
	unsigned long long h = 5381;

	while (*s)
		h = h * 33 + (unsigned char)*s++;
	return h;
}

/* logread keeps a ring in memory and has no offsets: the cursor is a hash of the last line seen. */
static int logs_logread(const char *svc, const char *cursor, J lines, char *cursor_out)
{
	char *argv[] = {"logread", NULL};
	struct run_opts o = {.argv = argv, .timeout_s = 30, .cap = 4 << 20};
	struct run_res r;
	unsigned long long want = 0;
	char **ls, *p;
	size_t n = 0, start = 0;
	int e;

	if ((e = run(&o, &r)) || r.code) {
		e = e ? e : fail(E_FAILED, "logread failed: %.200s", r.err);
		run_free(&r);
		return e;
	}
	ls = xrealloc(NULL, (r.nout + 1) * sizeof *ls);
	for (p = strtok(r.out, "\n"); p; p = strtok(NULL, "\n"))
		ls[n++] = p;
	if (cursor &&
	    sscanf(cursor, "lr:%llx", &want) == 1) /* new lines start after the last one seen */
		for (size_t i = n; i-- > 0;)
			if (hash_line(ls[i]) == want) {
				start = i + 1;
				break;
			}
	for (size_t i = start; i < n; i++) {
		char cur[40];

		snprintf(cur, sizeof cur, "lr:%016llx", hash_line(ls[i]));
		add_syslog(lines, ls[i], svc, cur);
	}
	snprintf(cursor_out, 300, "lr:%016llx", n ? hash_line(ls[n - 1]) : want);
	free(ls);
	run_free(&r);
	return 0;
}

int op_logs(J args, J *res)
{
	const char *svc = arg_str(args, "service"), *cursor = arg_str(args, "cursor");
	long tail = arg_long(args, "tail", 100);
	char path[PATH_MAX], cur[300] = "";
	J lines = json_object_new_array();

	int e = svc && strpbrk(svc, "/ \t\n[:")
		    ? fail(E_INVALID_ARGUMENT, "%s is not a service name", svc)
		    : 0;

	if (!e && (tail < 1 || tail > MAX_LINES))
		e = fail(E_INVALID_ARGUMENT, "tail must be between 1 and %d", MAX_LINES);
	if (!e && cursor)
		snprintf(cur, sizeof cur, "%s", cursor);
	if (!e && cfg.manager == M_SYSTEMD) {
		e = logs_journal(svc, cursor, tail, lines, cur);
	} else if (!e) {
		snprintf(path, sizeof path, "%s%s", cfg.root, cfg.log_file);
		if (!access(path, R_OK))
			e = logs_file(path, svc, cursor, lines, cur);
		else
			e = logs_logread(svc, cursor, lines, cur);
		if (e == E_NOT_FOUND)
			fail(e, "no log file %s and no logread", cfg.log_file);
	}
	if (e) {
		json_object_put(lines);
		return e;
	}
	if (!cursor)
		keep_last(lines, tail);
	*res = json_object_new_object();
	json_object_object_add(*res, "lines", lines);
	json_object_object_add(*res, "cursor", json_object_new_string(cur));
	return 0;
}

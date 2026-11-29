/* Shared helpers: errors, arguments, paths, base64, UTF-8, running tools. */
#include "vibe_ops.h"
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

struct config cfg;
char errmsg[512];
int err_index = -1;
int units_dirty;

/* ---- errors ---- */

static const char *const code_names[] = {
    "OK",	   "INVALID_ARGUMENT", "INVALID_PATH",
    "NOT_FOUND",   "NOT_IN_DEVMODE",   "PERMISSION_DENIED",
    "NO_SPACE",	   "FAILED",	       "INTERNAL",
    "NOT_ALLOWED",
};

const char *code_name(int code)
{
	return code_names[code];
}

int fail(int code, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(errmsg, sizeof errmsg, fmt, ap);
	va_end(ap);
	return code;
}

/* Turns the current errno into one of our codes. */
int fail_errno(const char *what)
{
	int e = errno;
	int code = e == ENOENT				     ? E_NOT_FOUND
		   : e == EACCES || e == EPERM || e == EROFS ? E_PERMISSION_DENIED
		   : e == ENOSPC || e == EDQUOT		     ? E_NO_SPACE
		   : e == ENOTDIR || e == EISDIR || e == ELOOP || e == ENAMETOOLONG ? E_INVALID_PATH
										    : E_FAILED;

	return fail(code, "%s: %s", what, strerror(e));
}

/* ---- request arguments: a missing or wrongly typed argument reads as absent ---- */

J arg_get(J args, const char *key, enum json_type type)
{
	J v;

	if (!json_object_object_get_ex(args, key, &v) || !json_object_is_type(v, type))
		return NULL;
	return v;
}

const char *arg_str(J args, const char *key)
{
	J v = arg_get(args, key, json_type_string);

	return v ? json_object_get_string(v) : NULL;
}

long arg_long(J args, const char *key, long def)
{
	J v = arg_get(args, key, json_type_int);

	return v ? (long)json_object_get_int64(v) : def;
}

int arg_bool(J args, const char *key, int def)
{
	J v = arg_get(args, key, json_type_boolean);

	return v ? json_object_get_boolean(v) : def;
}

/* ---- paths: callers name things relative to the device root ---- */

/* Cleans a caller path: "" is the root. Absolute paths and ".." are refused. */
int norm_rel(const char *in, char *out)
{
	size_t n = 0;

	if (strlen(in) > 4000)
		return fail(E_INVALID_PATH, "path is longer than 4000 bytes");
	if (in[0] == '/')
		return fail(E_INVALID_PATH, "%s is absolute: use a path relative to the root", in);
	out[0] = 0;
	for (const char *p = in; *p;) {
		size_t len = strcspn(p, "/");

		if (len == 2 && !strncmp(p, "..", 2))
			return fail(E_INVALID_PATH, "%s contains ..", in);
		if (len && !(len == 1 && *p == '.'))
			n += snprintf(out + n, PATH_MAX - n, "%s%.*s", n ? "/" : "", (int)len, p);
		p += len + (p[len] == '/');
	}
	return 0;
}

/* Is rel inside a devmode folder (strict: the folder itself does not count)? */
int in_folder(const char *rel, int strict)
{
	for (int i = 0; i < cfg.nfolders; i++) {
		size_t n = strlen(cfg.folders[i]);

		if (!strncmp(rel, cfg.folders[i], n) && (rel[n] == '/' || (!strict && !rel[n])))
			return 1;
	}
	return 0;
}

/* Reads may look inside the folders and at the folders above them. */
int visible(const char *rel)
{
	size_t n = strlen(rel);

	if (!n || in_folder(rel, 0))
		return 1;
	for (int i = 0; i < cfg.nfolders; i++)
		if (!strncmp(cfg.folders[i], rel, n) && cfg.folders[i][n] == '/')
			return 1;
	return 0;
}

/* Is path equal to prefix or below it? */
int path_under(const char *path, const char *prefix)
{
	size_t n = strlen(prefix);

	return !strncmp(path, prefix, n) && (!path[n] || path[n] == '/' || !strcmp(prefix, "/"));
}

/*
 * Real path of rel on the host. Symlinks in the parents are always followed,
 * the last name only when asked. The result must still be below the root.
 */
static int host_path(const char *rel, int follow, char *out)
{
	char dir[PATH_MAX], rest[PATH_MAX] = "", tmp[PATH_MAX];

	snprintf(dir, sizeof dir, "%s/%s", cfg.root, rel);
	if (follow && realpath(dir, out))
		return 0;
	for (;;) { /* walk up to the closest parent that exists */
		char *slash = strrchr(dir, '/');

		snprintf(tmp, sizeof tmp, "%s%s", slash + 1, rest);
		snprintf(rest, sizeof rest, "/%s", tmp);
		*slash = 0;
		if (realpath(dir[0] ? dir : "/", out))
			break;
	}
	snprintf(tmp, sizeof tmp, "%s%s", strcmp(out, "/") ? out : "", rest);
	strcpy(out, tmp);
	return 0;
}

/*
 * Checks a caller path and finds it on the host. write=1: it must be inside
 * a devmode folder. rel gets the cleaned path, real the host path.
 */
int resolve(const char *in, int follow, int write, char *rel, char *real)
{
	const char *below;
	int e;

	if ((e = norm_rel(in, rel)))
		return e;
	if (!visible(rel))
		return fail(E_INVALID_PATH, "%s is outside the devmode folders", rel);
	if (write && !in_folder(rel, 0))
		return fail(E_PERMISSION_DENIED, "%s is outside the devmode folders", rel);
	host_path(rel, follow, real);
	if (!path_under(real, cfg.realroot))
		return fail(E_INVALID_PATH, "%s leads out of the root", rel);
	below = real + strlen(cfg.realroot);
	if (*below == '/')
		below++;
	if (!visible(below) || (write && !in_folder(below, 0)))
		return fail(E_INVALID_PATH, "%s leads out of the devmode folders", rel);
	return 0;
}

/* Where systemd looks for unit files, relative to the root. */
const char *const unit_dirs[] = {"etc/systemd/system", "usr/lib/systemd/system",
				 "lib/systemd/system", "run/systemd/system", NULL};

int is_unit_path(const char *rel)
{
	for (int i = 0; unit_dirs[i]; i++)
		if (!strncmp(rel, unit_dirs[i], strlen(unit_dirs[i])))
			return 1;
	return 0;
}

/* ---- base64 and UTF-8 ---- */

static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

char *b64_encode(const unsigned char *p, size_t n)
{
	char *out = xrealloc(NULL, n / 3 * 4 + 5), *o = out;

	for (size_t i = 0; i < n; i += 3) {
		unsigned v =
		    p[i] << 16 | (i + 1 < n ? p[i + 1] << 8 : 0) | (i + 2 < n ? p[i + 2] : 0);

		*o++ = B64[v >> 18];
		*o++ = B64[v >> 12 & 63];
		*o++ = i + 1 < n ? B64[v >> 6 & 63] : '=';
		*o++ = i + 2 < n ? B64[v & 63] : '=';
	}
	*o = 0;
	return out;
}

int b64_decode(const char *s, unsigned char **out, size_t *n)
{
	unsigned char *buf = xrealloc(NULL, strlen(s) / 4 * 3 + 3);
	unsigned acc = 0;
	int bits = 0;

	*n = 0;
	for (; *s && *s != '='; s++) {
		const char *k = strchr(B64, *s);

		if (*s == '\n' || *s == '\r' || *s == ' ')
			continue;
		if (!k) {
			free(buf);
			return -1;
		}
		acc = acc << 6 | (unsigned)(k - B64);
		if ((bits += 6) >= 8) {
			bits -= 8;
			buf[(*n)++] = acc >> bits & 0xff;
		}
	}
	*out = buf;
	return 0;
}

/* Length of the valid UTF-8 character at s, 0 if there is none. */
static size_t utf8_step(const unsigned char *s, size_t n)
{
	unsigned c = s[0], cp;
	size_t len = c < 0x80	 ? 1
		     : c >= 0xf5 ? 0
		     : c >= 0xf0 ? 4
		     : c >= 0xe0 ? 3
		     : c >= 0xc2 ? 2
				 : 0;

	if (!len || len > n)
		return 0;
	cp = len == 1 ? c : c & (0xff >> (len + 1));
	for (size_t i = 1; i < len; i++) {
		if ((s[i] & 0xc0) != 0x80)
			return 0;
		cp = cp << 6 | (s[i] & 0x3f);
	}
	if ((len == 3 && (cp < 0x800 || (cp >= 0xd800 && cp < 0xe000))) ||
	    (len == 4 && (cp < 0x10000 || cp > 0x10ffff)))
		return 0;
	return len;
}

int utf8_ok(const unsigned char *s, size_t n)
{
	for (size_t k; n; s += k, n -= k)
		if (!(k = utf8_step(s, n)))
			return 0;
	return 1;
}

/* Replaces every byte that is not valid UTF-8 with '?', so JSON can carry it. */
void utf8_clean(char *s, size_t n)
{
	for (size_t i = 0, k; i < n; i += k ? k : 1)
		if (!(k = utf8_step((unsigned char *)s + i, n - i)))
			s[i] = '?';
}

/* ---- files ---- */

void *xrealloc(void *p, size_t n)
{
	p = realloc(p, n ? n : 1);
	if (!p) {
		fputs("vibe-ops: out of memory\n", stderr);
		exit(1);
	}
	return p;
}

int write_all(int fd, const void *p, size_t n)
{
	while (n) {
		ssize_t k = write(fd, p, n);

		if (k < 0 && errno == EINTR)
			continue;
		if (k <= 0)
			return -1;
		p = (const char *)p + k, n -= k;
	}
	return 0;
}

int mkdir_p(const char *path, mode_t mode)
{
	char buf[PATH_MAX];
	struct stat st;

	snprintf(buf, sizeof buf, "%s", path);
	for (char *p = buf + 1;; p++) {
		char c = *p;

		if (c && c != '/')
			continue;
		*p = 0;
		if (mkdir(buf, mode) && errno != EEXIST)
			return -1;
		*p = c;
		if (!c)
			break;
	}
	if (stat(buf, &st) || !S_ISDIR(st.st_mode))
		return errno = EEXIST, -1;
	return 0;
}

static int rm_one(const char *p, const struct stat *st, int flag, struct FTW *ftw)
{
	(void)st, (void)flag, (void)ftw;
	return remove(p);
}

/* Removes a tree without following symlinks or leaving the filesystem. */
int rm_rf(const char *path)
{
	return nftw(path, rm_one, 16, FTW_DEPTH | FTW_PHYS | FTW_MOUNT) && errno != ENOENT ? -1 : 0;
}

char *slurp_fd(int fd, size_t max, size_t *len)
{
	char *buf = xrealloc(NULL, 4097);
	size_t n = 0;
	ssize_t k;

	while ((k = read(fd, buf + n, 4096)) > 0) {
		n += k;
		if (n > max) {
			free(buf);
			return NULL;
		}
		buf = xrealloc(buf, n + 4097);
	}
	buf[n] = 0;
	if (len)
		*len = n;
	return buf;
}

/* Whole file as a string, NULL if it cannot be read (4 MiB at most). */
char *slurp(const char *path)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	char *buf;

	if (fd < 0)
		return NULL;
	buf = slurp_fd(fd, 4 << 20, NULL);
	close(fd);
	return buf;
}

/* ---- running other programs: fork and exec, never a shell ---- */

static long now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* Reads what is there, keeps at most cap bytes. Returns 1 at end of file. */
static int take(int fd, char **buf, size_t *n, int *cut, size_t cap)
{
	char tmp[4096];
	ssize_t k;

	while ((k = read(fd, tmp, sizeof tmp)) > 0) {
		size_t add = *n + k <= cap ? (size_t)k : cap - *n;

		*cut |= add < (size_t)k;
		*buf = xrealloc(*buf, *n + add + 1);
		memcpy(*buf + *n, tmp, add);
		(*buf)[ *n += add] = 0;
	}
	return k == 0;
}

int run(const struct run_opts *o, struct run_res *r)
{
	int in[2] = {-1, -1}, out[2], err[2], ep[2], status, e = 0;
	struct pollfd p[2];
	long deadline = now_ms() + o->timeout_s * 1000L;
	pid_t pid;

	memset(r, 0, sizeof *r);
	r->out = xrealloc(NULL, 1), r->err = xrealloc(NULL, 1);
	r->out[0] = r->err[0] = 0;
	if (pipe2(out, O_CLOEXEC) || pipe2(err, O_CLOEXEC) || pipe2(ep, O_CLOEXEC) ||
	    (o->in && pipe2(in, O_CLOEXEC)))
		return fail_errno("pipe");
	if ((pid = fork()) < 0)
		return fail_errno("fork");
	if (!pid) {
		setpgid(0, 0); /* so a timeout can kill the whole group */
		dup2(in[0] >= 0 ? in[0] : open("/dev/null", O_RDONLY), 0);
		dup2(out[1], 1);
		dup2(err[1], 2);
		if (!o->cwd || !chdir(o->cwd)) {
			for (char *const *v = o->env; v && *v; v++)
				putenv(*v);
			execvp(o->argv[0], o->argv);
		}
		e = errno;
		(void)!write(ep[1], &e, sizeof e); /* tells the parent why exec failed */
		_exit(127);
	}
	close(out[1]), close(err[1]), close(ep[1]);
	if (in[0] >= 0)
		close(in[0]);
	if (read(ep[0], &e, sizeof e) == sizeof e) {
		waitpid(pid, &status, 0);
		errno = e;
		return fail_errno(o->argv[0]);
	}
	close(ep[0]);
	p[0] = (struct pollfd){out[0], POLLIN, 0};
	p[1] = (struct pollfd){err[0], POLLIN, 0};
	fcntl(out[0], F_SETFL, O_NONBLOCK);
	fcntl(err[0], F_SETFL, O_NONBLOCK);
	if (o->in) { /* the caller keeps stdin small enough for the pipe */
		write_all(in[1], o->in, o->nin);
		close(in[1]);
	}
	for (;;) {
		if (now_ms() >= deadline) {
			r->timed_out = 1;
			kill(-pid, SIGKILL);
			waitpid(pid, &status, 0);
		}
		if (r->timed_out || waitpid(pid, &status, WNOHANG) == pid) {
			take(out[0], &r->out, &r->nout, &r->out_cut, o->cap);
			take(err[0], &r->err, &r->nerr, &r->err_cut, o->cap);
			break;
		}
		poll(p, 2, 20);
		if (p[0].fd >= 0 && take(out[0], &r->out, &r->nout, &r->out_cut, o->cap))
			p[0].fd = -1;
		if (p[1].fd >= 0 && take(err[0], &r->err, &r->nerr, &r->err_cut, o->cap))
			p[1].fd = -1;
	}
	close(out[0]), close(err[0]);
	r->code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
	r->sig = WIFSIGNALED(status) ? WTERMSIG(status) : 0;
	return 0;
}

int run_tool(char *const argv[], struct run_res *r)
{
	struct run_opts o = {.argv = argv, .timeout_s = 30, .cap = 256 << 10};

	return run(&o, r);
}

void run_free(struct run_res *r)
{
	free(r->out);
	free(r->err);
}

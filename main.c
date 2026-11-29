/* vibe-ops: config, socket server, client and the op table. */
#include "vibe_ops.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define DEFAULT_CONFIG "/etc/vibe-ops/config.json"
#define DEFAULT_SOCKET "/run/vibe-ops.sock"
#define MAX_REQUEST (4 << 20) /* bytes; put with base64 content must fit */
#define JSON_FLAGS JSON_C_TO_STRING_NOSLASHESCAPE

/* Adding an op: write op_xxx(J args, J *res) and add one line here. */
static const struct {
	const char *name;
	int (*fn)(J args, J *res);
} ops[] = {
    {"describe", op_describe},
    {"begin", op_begin},
    {"end", op_end},
    {"reset", op_reset},
    {"ls", op_ls},
    {"stat", op_stat},
    {"get", op_get},
    {"put", op_put},
    {"rm", op_rm},
    {"mkdir", op_mkdir},
    {"apply", op_apply},
    {"tree", op_tree},
    {"hash", op_hash},
    {"service_status", op_service_status},
    {"service_ctl", op_service_ctl},
    {"exec", op_exec},
    {"logs", op_logs},
};

static volatile sig_atomic_t stop;

static void die(const char *msg, const char *arg)
{
	fprintf(stderr, "vibe-ops: %s%s%s\n", msg, arg ? ": " : "", arg ? arg : "");
	exit(1);
}

/* ---- config ---- */

static const char *cfg_str(J c, const char *key, const char *def)
{
	const char *v = arg_str(c, key);

	return v ? v : def;
}

static int cfg_list(J c, const char *key, const char **out, int max)
{
	J a = arg_get(c, key, json_type_array);
	int n = a ? (int)json_object_array_length(a) : 0;

	for (int i = 0; i < n && i < max; i++)
		out[i] = json_object_get_string(json_object_array_get_idx(a, i));
	return n < max ? n : max;
}

static void load_config(const char *file)
{
	const char *dirs[MAX_LIST] = {"/etc", "/usr"}, *mgr;
	int nd = 2;
	J c = json_object_from_file(file ? file : DEFAULT_CONFIG), dm;
	char buf[PATH_MAX], rel[PATH_MAX];

	if (!c && file)
		die("cannot read config", file);
	if (!c)
		c = json_object_new_object(); /* no config file: all defaults */
	cfg.root = cfg_str(c, "root", "/");
	if (cfg.root[0] != '/')
		die("root must be an absolute path", cfg.root);
	cfg.state_dir = cfg_str(c, "state_dir", "/var/lib/vibe-ops");
	cfg.socket = cfg_str(c, "socket", DEFAULT_SOCKET);
	cfg.self_service = cfg_str(c, "self_service", "vibe-ops");
	cfg.log_file = cfg_str(c, "log_file", "/var/log/messages");
	cfg.sdk_file = cfg_str(c, "sdk_file", "/etc/vibe-ops/sdk.json");
	cfg.instructions_file = cfg_str(c, "instructions_file", "/etc/vibe-ops/AGENTS.md");
	cfg.overlay = arg_bool(c, "overlay", 1);
	dm = arg_get(c, "devmode", json_type_object);
	cfg.enabled = dm ? arg_bool(dm, "enabled", 1) : 1;
	cfg.nservices = cfg_list(c, "services", cfg.services, MAX_LIST);
	if (arg_get(c, "folders", json_type_array))
		nd = cfg_list(c, "folders", dirs, MAX_LIST);
	mgr = cfg_str(c, "manager", "auto");
	if (!strcmp(mgr, "auto")) {
		ssize_t n = readlink("/proc/1/exe", buf, sizeof buf - 1);

		buf[n > 0 ? n : 0] = 0;
		mgr = strstr(buf, "systemd") ? "systemd" : "initd";
	}
	cfg.manager = !strcmp(mgr, "systemd") ? M_SYSTEMD : M_INITD;
	for (int i = 0; i < nd; i++) {
		if (norm_rel(dirs[i] + (dirs[i][0] == '/'), rel) || !rel[0])
			die("bad devmode folder", dirs[i]);
		cfg.folders[cfg.nfolders++] = strdup(rel);
	}
	if (!realpath(cfg.root, cfg.realroot))
		die("cannot find root", cfg.root);
	cfg.root = strcmp(cfg.realroot, "/") ? cfg.realroot : "";
	if (mkdir_p(cfg.state_dir, 0700) || !realpath(cfg.state_dir, rel))
		die("cannot create the state dir", cfg.state_dir);
	cfg.state_dir = strdup(rel); /* mounts are listed by real path */
	/* the daemon's own files must never end up inside a folder it overlays */
	for (int i = 0; i < cfg.nfolders; i++) {
		snprintf(buf, sizeof buf, "%s/%s", cfg.root, cfg.folders[i]);
		if (path_under(rel, buf))
			die("the state dir is inside a devmode folder", cfg.state_dir);
	}
}

/* ---- server ---- */

static J reply_error(int code)
{
	J r = json_object_new_object(), e = json_object_new_object();

	json_object_object_add(e, "code", json_object_new_string(code_name(code)));
	json_object_object_add(e, "message", json_object_new_string(errmsg));
	if (err_index >= 0)
		json_object_object_add(e, "index", json_object_new_int(err_index));
	json_object_object_add(r, "error", e);
	return r;
}

static J dispatch(J req)
{
	const char *op = arg_str(req, "op");
	J args = arg_get(req, "args", json_type_object), res = NULL, r;
	int code = fail(E_INVALID_ARGUMENT, "unknown op %s", op ? op : "(none)");

	err_index = -1;
	for (size_t i = 0; op && i < sizeof ops / sizeof *ops; i++) {
		if (strcmp(op, ops[i].name))
			continue;
		args = args ? json_object_get(args) : json_object_new_object();
		code = ops[i].fn(args, &res);
		json_object_put(args);
	}
	if (code) {
		json_object_put(res);
		return reply_error(code);
	}
	r = json_object_new_object();
	json_object_object_add(r, "result", res);
	return r;
}

/* Reads one JSON object; the client need not close its side. */
static J read_request(int fd)
{
	struct json_tokener *tok = json_tokener_new();
	enum json_tokener_error je = json_tokener_continue;
	J req = NULL;
	char buf[4096];
	size_t total = 0;
	ssize_t n;

	while (je == json_tokener_continue && (n = read(fd, buf, sizeof buf)) > 0) {
		if ((total += n) > MAX_REQUEST)
			break;
		req = json_tokener_parse_ex(tok, buf, n);
		je = json_tokener_get_error(tok);
	}
	json_tokener_free(tok);
	if (je != json_tokener_success || !json_object_is_type(req, json_type_object)) {
		json_object_put(req);
		return NULL;
	}
	return req;
}

static void handle(int fd)
{
	struct timeval tv = {10, 0};
	J req, rep;
	const char *s;

	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	req = read_request(fd);
	rep =
	    req ? dispatch(req)
		: reply_error(fail(E_INVALID_ARGUMENT, "request is not one complete JSON object"));
	json_object_put(req);
	s = json_object_to_json_string_ext(rep, JSON_FLAGS);
	write_all(fd, s, strlen(s));
	json_object_put(rep);
}

static void on_signal(int sig)
{
	(void)sig;
	stop = 1;
}

static int serve(const char *config)
{
	struct sockaddr_un a = {.sun_family = AF_UNIX};
	struct sigaction sa = {.sa_handler = on_signal}; /* no SA_RESTART: accept must return */
	int s;

	load_config(config);
	if (strlen(cfg.socket) >= sizeof a.sun_path)
		die("socket path too long", cfg.socket);
	strcpy(a.sun_path, cfg.socket);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);
	/* files and folders made for the device get normal modes; the socket and state dir are set
	 * explicitly */
	umask(022);
	unlink(cfg.socket);
	s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof a) || chmod(cfg.socket, 0600) ||
	    listen(s, 8))
		die("cannot listen on the socket", strerror(errno));
	while (!stop) { /* one request at a time: simple, and ops never race */
		int c = accept4(s, NULL, NULL, SOCK_CLOEXEC);

		if (c < 0)
			continue;
		handle(c);
		close(c);
	}
	unlink(cfg.socket);
	return 0;
}

/* ---- client ---- */

static int call(const char *sock, const char *op, const char *json)
{
	struct sockaddr_un a = {.sun_family = AF_UNIX};
	char *req = NULL, *resp;
	J rep, v;
	int fd, rc = 1;

	if (strlen(sock) >= sizeof a.sun_path)
		die("socket path too long", sock);
	strcpy(a.sun_path, sock);
	if (asprintf(&req, "{\"op\":\"%s\",\"args\":%s}", op, json ? json : "{}") < 0)
		die("out of memory", NULL);
	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0 || connect(fd, (struct sockaddr *)&a, sizeof a))
		die("cannot connect (is vibe-ops serve running?)", sock);
	if (write_all(fd, req, strlen(req)))
		die("cannot send the request", strerror(errno));
	resp = slurp_fd(fd, MAX_REQUEST * 4, NULL);
	rep = resp ? json_tokener_parse(resp) : NULL;
	if (!rep)
		die("no valid answer from the daemon", NULL);
	if (json_object_object_get_ex(rep, "result", &v))
		rc = 0;
	else
		json_object_object_get_ex(rep, "error", &v);
	fprintf(rc ? stderr : stdout, "%s\n", json_object_to_json_string_ext(v, JSON_FLAGS));
	return rc;
}

int main(int argc, char **argv)
{
	const char *sock = DEFAULT_SOCKET;
	int i = 2;

	if (argc >= 2 && !strcmp(argv[1], "serve") &&
	    (argc == 2 || (argc == 4 && !strcmp(argv[2], "--config"))))
		return serve(argc == 4 ? argv[3] : NULL);
	if (argc >= 4 && !strcmp(argv[1], "call") && !strcmp(argv[2], "--socket"))
		sock = argv[3], i = 4;
	if (argc > i && !strcmp(argv[1], "call") && argc <= i + 2)
		return call(sock, argv[i], i + 1 < argc ? argv[i + 1] : NULL);
	fputs("usage: vibe-ops serve [--config FILE]\n"
	      "       vibe-ops call [--socket FILE] OP ['{json args}']\n",
	      stderr);
	return 2;
}

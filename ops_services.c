/* Services, for two managers: systemd, and init.d scripts (sysvinit and BusyBox). */
#include "vibe_ops.h"
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* init.d files that are not services */
static const char *const not_services[] = {"functions", "rc",	  "rcS",      "rcK",	"halt",
					   "reboot",	"single", "skeleton", "README", NULL};

static int systemd(void)
{
	return cfg.manager == M_SYSTEMD;
}

/* systemd wants "name.service"; init.d wants the script name as it is. */
static const char *unit_of(const char *name, char *buf)
{
	if (!systemd() || strchr(name, '.'))
		return name;
	snprintf(buf, 160, "%s.service", name);
	return buf;
}

static int same_service(const char *a, const char *b)
{
	char x[160], y[160];

	return !strcmp(unit_of(a, x), unit_of(b, y));
}

static int check_name(const char *name)
{
	size_t n = strlen(name);

	if (!n || n > 128 || name[0] == '-' || name[0] == '.' ||
	    strspn(name, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.@:-") !=
		n)
		return fail(E_INVALID_ARGUMENT, "%s is not a service name", name);
	for (int i = 0; i < cfg.nservices; i++)
		if (same_service(name, cfg.services[i]))
			return 0;
	return cfg.nservices ? fail(E_NOT_FOUND, "%s is not in the services allowlist", name) : 0;
}

static void script_path(const char *name, char *out)
{
	snprintf(out, PATH_MAX, "%s/etc/init.d/%s", cfg.root, name);
}

struct svc_info {
	const char *state; /* started, stopped, failed or unknown */
	char description[256], sub_state[64], since[64];
	long main_pid, n_restarts;
	int detail; /* systemd gave the fields below the state */
};

/* Reads one "Key=value" line of systemctl show. */
static int prop(const char *line, const char *key, char *out, size_t size)
{
	size_t n = strlen(key);

	if (strncmp(line, key, n) || line[n] != '=')
		return 0;
	snprintf(out, size, "%s", line + n + 1);
	return 1;
}

/* The state of a service, and on systemd a few more facts about it. */
static int svc_info_get(const char *name, struct svc_info *i)
{
	char buf[160], script[PATH_MAX], *line, *save = NULL, v[256];
	struct run_res r;
	int e = 0, loaded = 0;

	memset(i, 0, sizeof *i);
	i->state = "unknown";
	if (!systemd()) { /* a status exit code of 0 is running, 3 is stopped */
		char *argv[] = {script, "status", NULL};

		script_path(name, script);
		if (access(script, X_OK))
			return fail(E_NOT_FOUND, "no init script %s", script);
		if (!(e = run_tool(argv, &r)))
			i->state = r.code == 0 ? "started" : r.code == 3 ? "stopped" : "unknown";
		run_free(&r);
		return e;
	}
	char *argv[] = {"systemctl",
			"show",
			"-p",
			"LoadState",
			"-p",
			"ActiveState",
			"-p",
			"SubState",
			"-p",
			"Description",
			"-p",
			"MainPID",
			"-p",
			"NRestarts",
			"-p",
			"ExecMainStartTimestamp",
			(char *)unit_of(name, buf),
			NULL};

	if (!(e = run_tool(argv, &r))) {
		for (line = strtok_r(r.out, "\n", &save); line;
		     line = strtok_r(NULL, "\n", &save)) {
			if (prop(line, "LoadState", v, sizeof v))
				loaded = !strcmp(v, "loaded");
			if (prop(line, "ActiveState", v, sizeof v))
				i->state = !strcmp(v, "active")	    ? "started"
					   : !strcmp(v, "inactive") ? "stopped"
					   : !strcmp(v, "failed")   ? "failed"
								    : "unknown";
			prop(line, "SubState", i->sub_state, sizeof i->sub_state);
			prop(line, "Description", i->description, sizeof i->description);
			prop(line, "ExecMainStartTimestamp", i->since, sizeof i->since);
			if (prop(line, "MainPID", v, sizeof v))
				i->main_pid = atol(v);
			if (prop(line, "NRestarts", v, sizeof v))
				i->n_restarts = atol(v);
		}
		i->detail = 1;
		if (!loaded)
			e = fail(E_NOT_FOUND, "no service %s", name);
	}
	run_free(&r);
	return e;
}

static int svc_state(const char *name, const char **state)
{
	struct svc_info i;
	int e = svc_info_get(name, &i);

	*state = i.state;
	return e;
}

static J svc_obj(const char *name, const char *state)
{
	J o = json_object_new_object();

	json_object_object_add(o, "name", json_object_new_string(name));
	json_object_object_add(o, "state", json_object_new_string(state));
	return o;
}

/* service_status also shows what systemd knows; init.d has nothing more to say. */
static J svc_detail_obj(const char *name, const struct svc_info *i)
{
	J o = svc_obj(name, i->state);

	if (!i->detail)
		return o;
	json_object_object_add(o, "description", json_object_new_string(i->description));
	json_object_object_add(o, "sub_state", json_object_new_string(i->sub_state));
	json_object_object_add(o, "main_pid", json_object_new_int64(i->main_pid));
	json_object_object_add(o, "n_restarts", json_object_new_int64(i->n_restarts));
	if (*i->since)
		json_object_object_add(o, "since", json_object_new_string(i->since));
	return o;
}

/* systemd's ActiveState as a service state, as svc_info_get maps it */
static const char *active_state(const char *v)
{
	return !strcmp(v, "active")	? "started"
	       : !strcmp(v, "inactive") ? "stopped"
	       : !strcmp(v, "failed")	? "failed"
					: "unknown";
}

/* The names to list: the allowlist, else what the manager knows. With states, systemd's own
 * list also gives each state, so describe does not run systemctl once per service. */
static int svc_names(char **names, const char **states, int *total)
{
	int n = 0, all = 0;

	if (cfg.nservices) {
		for (; n < cfg.nservices; n++)
			names[n] = strdup(cfg.services[n]);
		all = n;
	} else if (systemd()) {
		char *argv[] = {"systemctl",   "list-units", "--type=service", "--all",
				"--no-legend", "--plain",    "--no-pager",     NULL};
		struct run_res r;
		char *line, *save = NULL;

		if (!run_tool(argv, &r))
			for (line = strtok_r(r.out, "\n", &save); line;
			     line = strtok_r(NULL, "\n", &save)) {
				char *name = strndup(line, strcspn(line, " \t"));
				char unit[256], load[64], active[64];

				if (strstr(name, "@.") ||
				    ++all > MAX_LIST) { /* a template, or past the cap */
					free(name);
					continue;
				}
				if (states)
					states[n] =
					    sscanf(line, "%255s %63s %63s", unit, load, active) == 3
						? active_state(active)
						: NULL;
				names[n++] = name;
			}
		run_free(&r);
	} else {
		char dir[PATH_MAX];
		struct dirent **list;
		int k;

		script_path("", dir);
		k = scandir(dir, &list, NULL, alphasort);
		for (int i = 0; i < k; i++) {
			const char *f = list[i]->d_name;
			size_t len = strlen(f);
			int skip = f[0] == '.' || (len > 3 && !strcmp(f + len - 3, ".sh"));
			char path[PATH_MAX];

			for (int j = 0; not_services[j]; j++)
				skip |= !strcmp(f, not_services[j]);
			script_path(f, path);
			if (!skip && !access(path, X_OK) && ++all <= MAX_LIST)
				names[n++] = strdup(f);
			free(list[i]);
		}
		if (k > 0)
			free(list);
	}
	if (total)
		*total = all;
	return n;
}

/* Up to 64 services, for describe. A service whose state cannot be read is left out. */
J svc_list(int *total)
{
	J a = json_object_new_array();
	char *names[MAX_LIST];
	const char *states[MAX_LIST] = {0};
	int n = svc_names(names, states, total);

	for (int i = 0; i < n; i++) {
		const char *state = states[i];

		if (state || !svc_state(names[i], &state))
			json_object_array_add(a, svc_obj(names[i], state));
		free(names[i]);
	}
	return a;
}

int svc_reload(void)
{
	char *argv[] = {"systemctl", "daemon-reload", NULL};
	struct run_res r;
	int e = 0;

	if (!systemd())
		return 0;
	if (!(e = run_tool(argv, &r)) && r.code)
		e = fail(E_FAILED, "systemctl daemon-reload failed: %s", r.err);
	run_free(&r);
	units_dirty = e != 0;
	return e;
}

int svc_do(const char *name, const char *action, J *res)
{
	char script[PATH_MAX], buf[160];
	struct run_res r;
	const char *state;
	int e;

	if (strcmp(action, "start") && strcmp(action, "stop") && strcmp(action, "restart"))
		return fail(E_INVALID_ARGUMENT, "action must be start, stop or restart");
	if ((e = check_name(name)))
		return e;
	if (strcmp(action, "start") && same_service(name, cfg.self_service))
		return fail(E_PERMISSION_DENIED, "%s is the service that answers this socket",
			    name);
	if ((e = svc_state(name, &state)))
		return e;
	if (units_dirty && (e = svc_reload()))
		return e;
	script_path(name, script);
	char *argv[] = {"systemctl", (char *)action, (char *)unit_of(name, buf), NULL};

	if (!systemd())
		argv[0] = script, argv[2] = NULL;
	if (!(e = run_tool(argv, &r)) && (r.code || r.timed_out))
		e = fail(E_FAILED, "%s %s failed: %.200s", name, action, *r.err ? r.err : r.out);
	run_free(&r);
	if (e || (e = svc_state(name, &state)))
		return e;
	*res = svc_obj(name, state);
	json_object_object_add(*res, "action", json_object_new_string(action));
	return 0;
}

/* Does the image itself, below the changes, define this service? */
static int in_lower(const char *name)
{
	char p[PATH_MAX];

	if (!systemd()) {
		snprintf(p, sizeof p, "%s/lower/etc/init.d/%s", cfg.state_dir, name);
		return access(p, F_OK) == 0;
	}
	for (int i = 0; unit_dirs[i]; i++) {
		snprintf(p, sizeof p, "%s/lower/%s/%s", cfg.state_dir, unit_dirs[i], name);
		if (access(p, F_OK) == 0)
			return 1;
	}
	return 0;
}

static int is_running(const char *name)
{
	const char *state;

	return !svc_state(name, &state) && !strcmp(state, "started");
}

static void add_name(char **list, int *n, const char *name)
{
	for (int i = 0; i < *n; i++)
		if (!strcmp(list[i], name))
			return;
	if (*n < MAX_LIST)
		list[(*n)++] = strdup(name);
}

/* Services whose unit file or script is in the changes: running new ones are stopped, running
 * changed ones are remembered for svc_after_discard. Call before the changes are removed. */
void svc_before_discard(struct svc_changes *c)
{
	char *names[MAX_LIST], dir[PATH_MAX];
	int n = 0;
	const char *const initd[] = {"etc/init.d", NULL};
	const char *const *dirs = systemd() ? unit_dirs : initd;

	memset(c, 0, sizeof *c);
	for (int i = 0; dirs[i]; i++) {
		struct dirent *e;
		DIR *d;

		snprintf(dir, sizeof dir, "%s/upper/%s", cfg.state_dir, dirs[i]);
		if (!(d = opendir(dir)))
			continue;
		while ((e = readdir(d))) {
			const char *f = e->d_name;
			size_t len = strlen(f);
			int skip = f[0] == '.';

			if (systemd())
				skip |= len < 8 || strcmp(f + len - 8, ".service");
			else
				skip |= len > 3 && !strcmp(f + len - 3, ".sh");
			for (int j = 0; !systemd() && not_services[j]; j++)
				skip |= !strcmp(f, not_services[j]);
			if (!skip)
				add_name(names, &n, f);
		}
		closedir(d);
	}
	for (int i = 0; i < n; i++) {
		J res;

		if (is_running(names[i])) {
			if (in_lower(names[i]))
				add_name(c->changed, &c->nchanged, names[i]);
			else if (!svc_do(names[i], "stop", &res)) {
				json_object_put(res);
				add_name(c->stopped, &c->nstopped, names[i]);
			}
		}
		free(names[i]);
	}
}

/* Restarts the changed services that were running, now on the unchanged version, and adds
 * what was stopped and restarted to res. */
void svc_after_discard(struct svc_changes *c, J res)
{
	J list;

	for (int i = 0; i < c->nchanged; i++) {
		J r;

		if (!svc_do(c->changed[i], "restart", &r)) {
			json_object_put(r);
			add_name(c->restarted, &c->nrestarted, c->changed[i]);
		}
		free(c->changed[i]);
	}
	for (int k = 0; k < 2; k++) {
		char **names = k ? c->restarted : c->stopped;
		int n = k ? c->nrestarted : c->nstopped;

		if (n) {
			list = json_object_new_array();
			for (int i = 0; i < n; i++)
				json_object_array_add(list, json_object_new_string(names[i]));
			json_object_object_add(res, k ? "restarted" : "stopped", list);
		}
		for (int i = 0; i < n; i++)
			free(names[i]);
	}
}

int op_service_status(J args, J *res)
{
	const char *one = arg_str(args, "service");
	char *names[MAX_LIST];
	J list = json_object_new_array();
	int n = 0, e = 0;

	if (one && !(e = check_name(one)))
		names[n++] = strdup(one);
	else if (!one)
		n = svc_names(names, NULL, NULL);
	for (int i = 0; i < n; i++) {
		struct svc_info info;
		int rc = svc_info_get(names[i], &info);

		if (!rc) /* in a list, a service whose state cannot be read is left out */
			json_object_array_add(list, svc_detail_obj(names[i], &info));
		else if (one)
			e = rc;
		free(names[i]);
	}
	if (e) {
		json_object_put(list);
		return e;
	}
	*res = json_object_new_object();
	json_object_object_add(*res, "services", list);
	return 0;
}

int op_service_ctl(J args, J *res)
{
	const char *name = arg_str(args, "service"), *action = arg_str(args, "action");
	int e;

	if (!name || !action)
		return fail(E_INVALID_ARGUMENT, "service and action are required");
	if ((e = need_session()))
		return e;
	return svc_do(name, action, res);
}

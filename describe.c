/* describe: what this device is, what devmode may touch, which services and SDK it has. */
#include "vibe_ops.h"
#include <fcntl.h>
#include <glob.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/utsname.h>
#include <unistd.h>

static void add(J o, const char *key, J v)
{
	json_object_object_add(o, key, v);
}

/* Copies KEY="value" lines of os-release into the object, under lower case names. */
static J os_release(void)
{
	static const char *const keys[] = {"ID", "VERSION_ID", "PRETTY_NAME", "BUILD_ID"};
	static const char *const names[] = {"id", "version_id", "pretty_name", "build_id"};
	J o = json_object_new_object();
	char path[PATH_MAX], *text, *line, *save = NULL;

	snprintf(path, sizeof path, "%s/etc/os-release", cfg.root);
	if (!(text = slurp(path)))
		return o;
	for (line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save))
		for (int i = 0; i < 4; i++) {
			size_t n = strlen(keys[i]);
			char *v = line + n + 1;

			if (strncmp(line, keys[i], n) || line[n] != '=')
				continue;
			if (*v == '"' || *v == '\'')
				v++, v[strcspn(v, "\"'")] = 0;
			add(o, names[i], json_object_new_string(v));
		}
	free(text);
	return o;
}

static const char *libc_guess(void)
{
	char pat[PATH_MAX];
	glob_t g;
	int musl;

	snprintf(pat, sizeof pat, "%s/lib/ld-musl-*", cfg.root);
	musl = !glob(pat, 0, NULL, &g);
	if (musl)
		globfree(&g);
	return musl ? "musl" : "glibc";
}

/* The SDK descriptor is passed through as the integrator wrote it. */
static J sdk(void)
{
	char path[PATH_MAX], *text;
	J v;

	snprintf(path, sizeof path, "%s%s", cfg.root, cfg.sdk_file);
	if (!(text = slurp(path)))
		return NULL;
	v = json_tokener_parse(text);
	free(text);
	return v;
}

#define INSTRUCTIONS_MAX (64 * 1024)

/* The coding-tool instructions file: its first 64 KiB, cut at a character boundary. */
static J instructions(int *truncated)
{
	char path[PATH_MAX], *buf;
	size_t n = 0;
	ssize_t k;
	int fd;
	J v;

	*truncated = 0;
	snprintf(path, sizeof path, "%s%s", cfg.root, cfg.instructions_file);
	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return NULL;
	buf = xrealloc(NULL, INSTRUCTIONS_MAX + 2);
	while (n < INSTRUCTIONS_MAX + 1 &&
	       (k = read(fd, buf + n, INSTRUCTIONS_MAX + 1 - n)) > 0)
		n += k;
	close(fd);
	if (n > INSTRUCTIONS_MAX) {
		n = INSTRUCTIONS_MAX;
		*truncated = 1;
		/* do not leave half of a multi-byte character at the end */
		while (n > 0 && ((unsigned char)buf[n] & 0xC0) == 0x80)
			n--;
	}
	v = json_object_new_string_len(buf, (int)n);
	free(buf);
	return v;
}

int op_describe(J args, J *res)
{
	J platform = os_release(), dm = json_object_new_object(), folders = json_object_new_array();
	J uts = json_object_new_object(), roots = json_object_new_array();
	struct utsname u;
	int total, cut;

	(void)args;
	uname(&u);
	add(uts, "sysname", json_object_new_string(u.sysname));
	add(uts, "release", json_object_new_string(u.release));
	add(uts, "version", json_object_new_string(u.version));
	add(platform, "uname", uts);
	add(platform, "arch", json_object_new_string(u.machine));
	add(platform, "libc", json_object_new_string(libc_guess()));
	add(platform, "init",
	    json_object_new_string(cfg.manager == M_SYSTEMD ? "systemd" : "initd"));
	for (int i = 0; i < cfg.nfolders; i++)
		json_object_array_add(folders, json_object_new_string(cfg.folders[i]));
	add(dm, "enabled", json_object_new_boolean(cfg.enabled));
	add(dm, "active", json_object_new_boolean(session_active()));
	add(dm, "saved", json_object_new_boolean(session_saved()));
	add(dm, "folders", folders);
	json_object_array_add(roots, json_object_new_string("/"));
	*res = json_object_new_object();
	add(*res, "platform", platform);
	add(*res, "devmode", dm);
	add(*res, "roots", roots);
	add(*res, "services", svc_list(&total));
	add(*res, "services_total", json_object_new_int(total));
	add(*res, "services_allowlist", json_object_new_boolean(cfg.nservices > 0));
	add(*res, "sdk", sdk());
	add(*res, "instructions", instructions(&cut));
	if (cut)
		add(*res, "instructions_truncated", json_object_new_boolean(1));
	return 0;
}

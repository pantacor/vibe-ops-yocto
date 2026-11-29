/* Sessions: begin, end and reset. A session is an overlay on each devmode folder. */
#include "vibe_ops.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

/*
 * For a folder f the layout under the state dir is:
 *   lower/f  the image's own f, bind mounted here before the overlay hides it
 *   upper/f  the changes
 *   work/f   overlayfs scratch space
 * A session is on while every folder has an overlay with our upper dir mounted on it; that
 * is read from /proc/self/mountinfo, so a reboot (nothing mounted) ends it and the changes
 * stay in upper/ ("saved") until begin resumes or clears them.
 * With "overlay": false (tests only) nothing is mounted: the file test-mounted in the
 * state dir stands for "mounted", and a test removes it to simulate a reboot.
 */

static void state_path(char *out, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

static void state_path(char *out, const char *fmt, ...)
{
	char tail[PATH_MAX];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(tail, sizeof tail, fmt, ap);
	va_end(ap);
	snprintf(out, PATH_MAX, "%s/%s", cfg.state_dir, tail);
}

/* Is an overlay with this upper dir mounted on dir? */
static int mounted_ours(const char *dir, const char *upper)
{
	FILE *f = fopen("/proc/self/mountinfo", "r");
	char *line = NULL, mp[PATH_MAX], want[PATH_MAX + 16], *opts, *p;
	size_t cap = 0;
	int found = 0;

	snprintf(want, sizeof want, "upperdir=%s", upper);
	while (f && !found && getline(&line, &cap, f) > 0) {
		if (sscanf(line, "%*s %*s %*s %*s %4095s", mp) != 1 || strcmp(mp, dir))
			continue;
		if (!(opts = strstr(line, " - overlay ")))
			continue;
		p = strstr(opts, want);
		found =
		    p && (p[strlen(want)] == ',' || p[strlen(want)] == '\n' || !p[strlen(want)]);
	}
	free(line);
	if (f)
		fclose(f);
	return found;
}

static void folder_paths(int i, char *dir, char *lower, char *upper, char *work);

int session_active(void)
{
	char p[PATH_MAX], dir[PATH_MAX], lower[PATH_MAX], upper[PATH_MAX], work[PATH_MAX];

	if (!cfg.overlay) {
		state_path(p, "test-mounted");
		return access(p, F_OK) == 0;
	}
	for (int i = 0; i < cfg.nfolders; i++) {
		folder_paths(i, dir, lower, upper, work);
		if (!mounted_ours(dir, upper))
			return 0;
	}
	return cfg.nfolders > 0;
}

/* Changes from an earlier session are kept but not mounted (after a reboot). */
int session_saved(void)
{
	char p[PATH_MAX];

	state_path(p, "upper");
	return !session_active() && access(p, F_OK) == 0;
}

/* end and reset use this one, so a session that was on when devmode was turned off can be left. */
static int need_active(void)
{
	return session_active() ? 0 : fail(E_NOT_IN_DEVMODE, "no session is on: call begin first");
}

int need_allowed(void)
{
	return cfg.enabled ? 0 : fail(E_NOT_ALLOWED, "devmode is turned off in the config");
}

int need_session(void)
{
	int e = need_allowed();

	return e ? e : need_active();
}

/* Is something mounted on path (of the given type, or any type if NULL)? */
static int mounted(const char *path, const char *type)
{
	FILE *f = fopen("/proc/self/mounts", "r");
	char *line = NULL, dir[PATH_MAX], fs[64];
	size_t cap = 0;
	int found = 0;

	while (f && !found && getline(&line, &cap, f) > 0)
		found = sscanf(line, "%*s %4095s %63s", dir, fs) == 2 && !strcmp(dir, path) &&
			(!type || !strcmp(fs, type));
	free(line);
	if (f)
		fclose(f);
	return found;
}

static void folder_paths(int i, char *dir, char *lower, char *upper, char *work)
{
	snprintf(dir, PATH_MAX, "%s/%s", cfg.root, cfg.folders[i]);
	state_path(lower, "lower/%s", cfg.folders[i]);
	state_path(upper, "upper/%s", cfg.folders[i]);
	state_path(work, "work/%s", cfg.folders[i]);
}

static int mount_all(void)
{
	char dir[PATH_MAX], lower[PATH_MAX], upper[PATH_MAX], work[PATH_MAX], opts[3 * PATH_MAX];

	for (int i = 0; i < cfg.nfolders; i++) {
		folder_paths(i, dir, lower, upper, work);
		struct stat st;

		if (mkdir_p(lower, 0755) || mkdir_p(upper, 0755) || mkdir_p(work, 0755))
			return fail_errno("cannot create the overlay folders");
		/* the merged folder takes the upper folder's mode and owner: keep the real one's */
		if (stat(dir, &st) == 0 && (chmod(upper, st.st_mode & 07777) ||
					    (getuid() == 0 && chown(upper, st.st_uid, st.st_gid))))
			return fail_errno("cannot set the upper folder's mode");
		if (!cfg.overlay || mounted_ours(dir, upper))
			continue;
		if (mount(dir, lower, NULL, MS_BIND | MS_REC, NULL))
			return fail_errno("bind mount");
		/* private, or the overlay mounted on dir next propagates into lower (systemd shares
		 * mounts) */
		if (mount(NULL, lower, NULL, MS_PRIVATE | MS_REC, NULL)) {
			int e = fail_errno("make the lower mount private");

			umount2(lower, MNT_DETACH);
			return e;
		}
		snprintf(opts, sizeof opts, "lowerdir=%s,upperdir=%s,workdir=%s", lower, upper,
			 work);
		if (mount("overlay", dir, "overlay", 0, opts)) {
			int e = fail_errno("overlay mount");

			umount2(lower, MNT_DETACH);
			return e;
		}
	}
	if (!cfg.overlay) {
		char p[PATH_MAX];
		int fd;

		state_path(p, "test-mounted");
		if ((fd = open(p, O_CREAT | O_WRONLY, 0600)) < 0 || close(fd))
			return fail_errno("cannot write the test marker");
	}
	return 0;
}

/* Lazy unmounts: a process with its cwd inside a folder must not block this. */
static int unmount_all(void)
{
	char dir[PATH_MAX], lower[PATH_MAX], upper[PATH_MAX], work[PATH_MAX];

	if (!cfg.overlay) {
		state_path(dir, "test-mounted");
		unlink(dir);
	}
	for (int i = cfg.nfolders - 1; cfg.overlay && i >= 0; i--) {
		folder_paths(i, dir, lower, upper, work);
		if (mounted(dir, "overlay") && umount2(dir, MNT_DETACH))
			return fail_errno("unmount");
		if (mounted(lower, NULL) && umount2(lower, MNT_DETACH))
			return fail_errno("unmount");
	}
	return 0;
}

/* Only after unmount_all: removing the layers while mounted would delete real files. */
static int clear_layers(void)
{
	char p[PATH_MAX];

	state_path(p, "upper");
	if (rm_rf(p))
		return fail_errno("cannot delete the changes");
	state_path(p, "work");
	if (rm_rf(p))
		return fail_errno("cannot delete the changes");
	return 0;
}

/* Did this session change a systemd unit directory? Deletions count. */
static int units_in_layers(void)
{
	for (int i = 0; unit_dirs[i]; i++) {
		char p[PATH_MAX];
		DIR *d;
		int n = 0;

		state_path(p, "upper/%s", unit_dirs[i]);
		if ((d = opendir(p))) {
			while (readdir(d))
				n++;
			closedir(d);
		}
		if (n > 2)
			return 1;
	}
	return 0;
}

static J state_obj(int active)
{
	J r = json_object_new_object();

	json_object_object_add(r, "active", json_object_new_boolean(active));
	return r;
}

/* With resume the changes kept from an earlier session are mounted again, else they go. */
int op_begin(J args, J *res)
{
	int e, resume = arg_bool(args, "resume", 0);

	if (!session_active()) {
		if ((e = need_allowed()))
			return e;
		resume = resume && session_saved();
		unmount_all(); /* a half-finished earlier try */
		if ((!resume && (e = clear_layers())) || (e = mount_all())) {
			unmount_all();
			return e;
		}
	}
	*res = state_obj(1);
	return 0;
}

/* Reloads systemd after unit files went away with the layers. */
static void reload_after(int units, J res)
{
	if (units && svc_reload())
		json_object_object_add(res, "warning", json_object_new_string(errmsg));
}

/* Without the changes, services they added are gone and changed ones are back as they were. */
static void settle_services(int units, struct svc_changes *c, J res)
{
	reload_after(units, res);
	svc_after_discard(c, res);
}

int op_end(J args, J *res)
{
	const char *mode = arg_str(args, "mode");
	struct svc_changes sc;
	int e, units;

	if (!mode || (strcmp(mode, "discard") && strcmp(mode, "keep")))
		return fail(E_INVALID_ARGUMENT, "mode must be \"discard\" or \"keep\"");
	if ((e = need_active()))
		return e;
	if (!strcmp(mode, "keep")) { /* the changes stay live and the session stays on */
		*res = state_obj(1);
		return 0;
	}
	units = units_in_layers();
	svc_before_discard(&sc);
	if ((e = unmount_all()) || (e = clear_layers()))
		return e;
	*res = state_obj(0);
	settle_services(units, &sc, *res);
	return 0;
}

int op_reset(J args, J *res)
{
	struct svc_changes sc;
	int e, units;

	(void)args;
	if ((e = need_active()))
		return e;
	units = units_in_layers();
	svc_before_discard(&sc);
	if ((e = unmount_all()) || (e = clear_layers()) || (e = mount_all()))
		return e;
	*res = state_obj(1);
	settle_services(units, &sc, *res);
	return 0;
}

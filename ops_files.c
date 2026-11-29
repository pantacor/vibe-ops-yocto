/* File ops: ls, stat, get, put, rm, mkdir, and apply, which runs a list of them. */
#include "vibe_ops.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define GET_MAX (1 << 20) /* bytes returned by one get */
#define TAR_ENTRIES 20000

static void add(J o, const char *key, J v)
{
	json_object_object_add(o, key, v);
}

/* "changed" when the session's layer holds the entry, else "image". */
static const char *origin(const char *rel, int active)
{
	char p[PATH_MAX];
	struct stat st;

	snprintf(p, sizeof p, "%s/upper/%s", cfg.state_dir, rel);
	return active && in_folder(rel, 1) && !lstat(p, &st) ? "changed" : "image";
}

static J stat_obj(const char *name, const char *rel, const char *real, const struct stat *st,
		  int active)
{
	J o = json_object_new_object();
	char mode[16], target[PATH_MAX];
	ssize_t n;

	snprintf(mode, sizeof mode, "0%o", st->st_mode & 07777);
	add(o, "name", json_object_new_string(name));
	add(o, "type",
	    json_object_new_string(S_ISREG(st->st_mode)	  ? "file"
				   : S_ISDIR(st->st_mode) ? "dir"
				   : S_ISLNK(st->st_mode) ? "symlink"
							  : "other"));
	add(o, "size", json_object_new_int64(st->st_size));
	add(o, "mode", json_object_new_string(mode));
	add(o, "mtime", json_object_new_int64(st->st_mtime));
	add(o, "uid", json_object_new_int64(st->st_uid));
	add(o, "gid", json_object_new_int64(st->st_gid));
	add(o, "origin", json_object_new_string(origin(rel, active)));
	if (S_ISLNK(st->st_mode) && (n = readlink(real, target, sizeof target - 1)) > 0)
		add(o, "target", json_object_new_string_len(target, n));
	return o;
}

static int path_arg(J args, int follow, int write, char *rel, char *real)
{
	const char *path = arg_str(args, "path");

	return path ? resolve(path, follow, write, rel, real)
		    : fail(E_INVALID_ARGUMENT, "path is required");
}

/* The answer of rm and mkdir: just the cleaned path. */
static J path_result(const char *rel)
{
	J o = json_object_new_object();

	add(o, "path", json_object_new_string(rel));
	return o;
}

/* A change to rel: remembers that a unit file changed so systemd is reloaded. */
static void changed(const char *rel)
{
	units_dirty |= is_unit_path(rel);
}

int op_ls(J args, J *res)
{
	char rel[PATH_MAX], real[PATH_MAX], child[PATH_MAX], crel[PATH_MAX];
	struct dirent **list;
	J entries;
	int n, e, active = session_active(); /* once, not for every entry */

	if ((e = path_arg(args, 1, 0, rel, real)))
		return e;
	if ((n = scandir(real, &list, NULL, alphasort)) < 0)
		return fail_errno(rel);
	entries = json_object_new_array();
	for (int i = 0; i < n; i++) {
		struct stat st;
		const char *name = list[i]->d_name;

		snprintf(crel, sizeof crel, "%s%s%s", rel, *rel ? "/" : "", name);
		snprintf(child, sizeof child, "%s/%s", real, name);
		if (strcmp(name, ".") && strcmp(name, "..") && visible(crel) && !lstat(child, &st))
			json_object_array_add(entries, stat_obj(name, crel, child, &st, active));
		free(list[i]);
	}
	free(list);
	*res = json_object_new_object();
	add(*res, "path", json_object_new_string(rel));
	add(*res, "entries", entries);
	return 0;
}

int op_stat(J args, J *res)
{
	char rel[PATH_MAX], real[PATH_MAX];
	struct stat st;
	int e;

	if ((e = path_arg(args, 0, 0, rel, real)))
		return e;
	if (lstat(real, &st))
		return fail_errno(rel);
	*res = stat_obj(rel, rel, real, &st, session_active());
	return 0;
}

int op_get(J args, J *res)
{
	char rel[PATH_MAX], real[PATH_MAX];
	long off = arg_long(args, "offset", 0), max = arg_long(args, "max", GET_MAX);
	unsigned char *buf;
	struct stat st;
	ssize_t n;
	int fd, e;

	if ((e = path_arg(args, 1, 0, rel, real)))
		return e;
	if (off < 0 || max < 0)
		return fail(E_INVALID_ARGUMENT, "offset and max must not be negative");
	if ((fd = open(real, O_RDONLY | O_CLOEXEC)) < 0)
		return fail_errno(rel);
	if (fstat(fd, &st) || !S_ISREG(st.st_mode)) {
		close(fd);
		return fail(E_INVALID_PATH, "%s is not a regular file", rel);
	}
	buf = xrealloc(NULL, GET_MAX + 1);
	n = pread(fd, buf, max < GET_MAX ? max : GET_MAX, off);
	close(fd);
	if (n < 0) {
		free(buf);
		return fail_errno(rel);
	}
	*res = json_object_new_object();
	add(*res, "path", json_object_new_string(rel));
	add(*res, "size", json_object_new_int64(st.st_size));
	add(*res, "offset", json_object_new_int64(off));
	add(*res, "length", json_object_new_int64(n));
	add(*res, "eof", json_object_new_boolean(off + n >= st.st_size));
	if (utf8_ok(buf, n)) {
		add(*res, "text", json_object_new_string_len((char *)buf, n));
	} else {
		char *b = b64_encode(buf, n);

		add(*res, "base64", json_object_new_string(b));
		free(b);
	}
	free(buf);
	return 0;
}

/* Copies the content of the source file into fd. */
static int copy_file(const char *from, int fd)
{
	char buf[65536];
	int src = open(from, O_RDONLY | O_CLOEXEC);
	ssize_t n;

	if (src < 0)
		return -1;
	while ((n = read(src, buf, sizeof buf)) > 0)
		if (write_all(fd, buf, n))
			break;
	close(src);
	return n == 0 ? 0 : -1;
}

/* Reads an octal mode like "0644" from args, if given. */
static int mode_arg(J args, mode_t *m)
{
	const char *mode = arg_str(args, "mode");
	char *end;

	if (!mode)
		return 0;
	*m = strtol(mode, &end, 8) & 07777;
	return !*mode || *end ? fail(E_INVALID_ARGUMENT, "mode must be octal, like \"0644\"") : 0;
}

/* Gives path the owner in uid and gid, when the caller sent them; a link itself, not its target. */
static int owner_arg(J args, const char *real, const char *rel)
{
	long uid = arg_long(args, "uid", -1), gid = arg_long(args, "gid", -1);

	return (uid >= 0 || gid >= 0) && lchown(real, uid, gid) ? fail_errno(rel) : 0;
}

/* Writes a temp file next to the target and renames it over, so readers never see half a file. */
int op_put(J args, J *res)
{
	char rel[PATH_MAX], real[PATH_MAX], tmp[PATH_MAX], dir[PATH_MAX];
	const char *text = arg_str(args, "text"), *b64 = arg_str(args, "base64");
	const char *file = arg_str(args, "file");
	unsigned char *data = NULL;
	size_t len = 0;
	struct stat st;
	mode_t m = 0644;
	int fd, e, old;

	if ((e = need_session()) || (e = path_arg(args, 0, 1, rel, real)))
		return e;
	if (!!text + !!b64 + !!file != 1)
		return fail(E_INVALID_ARGUMENT, "give exactly one of text, base64 and file");
	if ((old = !lstat(real, &st) && S_ISREG(st.st_mode)))
		m = st.st_mode & 07777;
	if ((e = mode_arg(args, &m)))
		return e;
	if (b64 && b64_decode(b64, &data, &len))
		return fail(E_INVALID_ARGUMENT, "base64 is not valid");
	if (text)
		len = strlen(text);
	snprintf(dir, sizeof dir, "%s", real);
	*strrchr(dir, '/') = 0;
	snprintf(tmp, sizeof tmp, "%s/.devmode-XXXXXX", dir);
	if (mkdir_p(dir[0] ? dir : "/", 0755) || (fd = mkstemp(tmp)) < 0) {
		free(data);
		return fail_errno(rel);
	}
	if (file ? copy_file(file, fd) : write_all(fd, text ? (const void *)text : data, len)) {
		e = fail_errno(file ? file : rel);
	} else if (fchmod(fd, m) || fsync(fd) || close(fd) || rename(tmp, real)) {
		e = fail_errno(rel);
	}
	if (old && !e)
		(void)!chown(real, st.st_uid, st.st_gid);
	if (!e)
		e = owner_arg(args, real, rel);
	if (e)
		unlink(tmp), close(fd);
	free(data);
	if (e)
		return e;
	changed(rel);
	stat(real, &st);
	*res = path_result(rel);
	add(*res, "size", json_object_new_int64(st.st_size));
	return 0;
}

int op_rm(J args, J *res)
{
	char rel[PATH_MAX], real[PATH_MAX];
	struct stat st;
	int e;

	if ((e = need_session()) || (e = path_arg(args, 0, 1, rel, real)))
		return e;
	if (!in_folder(rel, 1))
		return fail(E_PERMISSION_DENIED, "%s is a devmode folder itself", rel);
	if (lstat(real, &st) && errno == ENOENT && arg_bool(args, "missing_ok", 0)) {
		*res = path_result(rel);
		return 0;
	}
	if (lstat(real, &st))
		return fail_errno(rel);
	if (!S_ISDIR(st.st_mode))
		e = unlink(real);
	else
		e = arg_bool(args, "recursive", 0) ? rm_rf(real) : rmdir(real);
	if (e)
		return fail_errno(rel);
	changed(rel);
	*res = path_result(rel);
	return 0;
}

int op_mkdir(J args, J *res)
{
	char rel[PATH_MAX], real[PATH_MAX];
	mode_t m = 0755;
	int e;

	if ((e = need_session()) || (e = path_arg(args, 0, 1, rel, real)) ||
	    (e = mode_arg(args, &m)))
		return e;
	if (arg_bool(args, "parents", 0) ? mkdir_p(real, 0755) : mkdir(real, 0755))
		return fail_errno(rel);
	if (arg_str(args, "mode") && chmod(real, m)) /* chmod: the umask must not change it */
		return fail_errno(rel);
	if ((e = owner_arg(args, real, rel)))
		return e;
	changed(rel);
	*res = path_result(rel);
	return 0;
}

/* ---- mv, chmod, symlink ---- */

int op_mv(J args, J *res)
{
	const char *from = arg_str(args, "from"), *to = arg_str(args, "to");
	char frel[PATH_MAX], freal[PATH_MAX], trel[PATH_MAX], treal[PATH_MAX];
	int e;

	if (!from || !to)
		return fail(E_INVALID_ARGUMENT, "from and to are required");
	if ((e = need_session()) || (e = resolve(from, 0, 1, frel, freal)) ||
	    (e = resolve(to, 0, 1, trel, treal)))
		return e;
	if (!in_folder(frel, 1) || !in_folder(trel, 1))
		return fail(E_PERMISSION_DENIED, "a devmode folder itself cannot be moved");
	if (rename(freal, treal)) /* across two folders this fails (EXDEV) */
		return fail_errno(frel);
	changed(frel);
	changed(trel);
	*res = path_result(trel);
	add(*res, "from", json_object_new_string(frel));
	return 0;
}

int op_chmod(J args, J *res)
{
	char rel[PATH_MAX], real[PATH_MAX];
	mode_t m;
	int e;

	if (!arg_str(args, "mode"))
		return fail(E_INVALID_ARGUMENT, "mode is required");
	if ((e = need_session()) || (e = path_arg(args, 1, 1, rel, real)) ||
	    (e = mode_arg(args, &m)))
		return e;
	if (chmod(real, m))
		return fail_errno(rel);
	*res = path_result(rel);
	return 0;
}

/* The target is stored as given, absolute or relative, and never looked at. */
int op_symlink(J args, J *res)
{
	const char *target = arg_str(args, "target");
	char rel[PATH_MAX], real[PATH_MAX];
	int e;

	if (!target || !*target)
		return fail(E_INVALID_ARGUMENT, "target is required");
	if ((e = need_session()) || (e = path_arg(args, 0, 1, rel, real)))
		return e;
	if (symlink(target, real) || (e = owner_arg(args, real, rel)))
		return e ? e : fail_errno(rel);
	changed(rel);
	*res = path_result(rel);
	return 0;
}

/* ---- hash ---- */

/* The SHA-256 of a file, from the device's sha256sum (BusyBox and coreutils both have it). */
int op_hash(J args, J *res)
{
	char rel[PATH_MAX], real[PATH_MAX];
	struct run_res r;
	struct stat st;
	int e;

	if ((e = path_arg(args, 1, 0, rel, real)))
		return e;
	if (stat(real, &st))
		return fail_errno(rel);
	if (!S_ISREG(st.st_mode))
		return fail(E_INVALID_PATH, "%s is not a regular file", rel);
	char *argv[] = {"sha256sum", real, NULL};
	struct run_opts o = {.argv = argv, .timeout_s = 120, .cap = 4096};

	if ((e = run(&o, &r)) == E_NOT_FOUND)
		return fail(e, "hash needs sha256sum, which is not on this device");
	if (!e && (r.code || strspn(r.out, "0123456789abcdef") != 64))
		e = fail(E_FAILED, "sha256sum failed: %.200s", r.err);
	if (!e) {
		*res = path_result(rel);
		add(*res, "sha256", json_object_new_string_len(r.out, 64));
		add(*res, "size", json_object_new_int64(st.st_size));
	}
	run_free(&r);
	return e;
}

/* ---- tree ---- */

/* Counts the lines of text. */
static int count_lines(const char *s)
{
	int n = 0;

	for (; *s; s++)
		n += *s == '\n';
	return n;
}

/* Writes a plain tar of a folder to the caller's file. The caller makes and removes that file. */
int op_tree(J args, J *res)
{
	const char *file = arg_str(args, "file");
	char rel[PATH_MAX], real[PATH_MAX];
	struct run_res r;
	struct stat st;
	int e;

	if (!file || !*file)
		return fail(E_INVALID_ARGUMENT, "file is required");
	if ((e = path_arg(args, 1, 0, rel, real)))
		return e;
	if (lstat(real, &st))
		return fail_errno(rel);
	if (!in_folder(rel, 0)) /* the root and the folders above would be the whole device */
		return fail(E_INVALID_PATH, "%s is not inside a devmode folder", rel);
	char *argv[] = {
	    "tar", "-cvf",	 (char *)file,
	    "-C",  cfg.realroot, real + (strcmp(cfg.realroot, "/") ? strlen(cfg.realroot) : 0) + 1,
	    NULL};
	struct run_opts o = {.argv = argv, .timeout_s = 300, .cap = 16 << 20};

	if ((e = run(&o, &r)))
		return e;
	if (stat(file, &st) ||
	    !st.st_size) /* tar exits 2 for files it could not read, still writes */
		e = fail(E_FAILED, "tar failed: %.200s", r.err);
	else {
		*res = json_object_new_object();
		add(*res, "size", json_object_new_int64(st.st_size));
		add(*res, "entries", json_object_new_int(count_lines(r.out)));
		add(*res, "skipped", json_object_new_int(count_lines(r.err) - (r.code != 0)));
	}
	run_free(&r);
	return e;
}

/* ---- untar ---- */

static const char *keep_tmp, *keep_dest;

/* nftw callback: a folder that already exists at the destination keeps its own mode and owner */
static int keep_dir(const char *p, const struct stat *sb, int type, struct FTW *f)
{
	char there[PATH_MAX];
	struct stat st;

	(void)sb;
	if (type != FTW_D || f->level == 0)
		return 0;
	snprintf(there, sizeof there, "%s%s", keep_dest, p + strlen(keep_tmp));
	if (stat(there, &st) == 0 && S_ISDIR(st.st_mode)) {
		chmod(p, st.st_mode & 07777);
		if (getuid() == 0 && lchown(p, st.st_uid, st.st_gid))
			return 0;
	}
	return 0;
}

/* Runs tar on a list of the archive: -t names, or -tv for the entry types. */
static int tar_list(const char *file, const char *flags, struct run_res *r)
{
	char *argv[] = {"tar", (char *)flags, "-f", (char *)file, NULL};
	struct run_opts o = {.argv = argv, .timeout_s = 60, .cap = 8 << 20};
	int e = run(&o, r);

	if (!e && (r->code || r->out_cut))
		e = fail(E_FAILED, "tar cannot list %s: %.200s", file, r->err);
	return e;
}

/*
 * Every entry of the archive must land inside a devmode folder (directories may also be the
 * folders above them), and there must be no device nodes, FIFOs or hard links.
 */
static int tar_check(const char *file, const char *dest, int strip, int *count)
{
	struct run_res names = {0}, types = {0};
	char *n, *t, *ns, *ts, rel[PATH_MAX], full[PATH_MAX];
	int e;

	*count = 0;
	if ((e = tar_list(file, "-t", &names)) || (e = tar_list(file, "-tv", &types)))
		goto done;
	n = strtok_r(names.out, "\n", &ns);
	t = strtok_r(types.out, "\n", &ts);
	for (; !e && n && t; n = strtok_r(NULL, "\n", &ns), t = strtok_r(NULL, "\n", &ts)) {
		const char *kept = n;

		for (int i = 0; i < strip && kept;
		     i++) { /* tar counts a leading "./" as a part too */
			kept += strspn(kept, "/");
			kept = strchr(kept, '/') ? strchr(kept, '/') + 1 : NULL;
		}
		snprintf(full, sizeof full, "%s/%s", dest, kept ? kept : "");
		if (strchr(n, '\\') || strchr("cbph", t[0]) || (strip && norm_rel(n, rel)))
			e = fail(E_INVALID_PATH,
				 "entry %s is a device, FIFO, link or has an odd name", n);
		else if (!kept || !*kept) /* cut away completely: tar skips it */
			;
		else if (!(e = norm_rel(full[0] == '/' ? full + 1 : full, rel))) {
			if (!(t[0] == 'd' ? visible(rel) : in_folder(rel, 1)))
				e = fail(E_PERMISSION_DENIED,
					 "entry %s lands outside the devmode folders", n);
			changed(rel);
		}
		if (++*count > TAR_ENTRIES)
			e = fail(E_INVALID_ARGUMENT, "more than %d entries", TAR_ENTRIES);
	}
	if (!e && (n || t))
		e = fail(E_INVALID_ARGUMENT, "cannot read the archive listing");
done:
	run_free(&names);
	run_free(&types);
	return e;
}

/* Unpacks into a temp dir first, so nothing changes if a check or tar fails. */
static int op_untar(J args, J *res)
{
	const char *file = arg_str(args, "file"), *dest = arg_str(args, "dest");
	char rel[PATH_MAX], real[PATH_MAX], tmp[PATH_MAX];
	struct run_res r;
	struct dirent *d;
	DIR *dir = NULL;
	long strip = arg_long(args, "strip", 0);
	char strip_arg[32];
	int e, count;

	if (!file)
		return fail(E_INVALID_ARGUMENT, "file is required");
	if ((e = need_session()))
		return e;
	if (!dest || !*dest) /* the root: every entry is checked on its own */
		rel[0] = 0, snprintf(real, sizeof real, "%s/", cfg.root);
	else if ((e = resolve(dest, 1, 1, rel, real)))
		return e;
	if (access(file, R_OK))
		return fail_errno(file);
	if (strip < 0 || strip > 8)
		return fail(E_INVALID_ARGUMENT, "strip is 0 to 8");
	if ((e = tar_check(file, rel, strip, &count)))
		return e;
	snprintf(tmp, sizeof tmp, "%s/untar-XXXXXX", cfg.state_dir);
	if (!mkdtemp(tmp))
		return fail_errno("cannot make a temp dir");
	snprintf(strip_arg, sizeof strip_arg, "--strip-components=%ld", strip);
	char *argv[] = {"tar", "-x", "--no-same-owner", strip_arg, "-f", (char *)file, "-C",
			tmp,   NULL};
	struct run_opts o = {.argv = argv, .timeout_s = 120, .cap = 4096};

	if (!(e = run(&o, &r)) && r.code)
		e = fail(E_FAILED, "tar failed: %.200s", r.err);
	run_free(&r);
	if (!e && mkdir_p(real, 0755))
		e = fail_errno(rel);
	if (!e) {
		keep_tmp = tmp, keep_dest = real;
		nftw(tmp, keep_dir, 16, FTW_PHYS);
	}
	if (!e && !(dir = opendir(tmp)))
		e = fail_errno("cannot read the temp dir");
	while (!e && (d = readdir(dir))) { /* cp -a keeps modes, times and links */
		char from[PATH_MAX];

		if (!strcmp(d->d_name, ".") || !strcmp(d->d_name, ".."))
			continue;
		snprintf(from, sizeof from, "%s/%s", tmp, d->d_name);
		char *cp[] = {"cp", "-a", from, real, NULL};

		if (!(e = run_tool(cp, &r)) && r.code)
			e = fail(E_FAILED, "cp failed: %.200s", r.err);
		run_free(&r);
	}
	if (dir)
		closedir(dir);
	rm_rf(tmp);
	if (e)
		return e;
	*res = json_object_new_object();
	add(*res, "dest", json_object_new_string(rel));
	add(*res, "entries", json_object_new_int(count));
	return 0;
}

/* ---- apply ---- */

static const struct {
	const char *name;
	int (*fn)(J, J *);
} file_ops[] = {
    {"ls", op_ls},	 {"stat", op_stat},	  {"get", op_get},     {"put", op_put},
    {"rm", op_rm},	 {"mkdir", op_mkdir},	  {"untar", op_untar}, {"mv", op_mv},
    {"chmod", op_chmod}, {"symlink", op_symlink},
};

/* Runs the ops in order and stops at the first failure; earlier ops stay applied. */
int op_apply(J args, J *res)
{
	J ops = arg_get(args, "ops", json_type_array),
	  restart = arg_get(args, "restart", json_type_array);
	J results = json_object_new_array(), restarted = json_object_new_array();
	size_t n = ops ? json_object_array_length(ops) : 0;
	int e = ops ? need_session() : fail(E_INVALID_ARGUMENT, "ops must be an array");

	for (size_t i = 0; !e && i < n; i++) {
		J op = json_object_array_get_idx(ops, i), r = NULL;
		const char *name = arg_str(op, "op");

		e = fail(E_INVALID_ARGUMENT, "op %zu has no known op name", i);
		for (size_t k = 0; name && k < sizeof file_ops / sizeof *file_ops; k++)
			if (!strcmp(name, file_ops[k].name))
				e = file_ops[k].fn(op, &r);
		if (e)
			err_index = i;
		else
			json_object_array_add(results, r);
	}
	if (!e && units_dirty)
		e = svc_reload();
	for (size_t i = 0; !e && restart && i < json_object_array_length(restart); i++) {
		J r = NULL;
		const char *name = json_object_get_string(json_object_array_get_idx(restart, i));

		if ((e = svc_do(name, "restart", &r))) {
			char why[sizeof errmsg];

			snprintf(why, sizeof why, "%s", errmsg);
			fail(e, "the ops were applied, but restarting %s failed: %s", name, why);
		} else
			json_object_array_add(restarted, r);
	}
	if (e) {
		json_object_put(results);
		json_object_put(restarted);
		return e;
	}
	*res = json_object_new_object();
	add(*res, "results", results);
	add(*res, "restarted", restarted);
	return 0;
}

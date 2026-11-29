/* vibe-ops: declarations shared by all files. */
#define _GNU_SOURCE
#include <json.h>
#include <limits.h>
#include <stddef.h>

typedef json_object *J;

/* Every op returns 0 or one of these; fail() stores the message. */
enum code {
	E_OK,
	E_INVALID_ARGUMENT,
	E_INVALID_PATH,
	E_NOT_FOUND,
	E_NOT_IN_DEVMODE,
	E_PERMISSION_DENIED,
	E_NO_SPACE,
	E_FAILED,
	E_INTERNAL,
	E_NOT_ALLOWED,
};

#define MAX_LIST 64
enum manager { M_SYSTEMD, M_INITD };

struct config {
	const char *root; /* device root without trailing slash: "" is "/" */
	char realroot[PATH_MAX];
	char *folders[MAX_LIST]; /* devmode folders, relative to root, no slashes at the ends */
	int nfolders;
	const char *state_dir, *socket, *self_service, *log_file, *sdk_file,
	    *instructions_file;
	const char *services[MAX_LIST]; /* allowlist, empty means every service */
	int nservices;
	enum manager manager;
	int enabled; /* devmode.enabled: 0 refuses begin and every write */
	int overlay; /* 0 only in tests: no mounts, begin/end just flip the state */
};

extern struct config cfg;
extern char errmsg[512];
extern int err_index;	/* index of the failed op inside apply, else -1 */
extern int units_dirty; /* a systemd unit file changed since the last daemon-reload */

/* util.c */
int fail(int code, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
int fail_errno(const char *what);
const char *code_name(int code);
J arg_get(J args, const char *key, enum json_type type);
const char *arg_str(J args, const char *key);
long arg_long(J args, const char *key, long def);
int arg_bool(J args, const char *key, int def);
int norm_rel(const char *in, char *out);
int visible(const char *rel);
int in_folder(const char *rel, int strict);
int resolve(const char *in, int follow, int write, char *rel, char *real);
int is_unit_path(const char *rel);
extern const char *const unit_dirs[];
char *b64_encode(const unsigned char *p, size_t n);
int b64_decode(const char *s, unsigned char **out, size_t *n);
int utf8_ok(const unsigned char *s, size_t n);
void utf8_clean(char *s, size_t n);
int path_under(const char *path, const char *prefix);
int write_all(int fd, const void *p, size_t n);
int mkdir_p(const char *path, mode_t mode);
int rm_rf(const char *path);
char *slurp_fd(int fd, size_t max, size_t *len);
char *slurp(const char *path);
void *xrealloc(void *p, size_t n);

struct run_opts {
	char *const *argv;
	const char *cwd;
	char *const *env; /* "K=V" strings added to the environment, NULL terminated */
	const char *in;	  /* stdin bytes, nin of them; may hold NULs */
	size_t nin;
	int timeout_s;
	size_t cap; /* bytes kept from each of stdout and stderr */
};
struct run_res {
	char *out, *err; /* always NUL terminated */
	size_t nout, nerr;
	int out_cut, err_cut, timed_out;
	int code; /* exit code, -1 when killed by a signal */
	int sig;
};
int run(const struct run_opts *o, struct run_res *r);
int run_tool(char *const argv[], struct run_res *r); /* 30 s, 256 KiB */
void run_free(struct run_res *r);

/* ops_session.c */
int session_active(void);
int need_session(void);
int need_allowed(void);
int session_saved(void);
int op_begin(J args, J *res);
int op_end(J args, J *res);
int op_reset(J args, J *res);

/* ops_files.c */
int op_ls(J args, J *res);
int op_stat(J args, J *res);
int op_get(J args, J *res);
int op_put(J args, J *res);
int op_rm(J args, J *res);
int op_mkdir(J args, J *res);
int op_apply(J args, J *res);
int op_tree(J args, J *res);
int op_hash(J args, J *res);

/* ops_services.c */
int op_service_status(J args, J *res);
int op_service_ctl(J args, J *res);
J svc_list(int *total);
int svc_do(const char *name, const char *action, J *res);
int svc_reload(void);
struct svc_changes { /* services whose definition lives in a session's changes */
	char *stopped[MAX_LIST], *changed[MAX_LIST], *restarted[MAX_LIST];
	int nstopped, nchanged, nrestarted;
};
void svc_before_discard(struct svc_changes *c);
void svc_after_discard(struct svc_changes *c, J res);

/* ops_exec.c, ops_logs.c, describe.c */
int op_exec(J args, J *res);
int op_logs(J args, J *res);
int op_describe(J args, J *res);

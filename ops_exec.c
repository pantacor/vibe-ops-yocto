/* exec: run a program with a timeout and bounded output. */
#include "vibe_ops.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EXEC_CAP (256 << 10) /* bytes kept from each of stdout and stderr */

/* Adds KEY as text when the bytes are UTF-8, else KEY_base64. */
static void add_output(J res, const char *key, const char *s, size_t n)
{
	char name[32], *b64;

	if (utf8_ok((const unsigned char *)s, n)) {
		json_object_object_add(res, key, json_object_new_string_len(s, n));
		return;
	}
	snprintf(name, sizeof name, "%s_base64", key);
	b64 = b64_encode((const unsigned char *)s, n);
	json_object_object_add(res, name, json_object_new_string(b64));
	free(b64);
}

int op_exec(J args, J *res)
{
	J av = arg_get(args, "argv", json_type_array),
	  envj = arg_get(args, "env", json_type_object);
	size_t n = av ? json_object_array_length(av) : 0;
	char **argv = xrealloc(NULL, (n + 1) * sizeof *argv), **env = NULL;
	struct run_opts o = {.argv = argv,
			     .cwd = arg_str(args, "cwd"),
			     .timeout_s = arg_long(args, "timeout_s", 30),
			     .cap = EXEC_CAP};
	struct run_res r = {0};
	const char *b64 = arg_str(args, "stdin_base64");
	unsigned char *decoded = NULL;
	int e = n ? 0 : fail(E_INVALID_ARGUMENT, "argv must be a non-empty array of strings");

	if ((o.in = arg_str(args, "stdin")))
		o.nin = strlen(o.in);
	if (b64 && (o.in || b64_decode(b64, &decoded, &o.nin)))
		e = fail(E_INVALID_ARGUMENT, "give stdin or stdin_base64, and valid base64");
	if (decoded)
		o.in = (char *)decoded;

	for (size_t i = 0; i < n; i++)
		argv[i] = (char *)json_object_get_string(json_object_array_get_idx(av, i));
	argv[n] = NULL;
	if (envj) {
		size_t k = 0;

		env = xrealloc(NULL, (json_object_object_length(envj) + 1) * sizeof *env);
		json_object_object_foreach(envj, key, val)
		{
			char *kv =
			    xrealloc(NULL, strlen(key) + strlen(json_object_get_string(val)) + 2);

			sprintf(kv, "%s=%s", key, json_object_get_string(val));
			env[k++] = kv;
		}
		env[k] = NULL;
	}
	o.env = env;
	if (o.timeout_s < 1 || o.timeout_s > 600 || o.nin > 65536)
		e = fail(E_INVALID_ARGUMENT, "timeout_s is 1 to 600, stdin at most 64 KiB");
	if (!e)
		e = run(&o, &r);
	if (!e) {
		*res = json_object_new_object();
		json_object_object_add(*res, "exit_code", json_object_new_int(r.code));
		json_object_object_add(*res, "signal", json_object_new_int(r.sig));
		json_object_object_add(*res, "timed_out", json_object_new_boolean(r.timed_out));
		add_output(*res, "stdout", r.out, r.nout);
		add_output(*res, "stderr", r.err, r.nerr);
		json_object_object_add(*res, "stdout_truncated",
				       json_object_new_boolean(r.out_cut));
		json_object_object_add(*res, "stderr_truncated",
				       json_object_new_boolean(r.err_cut));
	}
	run_free(&r);
	free(decoded);
	for (size_t i = 0; env && env[i]; i++)
		free(env[i]);
	free(env);
	free(argv);
	return e;
}

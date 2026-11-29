# vibe-ops-yocto: the specification

Devmode is a way to try changes on a running device without making them
permanent. A session starts with `begin`: every devmode folder becomes an
overlay, so changes go into a separate layer and the image underneath stays
as it was. `end` with `discard` throws the layer away. A reboot also leaves
the session: the device comes back running the unchanged system, and the
changes wait in the state directory until `begin` with `resume`. While a
session is on, a tool can read and write files, restart services, run commands
and read logs, and see the effect at once.

This page is the contract. `vibe-ops-yocto` is one implementation of it.

## Protocol

The daemon listens on a unix socket (default `/run/vibe-ops.sock`, mode
0600, so only root can talk to it). One connection carries one request and
one answer, then the daemon closes it. Requests are handled one at a time.

```
request   {"op": "put", "args": {"path": "etc/motd", "text": "hi\n"}}
success   {"result": {"path": "etc/motd", "size": 3}}
failure   {"error": {"code": "NOT_IN_DEVMODE", "message": "no session is on: call begin first"}}
```

A request is at most 4 MiB and must arrive within 10 seconds. `args` may be
left out when an op takes none. See [Calling an op](#calling-an-op).

## Paths

- Paths in the ops are relative to the device root: `etc/motd`, not
  `/etc/motd`. `.` or an empty path is the root. Absolute paths, `..` and
  paths over 4000 bytes are `INVALID_PATH`.
- The devmode folders (default `etc` and `usr`) are the only places devmode may
  change. Reads may also look at the folders above them, so `ls .` shows
  `etc` and `usr`. Anything else is `INVALID_PATH`. Writing to a path that is
  visible but not changeable (`.`) is `PERMISSION_DENIED`.
- A devmode folder itself cannot be removed or moved (`PERMISSION_DENIED`).
- Symbolic links are followed, and the result must still be inside the root
  and inside the folders, or the op fails with `INVALID_PATH`.
- Some arguments are paths on the device as the daemon sees them, not under the
  root, and should be absolute: `file` of `put`, `untar` (a file the caller already
  wrote, for example a connector that downloaded something) and `tree` (a file
  the caller made for the answer), and `cwd` of `exec`.

## Sessions and guarantees

1. Every change is undoable. `reset` drops all changes and stays in the
   session; `end` with `discard` drops them and leaves the session.
2. The image is not altered. Changes live in the state directory, next to it.
3. Changes are live at once, with no reboot.
4. A reboot returns to the unchanged system. A session lasts as long as the
   overlays are mounted, so after a reboot none is on, and the device runs the
   image as it was. The changes stay in the state directory (`saved`) until
   `begin` with `resume` mounts them again, or `begin` without it deletes
   them. A restart of the daemon alone keeps the session: the daemon looks
   at the mounts, not only at its own files.

Ops that change the device (`put`, `rm`, `mkdir`, `apply`, `service_ctl`,
`end`, `reset`) need a session and answer `NOT_IN_DEVMODE` without one. When
the config turns devmode off (`devmode.enabled` false, `describe` shows
`enabled: false`), `begin` and every write except `end` and `reset` answer
`NOT_ALLOWED`; those two stay, so a session that was on can still be left.
`describe`, `begin`, `ls`, `stat`, `get`, `hash`, `tree`, `service_status`,
`exec` and `logs` work with or without a session.

Arguments are read leniently: an argument of the wrong JSON type (a number
where a string is expected, say) counts as left out, so its default applies or
the op answers `INVALID_ARGUMENT` for a required one. Unknown arguments are
ignored.

## Calling an op

Every call is one JSON request and one JSON answer.

| | Shape |
|---|---|
| Request | `{"op": "<name>", "args": {...}}` |
| Success | `{"result": ...}` |
| Failure | `{"error": {"code": "...", "message": "..."}}`; `apply` adds `index` |

From the command line, `vibe-ops call` sends one request:

```sh
vibe-ops call <op> ['<json args>']
vibe-ops call --socket /run/vibe-ops.sock <op> ['<json args>']
```

It prints the `result` as one line of JSON and exits 0. On failure it prints
the `error` object to stderr and exits 1. Without arguments it sends `{}`.
The examples below show the printed answer pretty-printed.

Over the socket, with `socat`:

```sh
echo '{"op":"stat","args":{"path":"etc/hostname"}}' | socat - UNIX-CONNECT:/run/vibe-ops.sock
```
```json
{"result":{"name":"etc/hostname","type":"file","size":11,"mode":"0644","mtime":1520598896,"uid":0,"gid":0,"origin":"image"}}
```

Or with Python:

```python
import json, socket

s = socket.socket(socket.AF_UNIX)
s.connect("/run/vibe-ops.sock")
s.sendall(json.dumps({"op": "stat", "args": {"path": "etc/hostname"}}).encode())
data = b""
while chunk := s.recv(65536):
    data += chunk
print(json.loads(data))
```

The socket is `0600`, so run both as root.

## Ops

| Op | What it does | Session |
|----|--------------|---------|
| [`describe`](#describe) | what the device is, its devmode folders, services and SDK | no |
| [`begin`](#begin) | start a session (mount the overlays) | no |
| [`end`](#end) | leave the session, dropping the changes | yes |
| [`reset`](#reset) | drop all changes, stay in the session | yes |
| [`ls`](#ls) | list a folder | no |
| [`stat`](#stat) | describe one path | no |
| [`get`](#get) | read a file, in pieces of up to 1 MiB | no |
| [`put`](#put) | write a file | yes |
| [`rm`](#rm) | remove a file or folder | yes |
| [`mkdir`](#mkdir) | make a folder | yes |
| [`hash`](#hash) | SHA-256 of a file | no |
| [`tree`](#tree) | pack a folder into a tar file on the device | no |
| [`apply`](#apply) | run a list of file ops in order, then restart services | yes |
| [`service_status`](#service_status) | state of one service, or of the services | no |
| [`service_ctl`](#service_ctl) | start, stop or restart a service | yes |
| [`exec`](#exec) | run a program, with a timeout | no |
| [`logs`](#logs) | read the logs, of a service or of everything | no |

In the argument tables, "required" means the op answers `INVALID_ARGUMENT`
without it. Paths are relative to the device root, see [Paths](#paths).
Long values in the answers are shortened with `…`.

### describe

Tells what the device is: OS, kernel, init system, the devmode folders and
whether a session is on, the services, the SDK that matches the image and the
instructions for coding tools that the image's integrator wrote. Needs no session.

No arguments.

| Result field | Type | Meaning |
|---|---|---|
| `platform` | object | `id`, `version_id`, `pretty_name` and `build_id` from `/etc/os-release` (a key the file lacks is left out), `uname` (`sysname`, `release`, `version`), `arch`, `libc` (`glibc` or `musl`), `init` (`systemd` or `initd`) |
| `devmode` | object | `enabled`, `active` (a session is on), `saved` (changes kept from an earlier session, no session on), `folders` |
| `roots` | array | always `["/"]` |
| `services` | array | up to 64 of `{name, state}` |
| `services_total` | int | how many services there are before the cap of 64 |
| `services_allowlist` | bool | true when the config limits the services |
| `sdk` | object or null | the SDK descriptor file (`sdk_file`), as the integrator wrote it, or `null` |
| `instructions` | string or null | the text of the instructions file (`instructions_file`, UTF-8): how to work on this device, for a coding tool. At most 64 KiB; `null` when the file is missing |
| `instructions_truncated` | bool | `true` only when the file was longer than 64 KiB and was cut; absent otherwise |

```sh
vibe-ops call describe
```
```json
{
  "platform": {
    "id": "poky",
    "version_id": "5.0.21",
    "pretty_name": "Poky (Yocto Project Reference Distro) 5.0.21 (scarthgap)",
    "uname": {"sysname": "Linux", "release": "6.6.160-yocto-standard", "version": "#1 SMP PREEMPT_DYNAMIC Tue Oct 27 16:19:48 UTC 2026"},
    "arch": "x86_64",
    "libc": "glibc",
    "init": "systemd"
  },
  "devmode": {"enabled": true, "active": false, "saved": false, "folders": ["etc", "usr"]},
  "roots": ["/"],
  "services": [
    {"name": "auditd.service", "state": "stopped"},
    {"name": "dbus.service", "state": "started"},
    "…"
  ],
  "services_total": 69,
  "services_allowlist": false,
  "sdk": {
    "name": "vibe-sdk-image-qemux86-64",
    "version": "5.0.21-20261124120557",
    "machine": "qemux86-64",
    "target": "x86_64-poky-linux",
    "…": "…"
  },
  "instructions": "## Devmode on this image\n\nChange files only in /etc and /usr…"
}
```

The `services` list is shortened here, and so are `sdk` and `instructions`. This image has no
`BUILD_ID` in os-release, so `build_id` is absent. A service whose state cannot
be read is left out of `services` (and counted in `services_total`).

Errors: none of its own.

### begin

Starts a session: mounts an overlay on each devmode folder, so changes go into
a separate layer. Does nothing if a session is on already (`resume` is then
ignored). Needs no session.

| Argument | Type | Required / default | Meaning |
|---|---|---|---|
| `resume` | bool | `false` | `true` mounts the changes kept from an earlier session (`describe` shows `saved: true`). `false` deletes them first. Without saved changes, `resume` starts empty. |

```sh
vibe-ops call begin
```
```json
{"active": true}
```

Errors:
- `NOT_ALLOWED`: devmode is turned off in the config.
- `FAILED`, `PERMISSION_DENIED` or `NO_SPACE`: a mount or the state directory failed; the message says why.

### end

Leaves the session. Needs a session.

| Argument | Type | Required / default | Meaning |
|---|---|---|---|
| `mode` | string | required | `discard` unmounts the overlays and deletes the changes. `keep` changes nothing: the changes stay live and the session stays on. |

```sh
vibe-ops call end '{"mode": "discard"}'
```
```json
{"active": false}
```

With `discard`, the answer may also carry:
- `warning`: `systemctl daemon-reload` failed after a unit file changed.
- `stopped`: services whose unit file or init.d script existed only in the changes; they were stopped before the changes went.
- `restarted`: running services whose unit file or script was changed; they were restarted to run the unchanged version.

The daemon's own service is never touched. With `keep` the answer is
`{"active": true}`.

Errors:
- `INVALID_ARGUMENT`: `mode` is missing or is not `discard` or `keep`.
- `NOT_IN_DEVMODE`: no session is on.
- `FAILED`: an unmount or the delete failed.

`end` still works when devmode was turned off in the config.

### reset

Drops all changes and stays in the session (an `end` with `discard` followed
by a `begin`). Needs a session.

No arguments.

```sh
vibe-ops call reset
```
```json
{"active": true}
```

Like `discard`, it reloads systemd and stops or restarts services whose unit
file or script is in the changes, and then the answer carries `warning`,
`stopped` and `restarted` as described under [`end`](#end).

Errors:
- `NOT_IN_DEVMODE`: no session is on.
- `FAILED`: an unmount, the delete or the new mount failed.

### ls

Lists a folder. Only entries that are visible are listed. Needs no session.

| Argument | Type | Required / default | Meaning |
|---|---|---|---|
| `path` | string | required | the folder; `.` or `""` is the root, which lists the devmode folders' top parts (`etc`, `usr`) |

An entry in `entries`:

| Field | Meaning |
|---|---|
| `name` | the file name |
| `type` | `file`, `dir`, `symlink` or `other` |
| `size` | bytes |
| `mode` | permission bits as an octal string, such as `"0644"` |
| `mtime` | modification time, seconds since the epoch |
| `uid`, `gid` | owner |
| `origin` | `changed` when a session is on and the entry is in its layer (added or changed), else `image`; a devmode folder itself is always `image` |
| `target` | for a `symlink`: where it points |

```sh
vibe-ops call ls '{"path": "etc/vibe-ops-doc"}'
```
```json
{
  "path": "etc/vibe-ops-doc",
  "entries": [
    {"name": "hello.conf", "type": "file", "size": 23, "mode": "0644", "mtime": 1795534147, "uid": 0, "gid": 0, "origin": "changed"}
  ]
}
```

`path` in the answer is the cleaned path; for the root it is `""`.

Errors:
- `INVALID_ARGUMENT`: `path` is missing.
- `INVALID_PATH`: the path is absolute, has `..`, is outside the folders, or is not a folder.
- `NOT_FOUND`: the path does not exist.

### stat

Describes one path. Does not follow a final symbolic link, so a link is
reported as a `symlink`. Needs no session.

| Argument | Type | Required / default | Meaning |
|---|---|---|---|
| `path` | string | required | the file, folder or link |

The answer is one entry as in [`ls`](#ls); `name` holds the whole cleaned path.

```sh
vibe-ops call stat '{"path": "etc/vibe-ops-doc/hello.conf"}'
```
```json
{"name": "etc/vibe-ops-doc/hello.conf", "type": "file", "size": 23, "mode": "0644", "mtime": 1795534147, "uid": 0, "gid": 0, "origin": "changed"}
```

Errors:
- `INVALID_ARGUMENT`: `path` is missing.
- `INVALID_PATH`: the path is absolute, has `..`, or is outside the folders.
- `NOT_FOUND`: the path does not exist.

### get

Reads bytes of a regular file. One call returns at most 1 MiB; call again with
a larger `offset` until `eof` is true. Needs no session.

| Argument | Type | Required / default | Meaning |
|---|---|---|---|
| `path` | string | required | the file (a final symbolic link is followed) |
| `offset` | int | `0` | where to start, in bytes; must not be negative |
| `max` | int | `1048576` | most bytes to return; must not be negative; values over 1 MiB (1048576) are cut to 1 MiB |

| Result field | Meaning |
|---|---|
| `path`, `size` | the cleaned path and the file's whole size |
| `offset`, `length` | where the piece starts and how many bytes it has |
| `eof` | true when the piece reaches the end of the file |
| `text` or `base64` | the bytes as a string when they are valid UTF-8, else base64 (then `text` is absent) |

```sh
vibe-ops call get '{"path": "etc/vibe-ops-doc/hello.conf", "offset": 9, "max": 5}'
```
```json
{"path": "etc/vibe-ops-doc/hello.conf", "size": 23, "offset": 9, "length": 5, "eof": false, "text": "hello"}
```

A piece may start or end inside a multi-byte character; it is then returned as
`base64`. A binary file:

```sh
vibe-ops call get '{"path": "usr/share/vibe-ops-doc/data.bin"}'
```
```json
{"path": "usr/share/vibe-ops-doc/data.bin", "size": 5, "offset": 0, "length": 5, "eof": true, "base64": "AAECA/8="}
```

Errors:
- `INVALID_ARGUMENT`: `path` is missing, or `offset` or `max` is negative.
- `INVALID_PATH`: the path is not allowed or is not a regular file.
- `NOT_FOUND`: the path does not exist.

### put

Writes a file. It writes a temp file next to the target and renames it over,
so a reader never sees half a file. Missing parent folders are made. Needs a
session.

| Argument | Type | Required / default | Meaning |
|---|---|---|---|
| `path` | string | required | the file to write, inside a devmode folder |
| `text` | string | one of three | the content as text |
| `base64` | string | one of three | the content as base64 |
| `file` | string | one of three | an absolute path on the device whose content is copied (see [Paths](#paths)) |
| `mode` | string | the old file's mode, else `"0644"` | octal permission bits, such as `"0600"` |
| `uid`, `gid` | int | an existing file keeps its owner | owner of the file |

Give exactly one of `text`, `base64` and `file`. The result is `{path, size}`.

```sh
vibe-ops call put '{"path": "etc/vibe-ops-doc/hello.conf", "text": "greeting=hello\nlevel=3\n"}'
```
```json
{"path": "etc/vibe-ops-doc/hello.conf", "size": 23}
```

Errors:
- `NOT_ALLOWED`: devmode is turned off.
- `NOT_IN_DEVMODE`: no session is on.
- `INVALID_ARGUMENT`: `path` is missing, not exactly one of the three contents, bad base64, or `mode` is not octal.
- `INVALID_PATH`: the path is absolute, has `..`, is outside the folders, or is a folder.
- `PERMISSION_DENIED`: the path is visible but cannot be changed (`.`), or the system refused.
- `NOT_FOUND`: `file` does not exist.
- `NO_SPACE`: the device is out of storage.

### rm

Removes a file, a link or a folder. Needs a session.

| Argument | Type | Required / default | Meaning |
|---|---|---|---|
| `path` | string | required | what to remove; a devmode folder itself is refused |
| `recursive` | bool | `false` | needed for a folder that is not empty |
| `missing_ok` | bool | `false` | a path that does not exist is not an error |

The result is `{path}`.

```sh
vibe-ops call rm '{"path": "etc/vibe-ops-doc/sub", "recursive": true, "missing_ok": true}'
```
```json
{"path": "etc/vibe-ops-doc/sub"}
```

Errors:
- `NOT_ALLOWED`, `NOT_IN_DEVMODE`: see [Sessions](#sessions-and-guarantees).
- `INVALID_ARGUMENT`: `path` is missing.
- `INVALID_PATH`: the path is not allowed.
- `PERMISSION_DENIED`: the path is a devmode folder itself, or the system refused.
- `NOT_FOUND`: the path does not exist (without `missing_ok`).
- `FAILED`: a folder that is not empty, without `recursive`.

### mkdir

Makes a folder. Needs a session.

| Argument | Type | Required / default | Meaning |
|---|---|---|---|
| `path` | string | required | the folder to make |
| `parents` | bool | `false` | also make missing parent folders |
| `mode` | string | `"0755"` | octal permission bits; the umask does not change them |
| `uid`, `gid` | int | the daemon's owner (root) | owner of the folder |

The result is `{path}`.

```sh
vibe-ops call mkdir '{"path": "etc/vibe-ops-doc", "mode": "0750"}'
```
```json
{"path": "etc/vibe-ops-doc"}
```

Errors:
- `NOT_ALLOWED`, `NOT_IN_DEVMODE`: see [Sessions](#sessions-and-guarantees).
- `INVALID_ARGUMENT`: `path` is missing, or `mode` is not octal.
- `INVALID_PATH`: the path is not allowed.
- `PERMISSION_DENIED`: the path is visible but cannot be changed.
- `NOT_FOUND`: a parent folder is missing and `parents` is not set.
- `FAILED`: the folder exists already.

### hash

Gives the SHA-256 of a regular file, from the device's `sha256sum`. Needs no
session.

| Argument | Type | Required / default | Meaning |
|---|---|---|---|
| `path` | string | required | the file (a final symbolic link is followed) |

The result is `{path, sha256, size}`; `sha256` is 64 lower case hex digits.

```sh
vibe-ops call hash '{"path": "etc/vibe-ops-doc/hello.conf"}'
```
```json
{"path": "etc/vibe-ops-doc/hello.conf", "sha256": "a66f2b2964ae513b6deb09f79dd1f2fbeb07e82ef373874bc53eee446ba59f57", "size": 23}
```

Errors:
- `INVALID_ARGUMENT`: `path` is missing.
- `INVALID_PATH`: the path is not allowed or is not a regular file.
- `NOT_FOUND`: the path does not exist, or the device has no `sha256sum`.
- `FAILED`: `sha256sum` failed.

### tree

Packs a folder (or a file) into a plain, not compressed, tar file on the
device, for the caller to pick up. Needs no session.

| Argument | Type | Required / default | Meaning |
|---|---|---|---|
| `path` | string | required | the folder or file to pack; must be inside a devmode folder or be one (the root and the folders above are refused) |
| `file` | string | required | absolute path on the device of the tar file to write; the caller makes it available and removes it |

| Result field | Meaning |
|---|---|
| `size` | bytes of the tar file |
| `entries` | entries written |
| `skipped` | entries tar warned about and left out, for example unreadable files |

Symbolic links are stored as links. The names in the archive are relative to
the device root, so `etc/vibe-ops-doc/hello.conf` is stored under that name.

```sh
vibe-ops call tree '{"path": "etc/vibe-ops-doc", "file": "/tmp/doc-tree.tar"}'
```
```json
{"size": 5632, "entries": 6, "skipped": 0}
```

Errors:
- `INVALID_ARGUMENT`: `path` or `file` is missing.
- `INVALID_PATH`: the path is not inside a devmode folder.
- `NOT_FOUND`: the path does not exist.
- `FAILED`: `tar` wrote nothing; the message has its output.

### apply

Runs a list of ops in order, and then restarts services. Use it for several
changes that belong together. Needs a session, also for a list of only read
ops.

| Argument | Type | Required / default | Meaning |
|---|---|---|---|
| `ops` | array | required | the ops to run, each an object `{"op": "<name>", ...args}` with the args of that op |
| `restart` | array of strings | none | services to restart after the ops, in order |

The ops it accepts:

| Op | Arguments | Result |
|---|---|---|
| `put` | as [`put`](#put) | `{path, size}` |
| `rm` | as [`rm`](#rm) | `{path}` |
| `mkdir` | as [`mkdir`](#mkdir) | `{path}` |
| `mv` | `from` (string, required), `to` (string, required) | `{path, from}`; `path` is the new place |
| `chmod` | `path` (string, required), `mode` (octal string, required) | `{path}` |
| `symlink` | `path` (string, required), `target` (string, required), `uid`, `gid` (int, optional; the link's own owner) | `{path}` |
| `untar` | `file` (string, required), `dest` (string, default the root), `strip` (int 0 to 8, default 0) | `{dest, entries}` |
| `ls`, `stat`, `get` | as the ops of that name | as the ops of that name |

`mv`: both paths must be inside the devmode folders and neither may be a
folder itself. A move from one folder to another (`etc` to `usr`) fails with
`FAILED` when they are separate overlays.

`chmod` follows a final symbolic link; `symlink` stores `target` as given,
absolute or relative, and never looks at it, so it may point outside the
folders or nowhere. The link itself must be inside a devmode folder.

`untar` unpacks a tar file that is already on the device (`file`, an absolute
path, see [Paths](#paths)):
- `dest` is a path under the root; it is made if missing. Left out, entries land where their own names say.
- `strip` drops that many leading parts of each name, like tar's `--strip-components`. A leading `./` counts as a part. Entries with nothing left are skipped.
- It lists the archive with `tar` first and refuses it if an entry is absolute, has `..`, is a device, FIFO or hard link, has a backslash in its name, or would land outside the devmode folders. Then it unpacks into a temp directory and copies the result into place, so a failed check changes nothing. A folder that exists already keeps its mode and owner.
- At most 20000 entries. `entries` is how many the archive has.

The result is `{results, restarted}`: `results` holds one result per op, in
order, and `restarted` one `{name, state, action}` per service in `restart`.

On the first failing op the call stops. The error carries `index`, the position
of that op in `ops`, and earlier ops stay applied (use [`reset`](#reset) or
`end` to undo them). After the last op, on systemd, `daemon-reload` runs if a
unit file changed, then each service of `restart` is restarted. If a restart
fails, the ops are applied, the error has no `index`, and its message says
which service.

```sh
vibe-ops call apply '{"ops": [
  {"op": "mkdir", "path": "etc/vibe-ops-doc/sub"},
  {"op": "put", "path": "etc/vibe-ops-doc/sub/x.txt", "text": "x\n"},
  {"op": "mv", "from": "etc/vibe-ops-doc/sub/x.txt", "to": "etc/vibe-ops-doc/y.txt"},
  {"op": "chmod", "path": "etc/vibe-ops-doc/y.txt", "mode": "0640"},
  {"op": "symlink", "path": "etc/vibe-ops-doc/link", "target": "hello.conf"},
  {"op": "untar", "file": "/tmp/doc.tar", "dest": "usr/share/vibe-ops-doc/unpacked"},
  {"op": "stat", "path": "etc/vibe-ops-doc/y.txt"}
]}'
```
```json
{
  "results": [
    {"path": "etc/vibe-ops-doc/sub"},
    {"path": "etc/vibe-ops-doc/sub/x.txt", "size": 2},
    {"path": "etc/vibe-ops-doc/y.txt", "from": "etc/vibe-ops-doc/sub/x.txt"},
    {"path": "etc/vibe-ops-doc/y.txt"},
    {"path": "etc/vibe-ops-doc/link"},
    {"dest": "usr/share/vibe-ops-doc/unpacked", "entries": 4},
    {"name": "etc/vibe-ops-doc/y.txt", "type": "file", "size": 2, "mode": "0640", "mtime": 1795534147, "uid": 0, "gid": 0, "origin": "changed"}
  ],
  "restarted": []
}
```

A failure in the second op:

```sh
vibe-ops call apply '{"ops": [
  {"op": "put", "path": "etc/vibe-ops-doc/z.txt", "text": "z"},
  {"op": "rm", "path": "etc/vibe-ops-doc/nope"}
]}'
```
```json
{"code": "NOT_FOUND", "message": "etc/vibe-ops-doc/nope: No such file or directory", "index": 1}
```

The `put` of `z.txt` is still applied. This answer goes to stderr with exit 1.

Errors:
- `NOT_ALLOWED`, `NOT_IN_DEVMODE`: see [Sessions](#sessions-and-guarantees).
- `INVALID_ARGUMENT`: `ops` is not an array, an entry has no known `op` name (with `index`), or the op's own arguments are wrong (`strip` outside 0 to 8, more than 20000 entries, and so on).
- Any error of the op that failed, with `index`. Besides those of the op itself, `untar` answers `INVALID_PATH` for a device, FIFO, link or odd name, `PERMISSION_DENIED` for an entry that lands outside the devmode folders, `NOT_FOUND` for a missing `file`, and `FAILED` when `tar` or `cp` fails.
- Any error of `service_ctl` for a service of `restart`, without `index`.

### service_status

Shows the state of one service, or of the services the manager knows. Needs no
session.

| Argument | Type | Required / default | Meaning |
|---|---|---|---|
| `service` | string | all services (up to 64) | a service name; on systemd a name without a dot gets `.service` |

The result is `{services: [...]}`. An entry has:

| Field | Meaning |
|---|---|
| `name` | the service name as asked or listed |
| `state` | `started`, `stopped`, `failed` or `unknown` |
| `description`, `sub_state`, `main_pid`, `n_restarts` | systemd only |
| `since` | systemd only: when the main process started, as systemd prints it; left out when empty |

On init.d there is only `name` and `state` (see [Service managers](#service-managers)).
Without `service`, a service whose state cannot be read is left out.

```sh
vibe-ops call service_status '{"service": "vibe-doc"}'
```
```json
{
  "services": [
    {
      "name": "vibe-doc",
      "state": "started",
      "description": "vibe-ops doc test unit",
      "sub_state": "running",
      "main_pid": 3264,
      "n_restarts": 0,
      "since": "Tue 2026-11-24 15:29:36 UTC"
    }
  ]
}
```

Errors:
- `INVALID_ARGUMENT`: `service` is not a valid name (letters, digits and `_ . @ : -`, up to 128, not starting with `-` or `.`).
- `NOT_FOUND`: no such service, or it is not in the config's `services` list.

### service_ctl

Starts, stops or restarts a service. Needs a session.

| Argument | Type | Required / default | Meaning |
|---|---|---|---|
| `service` | string | required | the service name, as in [`service_status`](#service_status) |
| `action` | string | required | `start`, `stop` or `restart` |

The result is `{name, state, action}`, with the state after the action.

```sh
vibe-ops call service_ctl '{"service": "vibe-doc", "action": "start"}'
```
```json
{"name": "vibe-doc", "state": "started", "action": "start"}
```

`stop` and `restart` of the daemon's own service (`self_service` in the
config, `vibe-ops` by default) are refused. If a unit file changed since the
last reload, systemd is reloaded first.

Errors:
- `NOT_ALLOWED`, `NOT_IN_DEVMODE`: see [Sessions](#sessions-and-guarantees).
- `INVALID_ARGUMENT`: `service` or `action` is missing, `action` is not one of the three, or the name is not valid.
- `NOT_FOUND`: no such service, or it is not in the `services` list.
- `PERMISSION_DENIED`: `stop` or `restart` of the daemon's own service.
- `FAILED`: the manager failed; the message has its output.

### exec

Runs a program and returns its output. There is no shell: to use one, run
`sh -c`. Needs no session. Requests are handled one at a time, so a long
`exec` makes other calls wait.

| Argument | Type | Required / default | Meaning |
|---|---|---|---|
| `argv` | array of strings | required | the program and its arguments; not empty; the program is looked up in `PATH` |
| `cwd` | string | the daemon's | working folder, a path on the device (not under the root) |
| `env` | object of strings | none | variables added to the environment |
| `timeout_s` | int | `30` | 1 to 600; the program is killed after that many seconds |
| `stdin` | string | none | text for the standard input |
| `stdin_base64` | string | none | bytes for the standard input; give `stdin` or `stdin_base64`, not both; at most 64 KiB either way |

| Result field | Meaning |
|---|---|
| `exit_code` | the exit code; `-1` when a signal ended the process |
| `signal` | the signal that ended it, else `0` |
| `timed_out` | true when the timeout killed it |
| `stdout`, `stderr` | the output as text when the bytes are valid UTF-8; else `stdout_base64` / `stderr_base64` instead (the text key is then absent) |
| `stdout_truncated`, `stderr_truncated` | true when the output went past 256 KiB and was cut; each of the two keeps at most 256 KiB |

A program that exits with an error is still a successful call: look at
`exit_code`.

```sh
vibe-ops call exec '{"argv": ["sh", "-c", "cat; echo err >&2; exit 3"], "stdin": "input\n", "env": {"DOC": "1"}, "cwd": "/tmp"}'
```
```json
{
  "exit_code": 3,
  "signal": 0,
  "timed_out": false,
  "stdout": "input\n",
  "stderr": "err\n",
  "stdout_truncated": false,
  "stderr_truncated": false
}
```

A timeout:

```sh
vibe-ops call exec '{"argv": ["sleep", "5"], "timeout_s": 1}'
```
```json
{"exit_code": -1, "signal": 9, "timed_out": true, "stdout": "", "stderr": "", "stdout_truncated": false, "stderr_truncated": false}
```

Output that is not UTF-8 comes back as base64:

```sh
vibe-ops call exec '{"argv": ["printf", "\\377"]}'
```
```json
{"exit_code": 0, "signal": 0, "timed_out": false, "stdout_base64": "/w==", "stderr": "", "stdout_truncated": false, "stderr_truncated": false}
```

Errors:
- `INVALID_ARGUMENT`: `argv` is missing or empty, `timeout_s` is outside 1 to 600, `stdin` is over 64 KiB, both stdin forms are given, or `stdin_base64` is not valid.
- `NOT_FOUND`: the program (or `cwd`) does not exist.
- `FAILED` or `PERMISSION_DENIED`: the program could not be started.

### logs

Reads the logs: the journal on systemd, the syslog file or `logread` on
init.d. Needs no session.

| Argument | Type | Required / default | Meaning |
|---|---|---|---|
| `service` | string | all logs | only lines of this service; no `/`, `[`, `:` or white space in the name |
| `cursor` | string | none | the `cursor` of an earlier answer or line: returns the lines after it |
| `tail` | int | `100` | 1 to 1000; without `cursor`, how many of the last lines to return. It is checked with a `cursor` too, but then ignored. |

| Result field | Meaning |
|---|---|
| `lines` | array of `{service?, pid?, cursor, time, level, text}`; `service` and `pid` are left out when unknown |
| `cursor` | cursor of the last line; pass it back to get what came after |

`time` is UTC with microseconds, like `2023-11-14T22:13:20.123456Z`. `level`
is a syslog level name, such as `info` or `warning`. Every line has its own
`cursor`. Treat cursors as opaque and valid only on this device; how they are
made per manager is under [Service managers](#service-managers).

```sh
vibe-ops call logs '{"service": "vibe-doc", "tail": 3}'
```
```json
{
  "lines": [
    {
      "service": "init.scope",
      "pid": 1,
      "cursor": "s=9d4daf08…;i=4ec;b=c8920c8c…;m=2c799e3f1;t=6610760bff152;x=74479e8a63bfe3f4",
      "time": "2026-11-24T15:29:36.121079Z",
      "level": "info",
      "text": "Started vibe-ops doc test unit."
    },
    {
      "service": "vibe-doc.service",
      "pid": 3264,
      "cursor": "s=9d4daf08…;i=4ed;b=c8920c8c…;m=2c79c2cd6;t=6610760c23a38;x=9c9f10cd1484efa5",
      "time": "2026-11-24T15:29:36.270904Z",
      "level": "info",
      "text": "hello"
    }
  ],
  "cursor": "s=9d4daf08…;i=4ed;b=c8920c8c…;m=2c79c2cd6;t=6610760c23a38;x=9c9f10cd1484efa5"
}
```

The cursors are shortened with `…`. On systemd, `service` also returns the
manager's own lines about that unit (here from `init.scope`, which is PID 1),
so a `tail` of 3 gave 2 lines.

Errors:
- `INVALID_ARGUMENT`: `tail` is outside 1 to 1000, or `service` is not a valid name.
- `NOT_FOUND`: on init.d, there is neither the log file nor `logread`.
- `FAILED`: `journalctl` or `logread` failed.

## Service managers

The manager is `systemd`, `initd` or `auto` (read from `/proc/1/exe`: systemd
if PID 1 is systemd, else init.d).

| | systemd | init.d (sysvinit, BusyBox) |
|---|---|---|
| Which services | `systemctl list-units`, template units left out; a name without a dot gets `.service` | the executable files in `/etc/init.d`, minus `rc`, `rcS`, `functions`, `*.sh` and a few others |
| State | `systemctl show -p LoadState -p ActiveState`; `active` is `started`, `inactive` `stopped`, `failed` `failed`, anything else `unknown`; `not-found` is `NOT_FOUND`. Also `SubState`, `Description`, `MainPID`, `NRestarts`, `ExecMainStartTimestamp` | `<script> status`: exit 0 is `started`, 3 is `stopped`, else `unknown`; never `failed`, and no more fields |
| Control | `systemctl start`, `stop`, `restart` | `<script> start`, `stop`, `restart` |
| Reload | `systemctl daemon-reload` before the next service op and after `apply`, when a unit file changed | nothing |
| Logs | `journalctl -o json`, with `-u`, `-n` or `--after-cursor`; the cursor is the journal's | the syslog file, else `logread`; lines are filtered by the service name as the syslog tag (`tag[pid]:`) |

Fields of a log line:

| | systemd | init.d |
|---|---|---|
| `service` | `_SYSTEMD_UNIT` | the syslog tag |
| `pid` | `_PID` | the number in `tag[pid]:` |
| `cursor` | `__CURSOR` | file: `inode:offset` after the line; `logread`: `lr:` and a hash of the line |
| `time` | `_SOURCE_REALTIME_TIMESTAMP`, else `__REALTIME_TIMESTAMP` | the line's own time: `Nov 23 22:01:14` (current year; more than a day ahead means last year; local time zone), RFC 3339, or a leading `2006/01/02 15:04:05` (local time zone); else the time the line was read |
| `level` | `PRIORITY` | the `fac.lvl` BusyBox writes after the host name (`user.warn`), else `info` |

On init.d systems the cursor of a log file is `inode:offset` (a rotated or
cut file is read from the top; one call reads at most 1 MiB), and the cursor of
`logread` is a hash of the last line seen.

A config `services` list limits which services are shown and controlled; any
other name is `NOT_FOUND`.

## Error codes

| Code | Meaning |
|------|---------|
| `INVALID_ARGUMENT` | an argument is missing, malformed or over its limit; unknown op |
| `INVALID_PATH` | the path is malformed, outside the devmode folders, leaves the root, or is not the kind of file the op needs |
| `NOT_FOUND` | a path, service, program or log source does not exist |
| `NOT_IN_DEVMODE` | the op needs a session and none is on |
| `PERMISSION_DENIED` | the path may be read but not changed, or the system refused |
| `NOT_ALLOWED` | devmode is turned off in the config (`devmode.enabled` is false) |
| `NO_SPACE` | the device is out of storage |
| `FAILED` | the system or a tool failed; the message says why |
| `INTERNAL` | reserved for bugs in the daemon |

An error from `apply` also carries `index`.

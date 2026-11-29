# vibe-ops-yocto

`vibe-ops` lets an AI coding tool, or a person, work on a running embedded
Linux device. It changes files in a throwaway overlay (devmode), restarts
services, runs commands and reads logs, and puts everything back when you are
done.

It is a small C daemon for Yocto images with systemd, sysvinit or BusyBox
init. It needs one library, json-c, and no network: it listens on a local
unix socket. A connector, for example the Pantahub agent, links that socket
to the tool that does the coding.

## A quick look

On a device with `vibe-ops` running:

```sh
vibe-ops call describe
vibe-ops call begin
vibe-ops call put '{"path": "etc/motd", "text": "hello from devmode\n"}'
vibe-ops call exec '{"argv": ["cat", "/etc/motd"]}'
vibe-ops call end '{"mode": "discard"}'
```

`describe` tells you what the device is. Shortened, the answer is:

```json
{
  "platform": {"id": "poky", "version_id": "5.0.21", "arch": "x86_64", "libc": "glibc", "init": "systemd", "…": "…"},
  "devmode": {"enabled": true, "active": false, "saved": false, "folders": ["etc", "usr"]},
  "services": [{"name": "dbus.service", "state": "started"}, "…"],
  "services_total": 69,
  "sdk": {"name": "vibe-sdk-image-qemux86-64", "machine": "qemux86-64", "…": "…"},
  "…": "…"
}
```

`begin` starts devmode and answers `{"active": true}`. `put` writes the file
into the overlay and answers with the path and the size:

```json
{"path": "etc/motd", "size": 19}
```

`exec` shows the file, and `end` with `discard` drops the change:
`/etc/motd` is as it was. Every op is described in [SPEC.md](SPEC.md), with its
arguments, a real answer and its errors.

A reboot also returns the device to the unchanged image. The changes are
kept, and `begin` with `"resume": true` brings them back.

## The operations

| Group | Operations |
|-------|------------|
| Device | [`describe`](SPEC.md#describe) |
| Devmode | [`begin`](SPEC.md#begin), [`end`](SPEC.md#end), [`reset`](SPEC.md#reset) |
| Files | [`ls`](SPEC.md#ls), [`stat`](SPEC.md#stat), [`get`](SPEC.md#get), [`put`](SPEC.md#put), [`rm`](SPEC.md#rm), [`mkdir`](SPEC.md#mkdir), [`hash`](SPEC.md#hash), [`tree`](SPEC.md#tree) |
| Several changes at once | [`apply`](SPEC.md#apply), with [`put`](SPEC.md#put), [`rm`](SPEC.md#rm), [`mkdir`](SPEC.md#mkdir), [`mv`](SPEC.md#apply), [`chmod`](SPEC.md#apply), [`symlink`](SPEC.md#apply) and [`untar`](SPEC.md#apply) |
| Services | [`service_status`](SPEC.md#service_status), [`service_ctl`](SPEC.md#service_ctl) |
| Commands and logs | [`exec`](SPEC.md#exec), [`logs`](SPEC.md#logs) |

Reading works at any time. Changing files needs devmode, and only the folders
in the config can change (`/etc` and `/usr` by default). [SPEC.md](SPEC.md)
has every argument, result, rule and error code.

## Using it from a connector

A connector sends one JSON request per connection and reads the answer:

```python
import json, socket

def call(op, **args):
    s = socket.socket(socket.AF_UNIX)
    s.connect("/run/vibe-ops.sock")
    s.sendall(json.dumps({"op": op, "args": args}).encode())
    data = b""
    while chunk := s.recv(65536):
        data += chunk
    return json.loads(data)

print(call("describe"))
```

`vibe-ops` does not download anything. To put a file or a tarball on the
device, the connector first writes it to the device, then calls `put` with
`"file": "<that path>"`, or `apply` with an `untar` of it.

## Build and install

With Yocto, use the recipe in [meta-vibe](https://github.com/pantacor/meta-vibe):

```
IMAGE_INSTALL:append = " vibe-ops-yocto"
```

To build it yourself, you need a C11 compiler, `make` and json-c with its
pkg-config file:

```sh
make
make test
make install DESTDIR=/path/to/rootfs
make install-systemd DESTDIR=/path/to/rootfs    # or: make install-initd
```

For a cross build, set `CC` and point `pkg-config` at your sysroot. The tests
need no root and mount nothing.

`vibe-ops` runs as root, because it mounts overlays. On the device it uses
`tar`, `cp` and `sha256sum`, and `systemctl` and `journalctl`, or the init.d
scripts and `logread`. BusyBox has all of the non-systemd ones.

## Configuration

`/etc/vibe-ops/config.json`. Every key is optional;
[examples/config.json](examples/config.json) has the defaults.

| Key | Default | Meaning |
|-----|---------|---------|
| `folders` | `["/etc", "/usr"]` | Folders devmode may change |
| `services` | all | Only these services are shown and controlled |
| `manager` | `auto` | `systemd` or `initd`; `auto` looks at PID 1 |
| `devmode` | `{"enabled": true}` | `false` turns devmode off |
| `state_dir` | `/var/lib/vibe-ops` | Where the changes are kept |
| `socket` | `/run/vibe-ops.sock` | The socket |
| `log_file` | `/var/log/messages` | Syslog file on init.d systems; `logread` when it is missing |
| `sdk_file` | `/etc/vibe-ops/sdk.json` | Which SDK matches the image, shown by `describe` |
| `instructions_file` | `/etc/vibe-ops/AGENTS.md` | Instructions for coding tools, shown by `describe` as `instructions` (first 64 KiB) |
| `self_service` | `vibe-ops` | Its own service, never stopped |

The tests use two more keys: `root`, to run against a folder instead of `/`,
and `overlay: false`, to work without mounting anything.

## Reading the code

| File | What is in it |
|------|---------------|
| `main.c` | config, the socket loop, the table of operations, `call` |
| `ops_session.c` | `begin`, `end`, `reset`: the overlays |
| `ops_files.c` | the file operations and `apply` |
| `ops_services.c` | services, for systemd and init.d |
| `ops_exec.c`, `ops_logs.c`, `describe.c` | `exec`, `logs`, `describe` |
| `util.c` | path rules, errors, running a tool, base64 |

To add an operation, write `int op_xxx(J args, J *res)` and add a line to the
table in `main.c`. There are no plugins: you change the code.

## What it does not do

No network, no cloud, no downloads, and no access control beyond the socket's
file permissions; that is the connector's job. Requests are handled one at a
time, so a long `exec` makes others wait.

## License

MIT, see [LICENSE](LICENSE).

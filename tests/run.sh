#!/bin/sh
# Tests for vibe-ops. Usage: sh tests/run.sh ./vibe-ops
#
# Everything happens in one temp dir: the daemon runs as the current user with
# "root" pointing into it and "overlay":false (no mounts), and systemctl,
# journalctl and logread are fakes found first on PATH. Never run as root.
BIN=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
[ "$(id -u)" != 0 ] || { echo "run the tests as a normal user" >&2; exit 1; }
T=$(mktemp -d) || exit 1
[ -n "$T" ] && [ -d "$T" ] || exit 1
trap 'kill $PID 2>/dev/null; rm -rf "$T"' EXIT INT TERM
R=$T/root S=$T/state SOCK=$T/sock PASS=0 FAIL=0 PID=
export FAKE_LOG=$T/fake.log
mkdir -p "$R/etc/init.d" "$R/etc/systemd/system" "$R/etc/vibe-ops" "$R/usr/lib" "$R/var/log" "$T/bin" "$T/sd" || exit 1

# ---- fake tools ----
cat > "$T/bin/systemctl" <<'FAKE'
#!/bin/sh
echo "systemctl $*" >> "$FAKE_LOG"
SD=$(dirname "$0")/../sd
case "$1" in
list-units)
	echo "sshd.service loaded active running OpenSSH"
	echo "getty@.service loaded active running Getty"
	echo "nginx.service loaded inactive dead nginx" ;;
show)
	for u; do :; done
	case $u in
	sshd.service|nginx.service|vibe-ops.service|my.service|new.service|chg.service) ;;
	*) printf 'LoadState=not-found\nActiveState=inactive\n'; exit 0 ;;
	esac
	st=active; [ "$u" = nginx.service ] && st=inactive
	[ -f "$SD/$u" ] && st=$(cat "$SD/$u")
	printf 'LoadState=loaded\nActiveState=%s\nSubState=running\nDescription=Fake %s\nMainPID=321\nNRestarts=2\n' "$st" "$u"
	[ "$st" = active ] && echo 'ExecMainStartTimestamp=Mon 2026-11-23 10:00:00 UTC' || echo 'ExecMainStartTimestamp=' ;;
start|restart) echo active > "$SD/$2" ;;
stop) echo inactive > "$SD/$2" ;;
esac
exit 0
FAKE
cat > "$T/bin/journalctl" <<'FAKE'
#!/bin/sh
echo "journalctl $*" >> "$FAKE_LOG"
J=$(dirname "$0")/../journal.txt
after=; tail=
for a; do
	case $a in --after-cursor=*) after=${a#--after-cursor=} ;; esac
done
while [ $# -gt 0 ]; do [ "$1" = -n ] && tail=$2; shift; done
if [ -n "$after" ]; then tail -n +$((${after#s} + 1)) "$J"
elif [ -n "$tail" ]; then tail -n "$tail" "$J"
else cat "$J"; fi
FAKE
cat > "$T/bin/logread" <<'FAKE'
#!/bin/sh
cat "$(dirname "$0")/../logread.txt"
FAKE
cat > "$T/bin/sha256sum" <<'FAKE'
#!/bin/sh
echo "sha256sum $*" >> "$FAKE_LOG"
echo "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef  $1"
FAKE
chmod +x "$T/bin/"*
for n in sshd lighttpd; do
	cat > "$R/etc/init.d/$n" <<FAKE
#!/bin/sh
echo "$n \$1" >> "$FAKE_LOG"
f=$T/sd/$n
case "\$1" in
start|restart) echo up > \$f ;;
stop) echo down > \$f ;;
status) [ "\$(cat \$f 2>/dev/null)" = down ] && exit 3; [ "\$(cat \$f 2>/dev/null)" = broken ] && exit 1; exit 0 ;;
esac
FAKE
done
printf '#!/bin/sh\n' > "$R/etc/init.d/rcS"
printf '#!/bin/sh\nexit 0\n' > "$R/etc/init.d/vibe-ops"
chmod +x "$R"/etc/init.d/*
printf 'ID=poky\nVERSION_ID="5.0"\nPRETTY_NAME="Poky (Yocto Project Reference Distro) 5.0"\nBUILD_ID="20261124-1"\n' > "$R/etc/os-release"
echo '{"name":"demo-sdk", "version":"1"}' > "$R/etc/vibe-ops/sdk.json"

# ---- helpers ----
start() { # start MANAGER [EXTRA JSON MEMBERS]
	stop
	cat > "$T/config.json" <<CONFIG
{${2:+$2,}"root":"$R", "state_dir":"$S", "socket":"$SOCK", "manager":"$1", "overlay":false,
 "self_service":"vibe-ops", "folders":["/etc", "/usr"]}
CONFIG
	TZ=UTC PATH="${PATHX:-$T/bin:$PATH}" "$BIN" serve --config "$T/config.json" 2> "$T/daemon.err" &
	PID=$!
	i=0; while [ ! -S "$SOCK" ] && [ $i -lt 100 ]; do sleep 0.05; i=$((i + 1)); done
}
stop() { [ -n "$PID" ] && kill $PID 2>/dev/null && wait $PID 2>/dev/null; PID=; rm -f "$SOCK"; }
c() { OUT=$("$BIN" call --socket "$SOCK" "$@" 2>&1); RC=$?; }
cursor_of() { printf '%s' "$OUT" | sed 's/.*"cursor":"\([^"]*\)".*/\1/'; }
ok() { PASS=$((PASS + 1)); }
bad() { FAIL=$((FAIL + 1)); printf 'FAIL: %s\n      got: %s\n' "$1" "$OUT"; }
has() { case $OUT in *"$2"*) ok ;; *) bad "$1 (expected $2)" ;; esac; }
lacks() { case $OUT in *"$2"*) bad "$1 (unexpected $2)" ;; *) ok ;; esac; }
good() { [ $RC = 0 ] && ok || bad "$1 (exit $RC)"; }
err() { [ $RC = 1 ] && case $OUT in *"\"$2\""*) ok; return ;; esac; bad "$1 (expected $2)"; }
logged() { grep -qF -- "$2" "$FAKE_LOG" && ok || { OUT=$(cat "$FAKE_LOG"); bad "$1 (expected $2 in the fake log)"; }; }
not_logged() { grep -qF -- "$2" "$FAKE_LOG" && { OUT=$(cat "$FAKE_LOG"); bad "$1 ($2 in the fake log)"; } || ok; }
file_is() { [ "$(cat "$R/$2" 2>/dev/null)" = "$3" ] && ok || bad "$1 ($2 is not '$3')"; }
missing() { [ ! -e "$R/$2" ] && ok || bad "$1 ($2 exists)"; }

# ================= init.d =================
start initd
echo "-- describe"
c describe; good describe
has "os-release id" '"id":"poky"'
has "os-release version" '"version_id":"5.0"'
has "init system" '"init":"initd"'
has "folders" '"folders":["etc","usr"]'
has "roots" '"roots":["/"]'
has "build id" '"build_id":"20261124-1"'
has "services total" '"services_total":3'; has "no allowlist" '"services_allowlist":false'
has "enabled by default" '"enabled":true'
has "sdk passed through" '"name":"demo-sdk"'
has "init.d service listed" '"name":"sshd"'
lacks "rcS is not a service" '"rcS"'
has "not in a session" '"active":false'

echo "-- the example SDK descriptor is passed through"
cp "$(dirname "$0")/../examples/sdk.json" "$R/etc/vibe-ops/sdk.json"
c describe; has "example sdk name" '"name":"vibe-sdk-image-qemux86-64"'; has "example sdk packages" '"sdk_packages":"usr/share/vibe-sdk/packages.json"'
echo '{"name":"demo-sdk", "version":"1"}' > "$R/etc/vibe-ops/sdk.json"

echo "-- instructions for coding tools"
c describe; has "no instructions file" '"instructions":null'; lacks "not truncated" 'instructions_truncated'
printf '# Demo\nUse the SDK.\n' > "$R/etc/vibe-ops/AGENTS.md"
c describe; has "instructions text" '"instructions":"# Demo\nUse the SDK.\n"'; lacks "short file not truncated" 'instructions_truncated'
# 65535 ASCII bytes, then a 2-byte character that straddles the 64 KiB cap
{ head -c 65535 /dev/zero | tr '\0' a; printf '\303\251tail'; } > "$R/etc/vibe-ops/AGENTS.md"
c describe; has "long file is cut" '"instructions_truncated":true'; lacks "cut keeps whole characters" '\ufffd'; lacks "text after the cap is gone" 'tail'
printf 'other\n' > "$R/etc/vibe-ops/OTHER.md"
start initd '"instructions_file":"/etc/vibe-ops/OTHER.md"'
c describe; has "instructions_file key" '"instructions":"other\n"'
start initd
rm -f "$R/etc/vibe-ops/AGENTS.md" "$R/etc/vibe-ops/OTHER.md"

echo "-- reads work without a session, writes do not"
c ls '{"path":"."}'; good ls
has "root shows etc" '"name":"etc"'
lacks "root hides var" '"name":"var"'
c put '{"path":"etc/a.conf", "text":"x"}'; err "put without session" NOT_IN_DEVMODE
c rm '{"path":"etc/a.conf"}'; err "rm without session" NOT_IN_DEVMODE
c service_ctl '{"service":"sshd", "action":"stop"}'; err "ctl without session" NOT_IN_DEVMODE
c exec '{"argv":["echo", "hi"]}'; good exec; has "exec works without session" '"stdout":"hi\n"'

echo "-- devmode.enabled false, and an allowlist"
start initd '"devmode":{"enabled":false}, "services":["sshd"]'
c describe; has "describe says enabled false" '"enabled":false'; has "allowlist" '"services_allowlist":true'; has "total is the allowlist" '"services_total":1'
c begin; err "begin when off" NOT_ALLOWED
c put '{"path":"etc/a", "text":"x"}'; err "put when off" NOT_ALLOWED
c apply '{"ops":[]}'; err "apply when off" NOT_ALLOWED
c service_ctl '{"service":"sshd", "action":"stop"}'; err "service_ctl when off" NOT_ALLOWED
c ls '{"path":"etc"}'; good "reads work when off"
c exec '{"argv":["true"]}'; good "exec works when off"
start initd
for i in $(seq 1 70); do printf '#!/bin/sh\nexit 0\n' > "$R/etc/init.d/many$i"; chmod +x "$R/etc/init.d/many$i"; done
c describe; has "total counts past the cap" '"services_total":73'
[ "$(printf '%s' "$OUT" | grep -o '"state":"started"' | wc -l)" = 64 ] && ok || bad "describe lists at most 64"
rm -f "$R"/etc/init.d/many*

echo "-- begin"
c begin; good begin; has "begin" '"active":true'
c describe; has "describe sees the session" '"active":true'

echo "-- files"
c put '{"path":"etc/app/a.conf", "text":"hello\n", "mode":"0640"}'; good put
has "put size" '"size":6'
file_is "put wrote the file" etc/app/a.conf hello
c stat '{"path":"etc/app/a.conf"}'; has "stat mode" '"mode":"0640"'
has "stat type" '"type":"file"'
c get '{"path":"etc/app/a.conf"}'; good get
has "get text" '"text":"hello\n"'
has "get eof" '"eof":true'
c get '{"path":"etc/app/a.conf", "offset":2, "max":2}'; has "get slice" '"text":"ll"'
has "get not eof" '"eof":false'
c put '{"path":"etc/bin.dat", "base64":"AP8AAQ=="}'; good "put base64"
c get '{"path":"etc/bin.dat"}'; has "get binary as base64" '"base64":"AP8AAQ=="'
printf 'from a file' > "$T/src.txt"
c put "{\"path\":\"usr/lib/f.txt\", \"file\":\"$T/src.txt\"}"; good "put file"
file_is "put from a local file" usr/lib/f.txt "from a file"
c put '{"path":"etc/app/a.conf", "text":"again"}'; good "overwrite"
c stat '{"path":"etc/app/a.conf"}'; has "overwrite keeps the mode" '"mode":"0640"'
c put '{"path":"etc/x", "text":"a", "base64":"YQ=="}'; err "two sources" INVALID_ARGUMENT
c put '{"path":"etc/x"}'; err "no source" INVALID_ARGUMENT
c mkdir '{"path":"etc/d1/d2"}'; err "mkdir without parents" NOT_FOUND
c mkdir '{"path":"etc/d1/d2", "parents":true}'; good "mkdir parents"
OUT=$(stat -c %a "$R/etc/d1/d2"); [ "$OUT" = 755 ] && ok || bad "a made folder is 0755, not limited by the daemon's umask"
c put '{"path":"etc/newdir/f", "text":"x"}'; OUT=$(stat -c %a "$R/etc/newdir" "$R/etc/newdir/f" | tr '\n' ' '); [ "$OUT" = "755 644 " ] && ok || bad "put makes 0755 folders and 0644 files"
c ls '{"path":"etc"}'; has "ls lists" '"name":"d1"'
c rm '{"path":"etc/d1"}'; err "rm of a full dir" FAILED
c rm '{"path":"etc/d1", "recursive":true}'; good "rm recursive"
missing "rm recursive removed it" etc/d1
c rm '{"path":"etc/app/a.conf"}'; good rm
c rm '{"path":"etc/nothing"}'; err "rm missing" NOT_FOUND
c rm '{"path":"etc"}'; err "rm of a devmode folder" PERMISSION_DENIED

echo "-- path rules"
c get '{"path":"/etc/os-release"}'; err "absolute path" INVALID_PATH
c get '{"path":"etc/../var/log/messages"}'; err "dot dot" INVALID_PATH
c get '{"path":"var/log/messages"}'; err "outside the folders" INVALID_PATH
c put '{"path":"var/log/x", "text":"x"}'; err "write outside the folders" INVALID_PATH
c put '{"path":".", "text":"x"}'; err "write to the root" PERMISSION_DENIED
c get '{"path":"etc/os-release"}'; good "read in a folder"
echo secret > "$R/var/log/secret"
ln -s ../var/log "$R/etc/evil"
c get '{"path":"etc/evil/secret"}'; err "symlink out of the folders" INVALID_PATH
c put '{"path":"etc/evil/new", "text":"x"}'; err "write through a symlink" INVALID_PATH
missing "nothing written through the link" var/log/new
c get '{}'; err "missing path" INVALID_ARGUMENT
c nosuchop; err "unknown op" INVALID_ARGUMENT

echo "-- apply"
c apply '{"ops":[{"op":"put", "path":"etc/ap/one", "text":"1"}, {"op":"mkdir", "path":"etc/ap/dir"}, {"op":"put", "path":"etc/ap/dir/two", "text":"2"}], "restart":["sshd"]}'
good apply; has "apply results" '"results"'
file_is "apply put" etc/ap/dir/two 2
logged "apply restarted the service" "sshd restart"
has "apply reports the restart" '"restarted"'
c apply '{"ops":[{"op":"put", "path":"etc/ap/three", "text":"3"}, {"op":"rm", "path":"etc/ap/nothing"}, {"op":"put", "path":"etc/ap/four", "text":"4"}]}'
err "apply failure" NOT_FOUND; has "apply failure index" '"index":1'
file_is "ops before the failure stay" etc/ap/three 3
missing "ops after the failure do not run" etc/ap/four
c apply '{"ops":[{"op":"put", "path":"var/x", "text":"x"}]}'; has "apply path refusal index" '"index":0'
c apply '{"ops":[{"op":"bogus"}]}'; err "apply unknown op" INVALID_ARGUMENT
c apply '{"ops":[], "restart":["sshd", "nosuch"]}'; err "apply restart of a missing service" NOT_FOUND

echo "-- untar"
mkdir -p "$T/pack/etc/pk" "$T/pack2" "$T/pack3"
echo packed > "$T/pack/etc/pk/p.conf"
tar -C "$T/pack" -cf "$T/ok.tar" etc
c apply "{\"ops\":[{\"op\":\"untar\", \"file\":\"$T/ok.tar\"}]}"; good "untar"
file_is "untar extracted" etc/pk/p.conf packed
chmod 0755 "$R/etc"; mkdir -p "$T/modes/etc/mo"; chmod 0775 "$T/modes/etc"; echo m > "$T/modes/etc/mo/m"
tar -cf "$T/modes.tar" -C "$T/modes" etc
c apply "{\"ops\":[{\"op\":\"untar\", \"file\":\"$T/modes.tar\"}]}"; good "untar over an existing folder"
OUT=$(stat -c %a "$R/etc"); [ "$OUT" = 755 ] && ok || bad "untar keeps the mode of a folder that was already there"
echo up > "$T/pack2/up.txt"
tar -C "$T/pack2" -cf "$T/dots.tar" --transform 's,^,../,' up.txt
c apply "{\"ops\":[{\"op\":\"untar\", \"file\":\"$T/dots.tar\", \"dest\":\"etc\"}]}"; err "untar with .." INVALID_PATH
missing "escaping entry not extracted" up.txt
tar -P -cf "$T/abs.tar" "$T/pack2/up.txt" 2>/dev/null
c apply "{\"ops\":[{\"op\":\"untar\", \"file\":\"$T/abs.tar\"}]}"; err "untar with an absolute name" INVALID_PATH
mkdir -p "$T/pack3/var"; echo v > "$T/pack3/var/v"
tar -C "$T/pack3" -cf "$T/var.tar" var
c apply "{\"ops\":[{\"op\":\"untar\", \"file\":\"$T/var.tar\"}]}"; err "untar outside the folders" PERMISSION_DENIED
missing "outside entry not extracted" var/v
tar -C "$T/pack" -cf "$T/sub.tar" etc/pk
c apply "{\"ops\":[{\"op\":\"untar\", \"file\":\"$T/sub.tar\", \"dest\":\"usr\"}]}"; good "untar with dest"
file_is "untar under dest" usr/etc/pk/p.conf packed
c apply "{\"ops\":[{\"op\":\"untar\", \"file\":\"$T/nothing.tar\"}]}"; err "untar missing file" NOT_FOUND
mkfifo "$T/pack3/fifo"; tar -C "$T/pack3" -cf "$T/fifo.tar" fifo
c apply "{\"ops\":[{\"op\":\"untar\", \"file\":\"$T/fifo.tar\", \"dest\":\"etc\"}]}"; err "untar with a FIFO" INVALID_PATH

echo "-- mv, chmod, symlink, mode, owner, strip, missing_ok"
c apply '{"ops":[{"op":"put", "path":"etc/mv/a", "text":"moved"}, {"op":"mv", "from":"etc/mv/a", "to":"etc/mv/b"}]}'; good mv
file_is "mv moved the file" etc/mv/b moved; missing "mv removed the source" etc/mv/a
c apply '{"ops":[{"op":"mv", "from":"etc", "to":"etc/x"}]}'; err "mv of a folder itself" PERMISSION_DENIED
c apply '{"ops":[{"op":"mv", "from":"etc/mv/b", "to":"var/b"}]}'; err "mv out of the folders" INVALID_PATH
c apply '{"ops":[{"op":"mv", "from":"etc/mv/none", "to":"etc/mv/c"}]}'; err "mv of a missing path" NOT_FOUND
c apply '{"ops":[{"op":"mv", "from":"etc/mv/b"}]}'; err "mv without to" INVALID_ARGUMENT
c apply '{"ops":[{"op":"chmod", "path":"etc/mv/b", "mode":"0600"}]}'; good chmod
c stat '{"path":"etc/mv/b"}'; has "chmod changed the mode" '"mode":"0600"'
c apply '{"ops":[{"op":"chmod", "path":"etc/mv/b", "mode":"rw"}]}'; err "chmod with a bad mode" INVALID_ARGUMENT
c apply '{"ops":[{"op":"chmod", "path":"var/log", "mode":"0600"}]}'; err "chmod outside the folders" INVALID_PATH
c apply '{"ops":[{"op":"symlink", "path":"etc/mv/abs", "target":"/nowhere/at/all"}, {"op":"symlink", "path":"etc/mv/rel", "target":"../../var/log"}]}'; good symlink
c stat '{"path":"etc/mv/abs"}'; has "absolute target kept as given" '"target":"/nowhere/at/all"'; has "it is a link" '"type":"symlink"'
c stat '{"path":"etc/mv/rel"}'; has "relative target kept as given" '"target":"../../var/log"'
c apply '{"ops":[{"op":"symlink", "path":"var/x", "target":"etc"}]}'; err "symlink outside the folders" INVALID_PATH
c apply '{"ops":[{"op":"symlink", "path":"etc/mv/abs", "target":"x"}]}'; err "symlink over something" FAILED
c mkdir '{"path":"etc/mv/m", "mode":"0750"}'; good "mkdir with mode"
c stat '{"path":"etc/mv/m"}'; has "mkdir mode" '"mode":"0750"'
UID_=$(id -u); GID_=$(id -g)
c put "{\"path\":\"etc/mv/o\", \"text\":\"x\", \"uid\":$UID_, \"gid\":$GID_}"; good "put with owner"
c mkdir "{\"path\":\"etc/mv/od\", \"uid\":$UID_}"; good "mkdir with owner"
c apply "{\"ops\":[{\"op\":\"symlink\", \"path\":\"etc/mv/ol\", \"target\":\"o\", \"gid\":$GID_}]}"; good "symlink with owner"
c put '{"path":"etc/mv/o2", "text":"x", "uid":0}'; err "giving a file away needs root" PERMISSION_DENIED
c rm '{"path":"etc/mv/none", "missing_ok":true}'; good "rm missing_ok"
c rm '{"path":"etc/mv/none"}'; err "rm of a missing path" NOT_FOUND
mkdir -p "$T/sp/pkg/etc/sp"; echo stripped > "$T/sp/pkg/etc/sp/s.conf"
tar -C "$T/sp" -cf "$T/strip.tar" pkg; tar -C "$T/sp/pkg" -cf "$T/strip-dot.tar" ./etc
c apply "{\"ops\":[{\"op\":\"untar\", \"file\":\"$T/strip.tar\", \"strip\":1}]}"; good "untar with strip"
file_is "strip removed the first part" etc/sp/s.conf stripped
rm -r "$R/etc/sp"
c apply "{\"ops\":[{\"op\":\"untar\", \"file\":\"$T/strip-dot.tar\", \"strip\":1}]}"; good "strip counts the leading ./ as a part"
file_is "strip of ./etc" etc/sp/s.conf stripped
c apply "{\"ops\":[{\"op\":\"untar\", \"file\":\"$T/strip.tar\"}]}"; err "no strip: pkg lands outside" PERMISSION_DENIED
c apply "{\"ops\":[{\"op\":\"untar\", \"file\":\"$T/strip.tar\", \"strip\":9}]}"; err "strip over 8" INVALID_ARGUMENT
c apply "{\"ops\":[{\"op\":\"untar\", \"file\":\"$T/dots.tar\", \"dest\":\"etc\", \"strip\":1}]}"; err "strip does not hide .." INVALID_PATH

echo "-- origin, uid and gid in ls and stat"
c stat '{"path":"etc/mv/o"}'; has "stat uid" "\"uid\":$(id -u)"; has "stat gid" "\"gid\":$(id -g)"
has "not in the layer is the image" '"origin":"image"'
mkdir -p "$S/upper/etc/mv"; echo x > "$S/upper/etc/mv/o"
c stat '{"path":"etc/mv/o"}'; has "in the layer is changed" '"origin":"changed"'
c ls '{"path":"etc/mv"}'; has "ls origin changed" '"name":"o","type":"file","size":1,"mode":"0644","mtime"'; has "ls has uid" '"uid":'
has "ls origin of an entry not in the layer" '"origin":"image"'
c stat '{"path":"etc"}'; has "a devmode folder is the image" '"origin":"image"'
rm -r "$S/upper/etc/mv"

echo "-- tree"
mkdir -p "$R/etc/tr/sub"; echo one > "$R/etc/tr/one"; echo two > "$R/etc/tr/sub/two"; echo no > "$R/etc/tr/secret"; chmod 000 "$R/etc/tr/secret"
c tree "{\"path\":\"etc/tr\", \"file\":\"$T/tree.tar\"}"; good tree
has "tree entries" '"entries":4'; has "tree skipped" '"skipped":1'
[ "$(tar -tf "$T/tree.tar" | sort | tr '\n' ' ')" = "etc/tr/ etc/tr/one etc/tr/sub/ etc/tr/sub/two " ] && ok || bad "tree archive content"
has "tree size" "\"size\":$(wc -c < "$T/tree.tar")"
chmod 600 "$R/etc/tr/secret"
c tree "{\"path\":\"etc/tr/one\", \"file\":\"$T/tree1.tar\"}"; good "tree of one file"; has "no skips" '"skipped":0'
c tree "{\"path\":\".\", \"file\":\"$T/tree2.tar\"}"; err "tree of the root" INVALID_PATH
c tree "{\"path\":\"var/log\", \"file\":\"$T/tree2.tar\"}"; err "tree outside the folders" INVALID_PATH
c tree "{\"path\":\"etc/none\", \"file\":\"$T/tree2.tar\"}"; err "tree of a missing path" NOT_FOUND
c tree '{"path":"etc"}'; err "tree without file" INVALID_ARGUMENT
c tree "{\"path\":\"etc/tr\", \"file\":\"$T/nodir/x.tar\"}"; err "tree to an unwritable file" FAILED

echo "-- hash"
c hash '{"path":"etc/mv/o"}'; good hash
has "hash digest" '"sha256":"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"'; has "hash size" '"size":1'
logged "hash ran sha256sum on the file" "sha256sum $R/etc/mv/o"
c hash '{"path":"etc/mv"}'; err "hash of a folder" INVALID_PATH
c hash '{"path":"etc/none"}'; err "hash of a missing file" NOT_FOUND
c hash '{"path":"var/log/secret"}'; err "hash outside the folders" INVALID_PATH
mv "$T/bin/sha256sum" "$T/sha256sum.off"; PATHX=$T/bin start initd
c hash '{"path":"etc/mv/o"}'; err "hash without sha256sum" NOT_FOUND; has "says what is missing" 'sha256sum'
mv "$T/sha256sum.off" "$T/bin/sha256sum"; start initd; c begin

echo "-- services (init.d)"
c service_status; good "service_status"; has "all services" '"name":"lighttpd"'
c service_status '{"service":"sshd"}'; has "one service" '"state":"started"'
c service_status '{"service":"nosuch"}'; err "unknown service" NOT_FOUND
c service_status '{"service":"../etc/passwd"}'; err "bad service name" INVALID_ARGUMENT
c service_ctl '{"service":"sshd", "action":"stop"}'; good "stop"; has "stopped" '"state":"stopped"'
logged "stop ran the script" "sshd stop"
c service_status '{"service":"sshd"}'; has "status after stop" '"state":"stopped"'
c service_ctl '{"service":"sshd", "action":"start"}'; has "started" '"state":"started"'
echo broken > "$T/sd/sshd"; c service_status '{"service":"sshd"}'; has "other status codes stay unknown" '"state":"unknown"'; lacks "init.d has no details" 'sub_state'
echo up > "$T/sd/sshd"
c service_ctl '{"service":"sshd", "action":"reboot"}'; err "bad action" INVALID_ARGUMENT
c service_ctl '{"service":"vibe-ops", "action":"stop"}'; err "never stop itself" PERMISSION_DENIED
c service_ctl '{"service":"vibe-ops", "action":"restart"}'; err "never restart itself" PERMISSION_DENIED

echo "-- exec"
c exec '{"argv":["sh", "-c", "echo out; echo err >&2; exit 3"]}'; good exec
has "exit code" '"exit_code":3'; has "stdout" '"stdout":"out\n"'; has "stderr" '"stderr":"err\n"'
c exec '{"argv":["sh", "-c", "echo $FOO; pwd"], "env":{"FOO":"bar"}, "cwd":"/"}'; has "env and cwd" 'bar\n/\n'
c exec '{"argv":["cat"], "stdin":"from stdin"}'; has "stdin" '"stdout":"from stdin"'
c exec '{"argv":["cat"], "stdin_base64":"AP8AAQ=="}'; good "stdin_base64"; has "binary stdout as base64" '"stdout_base64":"AP8AAQ=="'; lacks "no text key then" '"stdout":'
c exec '{"argv":["cat"], "stdin_base64":"aGk="}'; has "text from base64 stdin" '"stdout":"hi"'
c exec '{"argv":["sh", "-c", "printf \"\\377\" >&2"]}'; has "binary stderr as base64" '"stderr_base64":"/w=="'; has "text stdout stays text" '"stdout":""'
c exec '{"argv":["cat"], "stdin":"a", "stdin_base64":"YQ=="}'; err "both stdins" INVALID_ARGUMENT
c exec '{"argv":["cat"], "stdin_base64":"!!"}'; err "bad base64 stdin" INVALID_ARGUMENT
c exec '{"argv":["sleep", "5"], "timeout_s":1}'; has "timeout" '"timed_out":true'
c exec '{"argv":["sh", "-c", "kill -9 $$"]}'; has "killed by a signal" '"signal":9'
c exec '{"argv":["no-such-program-xyz"]}'; err "missing program" NOT_FOUND
c exec '{"argv":[]}'; err "empty argv" INVALID_ARGUMENT
c exec '{"argv":["sh", "-c", "head -c 400000 /dev/zero | tr \\0 a"]}'; has "output is cut" '"stdout_truncated":true'

echo "-- logs (init.d, syslog file)"
cat > "$R/var/log/messages" <<LOG
Nov 24 10:00:00 dev sshd[12]: accepted key
Nov 24 10:00:01 dev kernel: something
Nov 24 10:00:02 dev lighttpd[7]: started
LOG
c logs '{"service":"sshd"}'; good logs
has "filtered by service" 'accepted key'; lacks "other services left out" 'lighttpd'
has "time of the line" "\"time\":\"$(date +%Y)-11-24T10:00:00.000000Z\""
has "service is the tag" '"service":"sshd"'
has "pid of the line" '"pid":12'
has "line cursor is the offset after it" "\"cursor\":\"$(stat -c %i "$R/var/log/messages"):$(printf 'Nov 24 10:00:00 dev sshd[12]: accepted key\n' | wc -c)\""
CUR=$(cursor_of)
c logs '{"tail":2}'; has "tail" 'started'; lacks "tail drops older lines" 'accepted'
echo "Nov 24 10:00:03 dev sshd[12]: closed" >> "$R/var/log/messages"
c logs "{\"service\":\"sshd\", \"cursor\":\"$CUR\"}"; has "cursor gives new lines" 'closed'; lacks "cursor skips old lines" 'accepted'
NEW=$(cursor_of)
c logs "{\"cursor\":\"$NEW\"}"; has "nothing new" '"lines":[]'
c logs '{"tail":0}'; err "bad tail" INVALID_ARGUMENT

echo "-- log line times and levels (syslog file)"
y=$(date +%Y); past=$(date -d '-40 days' '+%b %d'); future=$(date -d '+40 days' '+%b %d')
yf=$(date -d '+40 days' +%Y); [ "$yf" = "$y" ] && yf=$((y - 1)) || yf=$y
cat > "$R/var/log/messages" <<LOG
$past 01:02:03 dev user.warn app[5]: classic past
$future 01:02:03 dev daemon.err app: classic future
2023-11-14T22:13:20.123456+01:00 dev app[6]: rfc3339
2023/11/14 22:13:20.5 go style message
no time at all
LOG
c logs '{"tail":10}'; good "logs with times"
has "classic stamp in the past is this year" "\"time\":\"$(date -d '-40 days' +%Y)-$(date -d '-40 days' +%m-%d)T01:02:03.000000Z\""
has "classic stamp far ahead is last year" "\"time\":\"$yf-$(date -d '+40 days' +%m-%d)T01:02:03.000000Z\""
has "fac.lvl gives the level" '"level":"warning"'; has "fac.lvl err" '"level":"err"'
has "rfc3339 with sub-seconds and offset" '"time":"2023-11-14T21:13:20.123456Z"'
has "go style converted" '"time":"2023-11-14T22:13:20.500000Z"'
has "a line without a time still has one" '"text":"no time at all"'
c logs '{"service":"app", "tail":10}'; lacks "no tag, no match" 'no time at all'; has "tag with pid" '"pid":6'

echo "-- logs (init.d, logread)"
rm "$R/var/log/messages"
printf 'Nov 24 11:00:00 dev sshd[1]: one\nNov 24 11:00:01 dev sshd[1]: two\n' > "$T/logread.txt"
c logs '{"service":"sshd"}'; good "logread"; has "logread lines" 'two'
has "logread line cursor is a hash" '"cursor":"lr:'
CUR=$(cursor_of)
echo 'Nov 24 11:00:02 dev sshd[1]: three' >> "$T/logread.txt"
c logs "{\"cursor\":\"$CUR\"}"; has "logread cursor" 'three'; lacks "logread cursor skips old" 'two'
rm "$T/logread.txt"; c logs; err "no log source" FAILED

echo "-- reset and end (no overlay)"
mkdir -p "$S/upper/etc/systemd/system"; touch "$S/upper/etc/systemd/system/x.service"
c reset; good reset; has "reset stays in the session" '"active":true'
[ ! -e "$S/upper/etc/systemd/system/x.service" ] && ok || bad "reset dropped the layer"
c end '{"mode":"keep"}'; good "end keep"; has "keep stays active" '"active":true'
c end '{"mode":"later"}'; err "bad end mode" INVALID_ARGUMENT
c end '{"mode":"discard"}'; good "end discard"; has "discard ends it" '"active":false'
c end '{"mode":"discard"}'; err "end without session" NOT_IN_DEVMODE
c reset; err "reset without session" NOT_IN_DEVMODE
c describe; has "describe after end" '"active":false'

echo "-- discard stops added services and restarts changed ones (init.d)"
c begin
mkdir -p "$S/upper/etc/init.d" "$S/lower/etc/init.d"
cp "$R/etc/init.d/sshd" "$R/etc/init.d/added"; sed -i "s|/sd/sshd|/sd/added|; s|^echo \"sshd|echo \"added|" "$R/etc/init.d/added"
touch "$S/upper/etc/init.d/added" "$S/upper/etc/init.d/lighttpd" "$S/lower/etc/init.d/lighttpd"
: > "$FAKE_LOG"
c end '{"mode":"discard"}'; good "end discard with init.d changes"
has "added script stopped" '"stopped":["added"]'; has "changed script restarted" '"restarted":["lighttpd"]'
logged "stop ran the script" "added stop"; logged "restart ran the script" "lighttpd restart"
not_logged "unchanged script left alone" "sshd stop"
rm "$R/etc/init.d/added"
c begin; c reset; good "reset"; lacks "nothing to settle" '"stopped"'; lacks "nothing restarted" '"restarted"'
c end '{"mode":"discard"}'

echo "-- the session survives a daemon restart"
c begin; start initd; c describe; has "session after restart" '"active":true'
c end '{"mode":"discard"}'

echo "-- a reboot returns to the unchanged system"
# test-mounted stands for "overlays mounted"; removing it simulates a reboot
c begin; c put '{"path":"etc/kept.conf", "text":"kept"}'
stop; rm -f "$S/test-mounted"; start initd
c describe; has "after a reboot no session" '"active":false'
has "after a reboot changes are saved" '"saved":true'
c put '{"path":"etc/x", "text":"x"}'; err "after a reboot writes need begin" NOT_IN_DEVMODE
c begin '{"resume":true}'; good "begin resume"; has "resume is active" '"active":true'
c describe; has "resumed session is not saved-only" '"saved":false'
file_is "resume keeps the file" etc/kept.conf kept
c end '{"mode":"discard"}'
c describe; has "discard leaves nothing saved" '"saved":false'
c begin; rm -f "$S/test-mounted"
c begin; good "begin after a reboot"
[ ! -e "$S/upper/etc/kept.conf" ] && ok || bad "begin without resume deletes the kept changes"
c end '{"mode":"discard"}'
c begin '{"resume":true}'; good "resume with nothing saved"; has "resume starts clean" '"active":true'
c end '{"mode":"discard"}'

# ================= systemd =================
start systemd
: > "$FAKE_LOG"
echo "-- systemd"
c describe; good describe; has "systemd init" '"init":"systemd"'
has "systemd services" '"name":"sshd.service"'; lacks "templates are not services" 'getty@'
has "systemd state" '"state":"stopped"'
not_logged "describe takes states from list-units, not one show per service" "systemctl show"
c service_status '{"service":"sshd"}'; has "status adds .service" '"name":"sshd"'; has "status state" '"state":"started"'
c service_status '{"service":"nosuch"}'; err "unknown unit" NOT_FOUND
c service_status '{"service":"sshd"}'
has "systemd description" '"description":"Fake sshd.service"'; has "systemd sub state" '"sub_state":"running"'
has "systemd main pid" '"main_pid":321'; has "systemd restarts" '"n_restarts":2'
has "systemd since" '"since":"Mon 2026-11-23 10:00:00 UTC"'
c service_status '{"service":"nginx"}'; lacks "no since for a stopped unit" '"since"'
echo failed > "$T/sd/nginx.service"; c service_status '{"service":"nginx"}'; has "failed state" '"state":"failed"'
echo inactive > "$T/sd/nginx.service"
c begin; good begin
c service_ctl '{"service":"nginx", "action":"start"}'; good "start"; has "unit started" '"state":"started"'
logged "start ran systemctl" "systemctl start nginx.service"
c service_ctl '{"service":"vibe-ops", "action":"stop"}'; err "never stop itself" PERMISSION_DENIED
: > "$FAKE_LOG"
c apply '{"ops":[{"op":"put", "path":"etc/systemd/system/my.service", "text":"[Service]\n"}], "restart":["my"]}'; good "apply with a unit file"
reload=$(grep -n daemon-reload "$FAKE_LOG" | head -1 | cut -d: -f1)
restart=$(grep -n 'restart my.service' "$FAKE_LOG" | head -1 | cut -d: -f1)
[ -n "$reload" ] && [ -n "$restart" ] && [ "$reload" -lt "$restart" ] && ok || { OUT=$(cat "$FAKE_LOG"); bad "daemon-reload comes before the restart"; }
: > "$FAKE_LOG"
c apply '{"ops":[{"op":"put", "path":"etc/plain.conf", "text":"x"}], "restart":["my"]}'
not_logged "no reload without a unit change" daemon-reload
: > "$FAKE_LOG"
mkdir -p "$S/upper/etc/systemd/system"; touch "$S/upper/etc/systemd/system/gone.service"
c reset; good "reset"; logged "reset reloads when a unit changed" "systemctl daemon-reload"
: > "$FAKE_LOG"
c reset; not_logged "no reload when no unit changed" daemon-reload
mkdir -p "$S/upper/usr/lib/systemd/system"; touch "$S/upper/usr/lib/systemd/system/gone.service"
c end '{"mode":"discard"}'; good "end"; logged "discard reloads when a unit changed" "systemctl daemon-reload"

echo "-- discard stops added services and restarts changed ones (systemd)"
U=etc/systemd/system
mkdir -p "$S/lower/$U"; touch "$S/lower/$U/chg.service"
c begin
settle() { mkdir -p "$S/upper/$U"; touch "$S/upper/$U/new.service" "$S/upper/$U/chg.service" "$S/upper/$U/vibe-ops.service"; echo active > "$T/sd/new.service"; echo active > "$T/sd/chg.service"; : > "$FAKE_LOG"; }
settle; c reset; good "reset"
has "reset stops the added unit" '"stopped":["new.service"]'; has "reset restarts the changed unit" '"restarted":["chg.service"]'
logged "stop ran systemctl" "systemctl stop new.service"; logged "restart ran systemctl" "systemctl restart chg.service"
not_logged "own service not stopped" "stop vibe-ops.service"; not_logged "own service not restarted" "restart vibe-ops.service"
reload=$(grep -n daemon-reload "$FAKE_LOG" | head -1 | cut -d: -f1)
restart=$(grep -n 'restart chg.service' "$FAKE_LOG" | head -1 | cut -d: -f1)
[ -n "$reload" ] && [ -n "$restart" ] && [ "$reload" -lt "$restart" ] && ok || { OUT=$(cat "$FAKE_LOG"); bad "restart comes after daemon-reload"; }
settle; echo inactive > "$T/sd/new.service"; echo inactive > "$T/sd/chg.service"; : > "$FAKE_LOG"
c reset; good "reset with stopped units"; lacks "stopped units are not listed" '"stopped"'; not_logged "stopped changed unit not started" "restart chg.service"
settle; c end '{"mode":"discard"}'; good "end"; has "end reports stopped" '"stopped":["new.service"]'; has "end reports restarted" '"restarted":["chg.service"]'

echo "-- logs (systemd)"
cat > "$T/journal.txt" <<JOURNAL
{"__CURSOR":"s1","__REALTIME_TIMESTAMP":"1700000000000000","PRIORITY":"6","MESSAGE":"first"}
{"__CURSOR":"s2","__REALTIME_TIMESTAMP":"1700000001000000","PRIORITY":"3","MESSAGE":"second","_SYSTEMD_UNIT":"sshd.service","_PID":"42","_SOURCE_REALTIME_TIMESTAMP":"1700000001123456"}
JOURNAL
c logs '{"service":"sshd", "tail":10}'; good logs
has "journal text" '"text":"second"'; has "journal level" '"level":"err"'
has "journal time" '"time":"2023-11-14T22:13:20.000000Z"'
has "journal source time wins" '"time":"2023-11-14T22:13:21.123456Z"'
has "journal service" '"service":"sshd.service"'; has "journal pid" '"pid":42'
has "journal line cursor" '"cursor":"s1"'; has "journal cursor" '"cursor":"s2"'
logged "journalctl got the unit" "-u sshd.service"
echo '{"__CURSOR":"s3","__REALTIME_TIMESTAMP":"1700000002000000","PRIORITY":"6","MESSAGE":"third"}' >> "$T/journal.txt"
c logs '{"cursor":"s2"}'; has "journal cursor gives new lines" '"text":"third"'; lacks "journal cursor skips old" 'second'
has "journal new cursor" '"cursor":"s3"'
c logs '{"cursor":"s3"}'; has "journal nothing new keeps the cursor" '"cursor":"s3"'

stop
echo "passed: $PASS, failed: $FAIL"
[ $FAIL = 0 ]

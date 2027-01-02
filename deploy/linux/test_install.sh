#!/bin/bash
# Installs VALID on this machine, crashes, stops, updates and removes it, and
# checks that every start reads the same as a run by hand. For GitHub's checks
# and a throw-away container: it ends with VALID removed.
#
#   sudo deploy/linux/test_install.sh [build/cpp/valid]
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../.." && pwd)
binary=${1:-$repo/build/cpp/valid}
config=$repo/config/valid.st2110-loop.example.json
page=http://127.0.0.1:8080/api/status
[ ! -e /opt/valid ] || { echo "VALID is installed here: not touching it"; exit 1; }
# It removes the service's user at the end: never on a PC where that is somebody's account.
for name in valid valid-service; do
    ! id "$name" >/dev/null 2>&1 || { echo "this PC has an account '$name': not touching it"; exit 1; }
done
work=$(mktemp -d)

fail() { echo "FAIL: $*"; journalctl -u valid.service -n 40 --no-pager || true; exit 1; }
main_pid() { systemctl show -P MainPID valid.service; }

# Waits until all 16 channels are LOCKED, prints their mean raw reading in ms
# and holds each channel to the run by hand, within 0.05 ms.
readings() {
    local what=$1 since=$SECONDS
    while ! curl -s --max-time 2 "$page" > "$work/now.json" || ! python3 - "$work" "$what" <<'P'
import json, sys
work, what = sys.argv[1:]
try: ch = json.load(open(work + "/now.json"))["channels"]
except Exception: sys.exit(1)
if len(ch) != 16 or any(c["status"] != "LOCKED" or c["raw_ms"] is None for c in ch): sys.exit(1)
now = [c["raw_ms"] for c in ch]
if what == "by hand": json.dump(now, open(work + "/ref.json", "w"))
worst = max(abs(a - b) for a, b in zip(now, json.load(open(work + "/ref.json"))))
print(f"{what}: 16 channels LOCKED, mean {sum(now) / 16:+.4f} ms, at most {worst:.4f} ms from the run by hand")
if worst > 0.05: print("READS DIFFERENTLY"); open(work + "/bad", "w")
P
    do
        [ $((SECONDS - since)) -lt 120 ] || fail "$what: not LOCKED after 120 s"
        sleep 1
    done
    [ ! -e "$work/bad" ] || fail "$what: another reading"
}

# Another process than $1 answers on the page within 30 s.
comes_back() {
    for _ in $(seq 60); do
        sleep 0.5
        [ "$(main_pid)" != 0 ] && [ "$(main_pid)" != "$1" ] && curl -s --max-time 1 "$page" >/dev/null && return 0
    done
    fail "did not come back after $2"
}

cp -r "$repo/config" "$repo/docs" "$work/"   # its logs and settings stay out of the repository
mkdir -p "$work/run"; mv "$work/config" "$work/docs" "$work/run/"
"$binary" run --config "$work/run/config/$(basename "$config")" >/dev/null 2>"$work/hand.txt" & hand=$!
readings "by hand"
kill "$hand"; wait "$hand" || fail "the run by hand did not end cleanly"

! "$here/install.sh" --binary "$binary" 2>/dev/null || fail "installed without a configuration"
[ ! -e /opt/valid ] || fail "a refused install left something behind"
"$here/install.sh" --binary "$binary" --config "$config"
systemctl is-enabled -q valid.service || fail "not started at boot"
readings "installed"
[ "$(ps -o user= -p "$(main_pid)")" = valid ] || fail "does not run as its own user"

# A second copy, by another user, is refused before it touches anything.
second=$(mktemp -d)
cp "$config" "$second/valid.json"; chmod -R a+rX "$second"
pid=$(main_pid)
code=0; timeout 20 setpriv --reuid=65534 --regid=65534 --clear-groups /opt/valid/valid run --config "$second/valid.json" >/dev/null 2>"$second/err.txt" || code=$?
[ "$code" = 3 ] && grep -q "already running" "$second/err.txt" || fail "a second copy: exit $code, $(cat "$second/err.txt")"
[ "$(main_pid)" = "$pid" ] || fail "a refused second copy disturbed the service"
readings "after a refused second copy"

for signal in KILL SEGV TERM; do   # TERM ends it with code 0: still not a stop
    pid=$(main_pid)
    kill -$signal "$pid"
    comes_back "$pid" "$signal"
done
readings "after three crashes"

systemctl stop valid.service
[ "$(systemctl show -P Result valid.service)" = success ] || fail "did not stop cleanly"
sleep 8
[ "$(main_pid)" = 0 ] || fail "came back after a stop"

# With a copy by hand in its place the service waits, and takes over when that one is killed.
"$binary" run --config "$work/run/config/$(basename "$config")" >/dev/null 2>"$work/hand.txt" & hand=$!
readings "by hand again"
systemctl start valid.service
sleep 8
[ "$(systemctl show -P ExecMainStatus valid.service)" = 3 ] || fail "the service was not refused beside a copy by hand"
kill -0 "$hand" || fail "the service disturbed the copy by hand"
kill -KILL "$hand"; wait "$hand" || true
comes_back 0 "the copy by hand was killed"
readings "after the copy by hand"
systemctl stop valid.service

# A setting made on the page, and this machine's own service setting, survive an update.
echo '{"1": "kept"}' > /opt/valid/config/kept.json
mkdir -p /etc/systemd/system/valid.service.d
printf '[Service]\nRestartSec=2\n' > /etc/systemd/system/valid.service.d/override.conf
cp "$binary" "$work/newer"; echo >> "$work/newer"
"$here/install.sh" --binary "$work/newer"
[ -f /opt/valid/config/kept.json ] || fail "the update lost a setting"
cmp -s /opt/valid/valid.previous "$binary" || fail "the update did not keep the previous program"
[ "$(systemctl show -P RestartUSec valid.service)" = 2s ] || fail "the update lost the service setting"
readings "after an update"

# A configuration that cannot work is reported by the installer.
echo '{ "input": ' > "$work/broken.json"
! "$here/install.sh" --config "$work/broken.json" --binary "$binary" || fail "a broken configuration passed"
cmp -s /opt/valid/config/valid.json.previous "$config" || fail "the configuration before was not kept"
"$here/install.sh" --config /opt/valid/config/valid.json.previous --binary "$binary"

"$here/install.sh" --remove
[ "$(systemctl is-active valid.service || true)" != active ] || fail "still running after --remove"
[ -f /opt/valid/config/valid.json ] || fail "--remove took the configuration"
[ "$(systemctl is-enabled suspend.target || true)" != masked ] || fail "--remove left suspend off"
rm -rf /opt/valid /etc/systemd/system/valid.service.d
userdel valid

# Where a person signs in as `valid`, VALID runs under another user.
useradd --create-home --groups sudo valid
"$here/install.sh" --binary "$binary" --config "$config"
[ "$(ps -o user:20= -p "$(main_pid)" | tr -d ' ')" = valid-service ] || fail "runs as the person's account"
[ "$(stat -c %U /opt/valid/config/valid.json)" = valid-service ] || fail "the configuration is not the service's"
readings "beside an account called valid"
"$here/install.sh" --remove
id valid >/dev/null && [ -d /home/valid ] || fail "--remove touched the person's account"
rm -rf /opt/valid
userdel valid-service
userdel --remove valid 2>/dev/null
systemctl daemon-reload
echo PASS

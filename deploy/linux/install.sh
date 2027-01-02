#!/bin/bash
# Installs VALID in /opt/valid and starts it at every boot (Ubuntu 24.04).
# Run it again to put in a newer build: configuration, page settings and logs stay.
#
#   sudo deploy/linux/install.sh [--binary build/cpp/valid] [--config my.json]
#   sudo deploy/linux/install.sh --remove     (keeps /opt/valid)
set -euo pipefail
umask 022

here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../.." && pwd)
dir=/opt/valid
unit=/etc/systemd/system/valid.service
needrestart=/etc/needrestart/conf.d/valid.conf
sleep_targets=(sleep.target suspend.target hibernate.target hybrid-sleep.target)
binary=$repo/build/cpp/valid
config=
remove=

die() { echo "install.sh: $*" >&2; exit 1; }

while [ $# -gt 0 ]; do
    case $1 in
        --binary) [ $# -ge 2 ] || die "--binary needs a file"; binary=$2; shift 2 ;;
        --config) [ $# -ge 2 ] || die "--config needs a file"; config=$2; shift 2 ;;
        --remove) remove=1; shift ;;
        *) die "unknown argument '$1'" ;;
    esac
done
[ "$(id -u)" = 0 ] || die "run it with sudo"

if [ -n "$remove" ]; then
    systemctl disable --now valid.service || true
    rm -f "$unit" "$unit.d/card.conf" "$needrestart"
    rmdir "$unit.d" 2>/dev/null || true
    systemctl daemon-reload
    if [ -f "$dir/.sleep-masked" ]; then
        # shellcheck disable=SC2046  # one name per word
        systemctl unmask $(cat "$dir/.sleep-masked")
        rm -f "$dir/.sleep-masked"
    fi
    echo "VALID no longer starts at boot. $dir (configuration and logs) is still there."
    exit 0
fi

# The service has a user of its own. Where a person signs in as `valid`, it must
# not be that account: it can use sudo and read the home folder.
user=valid
uid=$(id -u valid 2>/dev/null || true)
[ -z "$uid" ] || [ "$uid" -lt 1000 ] || user=valid-service

# Everything that can be wrong is checked before anything is changed.
[ -f "$binary" ] || die "no program at $binary: build it first (INSTALL.md), or give --binary"
"$binary" version >/dev/null || die "$binary does not run on this machine"
[ -z "$config" ] || [ -f "$config" ] || die "no configuration at $config"
[ -n "$config" ] || [ -f "$dir/config/valid.json" ] || die "the first install needs --config <file.json>"

getent passwd "$user" >/dev/null || useradd --system --user-group --home-dir "$dir" --no-create-home --shell /usr/sbin/nologin "$user"
install -d "$dir" "$dir/docs"
# The page's settings are saved beside the configuration, so VALID writes there.
install -d -o "$user" -g "$user" "$dir/config" "$dir/logs" "$dir/fonts"
rm -rf "$dir/docs/profiles.new"
cp -r "$repo/docs/profiles" "$dir/docs/profiles.new"
chmod -R u=rwX,go=rX "$dir/docs/profiles.new"
rm -rf "$dir/docs/profiles"
mv "$dir/docs/profiles.new" "$dir/docs/profiles"
if [ -n "$config" ] && ! [ "$config" -ef "$dir/config/valid.json" ]; then
    # Copied first: it can be valid.json.previous itself.
    install -o "$user" -g "$user" -m 640 "$config" "$dir/config/valid.json.new"
    [ ! -f "$dir/config/valid.json" ] || mv "$dir/config/valid.json" "$dir/config/valid.json.previous"
    mv "$dir/config/valid.json.new" "$dir/config/valid.json"
fi
# Moved into place, so a running VALID keeps its own file until it is restarted.
install -m 755 "$binary" "$dir/valid.new"
[ ! -f "$dir/valid" ] || cmp -s "$dir/valid" "$dir/valid.new" || mv "$dir/valid" "$dir/valid.previous"
mv "$dir/valid.new" "$dir/valid"
sed "s/^\(User\|Group\)=valid$/\1=$user/" "$here/valid.service" > "$unit.new"
chmod 644 "$unit.new"
mv "$unit.new" "$unit"
# The network card needs memory of its own, and its ports. Left in place once there: the
# page can name the ports too.
if [ -n "$("$dir/valid" card-ports --config "$dir/config/valid.json" 2>/dev/null || true)" ]; then
    install -d "$dir/card" "$unit.d"
    install -m 755 "$here/card/ports.sh" "$dir/card/ports.sh"
    sed "s/=valid$/=$user/" "$here/card/card.conf" > "$unit.d/card.conf"
    chmod 644 "$unit.d/card.conf"
fi

# Ubuntu Desktop can suspend a PC nobody is signed in to.
to_mask=()
for t in "${sleep_targets[@]}"; do
    [ "$(systemctl is-enabled "$t" 2>/dev/null || true)" = masked ] || to_mask+=("$t")
done
if [ ${#to_mask[@]} -gt 0 ]; then
    systemctl mask "${to_mask[@]}"
    echo "${to_mask[@]}" >> "$dir/.sleep-masked"
fi
# Ubuntu's automatic updates restart services that use an updated library:
# not this one, in the middle of a measurement.
install -d "$(dirname "$needrestart")"
echo '$nrconf{override_rc}{qr(^valid\.service$)} = 0;' > "$needrestart"

grep -q '"log"' "$dir/config/valid.json" || echo "NOTE: the configuration has no \"log\", so no readings are kept on disk."

systemctl daemon-reload
systemctl enable valid.service
systemctl reset-failed valid.service 2>/dev/null || true   # counts restarts from here
systemctl restart valid.service
echo "Started. Checking for 10 s that it stays up..."
sleep 10
if ! systemctl is-active -q valid.service || [ "$(systemctl show -P NRestarts valid.service)" != 0 ]; then
    journalctl -u valid.service -n 20 --no-pager -o cat || true
    die "VALID does not stay up; its messages are above. systemd keeps trying every few seconds"
fi
journalctl -u valid.service -n 20 --no-pager -o cat | grep 'web UI at' | tail -1 || true
echo "VALID runs, and starts at every boot."

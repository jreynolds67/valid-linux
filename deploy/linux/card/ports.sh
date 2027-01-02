#!/bin/bash
# Hands the network card's ports to VALID, and keeps memory for the packets: huge
# pages, and the driver vfio-pci in place of Linux's own. valid.service runs it as
# root before each start (card.conf). By hand:
#
#   sudo /opt/valid/card/ports.sh             the ports in VALID's settings
#   sudo /opt/valid/card/ports.sh --release   gives them back to Linux
#
# A port that Linux itself uses (an address, the way to other networks) is refused:
# it could be the one this machine is reached by.
#
# NOT TRIED ON A CARD YET.
set -euo pipefail
sys=${VALID_SYS:-/sys}
pages=${VALID_HUGE_PAGES:-2048}          # of 2 MB. To be set by what the card shows
owner=${VALID_USER:-valid}
valid=${VALID_BINARY:-/opt/valid/valid}
config=${VALID_CONFIG:-/opt/valid/config/valid.json}
say() { echo "ports.sh: $*" >&2; }

list=$("$valid" card-ports --config "$config")
[ -n "$list" ] || exit 0
failed=0

if [ "${1:-}" = --release ]; then
    for port in $list; do
        # Only one that VALID has: Linux may be using the others.
        [ "$(basename "$(readlink "$sys/bus/pci/devices/$port/driver" || true)")" = vfio-pci ] || continue
        echo "$port" > "$sys/bus/pci/devices/$port/driver/unbind"
        echo > "$sys/bus/pci/devices/$port/driver_override"
        echo "$port" > "$sys/bus/pci/drivers_probe"
        say "$port is Linux's again"
    done
    exit 0
fi

nr=$sys/kernel/mm/hugepages/hugepages-2048kB/nr_hugepages
if [ "$(cat "$nr")" -lt "$pages" ]; then
    echo "$pages" > "$nr"
    [ "$(cat "$nr")" -ge "$pages" ] || say "only $(cat "$nr") of $pages huge pages: too little memory is free in one piece. A restart of the machine helps"
fi
if [ -z "$(ls -A "$sys/kernel/iommu_groups" 2>/dev/null)" ]; then
    say "the IOMMU is off: turn on VT-d in the BIOS, and see README.md (deploy/linux/card) for the kernel's setting"
    exit 1
fi
[ -n "${VALID_SYS:-}" ] || modprobe vfio-pci

for port in $list; do
    dev=$sys/bus/pci/devices/$port
    [ -e "$dev" ] || { say "there is no device $port"; failed=1; continue; }
    [ "$(cat "$dev/class")" = 0x020000 ] || { say "$port is not a network port"; failed=1; continue; }
    if [ "$(basename "$(readlink "$dev/driver" || true)")" != vfio-pci ]; then
        used=
        for net in "$dev"/net/*; do
            [ -e "$net" ] || continue
            name=$(basename "$net")
            [ -z "$(ip -o addr show dev "$name" scope global)$(ip -o route show default dev "$name")" ] && [ ! -e "$net/master" ] || used=$name
        done
        if [ -n "$used" ]; then
            say "$port is in use by Linux as $used, which has an address or is part of another interface: not taken. If it is VALID's, take the address off in Ubuntu's network settings"
            failed=1
            continue
        fi
        echo vfio-pci > "$dev/driver_override"
        [ ! -e "$dev/driver" ] || echo "$port" > "$dev/driver/unbind"
        echo "$port" > "$sys/bus/pci/drivers_probe"
        say "$port is VALID's now"
    fi
    group=$(basename "$(readlink "$dev/iommu_group")")
    [ -n "${VALID_SYS:-}" ] || chown "$owner" "/dev/vfio/$group"
done
exit $failed

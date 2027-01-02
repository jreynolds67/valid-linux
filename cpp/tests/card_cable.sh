#!/bin/sh
# Two network ports of Linux joined by a cable of software, for tests/test_card.cpp.
# As root: card_cable.sh up | down
set -e
case "$1" in
up)
    ip link show valid0 >/dev/null 2>&1 || ip link add valid0 type veth peer name valid1
    ip addr replace 10.77.0.1/24 dev valid0
    ip addr replace 10.77.0.2/24 dev valid1
    for i in valid0 valid1; do
        ip link set $i up mtu 1500
        ethtool -K $i gro off gso off tso off tx off rx off >/dev/null 2>&1 || true
        # Both ends are this machine: else each drops what has the other's address.
        sysctl -qw net.ipv4.conf.$i.accept_local=1 net.ipv4.conf.$i.rp_filter=0
    done
    sysctl -qw net.ipv4.conf.all.rp_filter=0
    [ "$(cat /proc/sys/vm/nr_hugepages)" -ge 1024 ] || sysctl -qw vm.nr_hugepages=1500
    mkdir -p /dev/hugepages
    mountpoint -q /dev/hugepages || mount -t hugetlbfs none /dev/hugepages
    ;;
down) ip link del valid0 ;;
*) echo "usage: $0 up | down" >&2; exit 2 ;;
esac

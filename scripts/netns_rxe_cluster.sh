#!/usr/bin/env bash
# =============================================================================
# Adder — Off-Hot-Path 4-Node Network Namespace + Soft-RoCE (rdma_rxe) Cluster
# File: scripts/netns_rxe_cluster.sh
#
# Usage:
#   sudo ./scripts/netns_rxe_cluster.sh setup [--nodes 4] [--mtu 1500]
#   sudo ./scripts/netns_rxe_cluster.sh teardown [--nodes 4]
#   sudo ./scripts/netns_rxe_cluster.sh status [--nodes 4]
#   sudo ./scripts/netns_rxe_cluster.sh exec <rank> <command...>
#
# -----------------------------------------------------------------------------
# ARCHITECTURAL RATIONALE: WHY ISOLATED NETWORK NAMESPACES ARE MANDATORY
# FOR D2, D3 (tc netem), AND D4 (eBPF/XDP In-Network Aggregation)
# -----------------------------------------------------------------------------
# When multiple RDMA ranks run inside the default (root) network namespace and
# communicate over a single Soft-RoCE instance (e.g. rxe0 on 192.168.137.2 or
# 127.0.0.1), the Linux kernel's Soft-RoCE driver (drivers/infiniband/sw/rxe)
# checks whether the destination IPv4/IPv6 address resolves to a local netdev
# inside the same netns (`rxe_send()` -> `RXE_LOOPBACK_MASK`).
#
# When `RXE_LOOPBACK_MASK` is set:
#   1. The kernel short-circuits the packet directly through `rxe_loopback(skb)`
#      into `rxe_rcv(skb)` in kernel memory.
#   2. It COMPLETELY BYPASSES `ip_local_out()` and `dev_queue_xmit()`.
#   3. As a result, `tc qdisc netem` (egress delay/jitter/loss rules for D3)
#      and `XDP` ingress hooks (`xdp_agg.bpf.o` for D4) NEVER FIRE!
#
# By isolating each rank r in its own network namespace (`adder_ns0`..`adder_ns3`)
# with a dedicated veth interface (`veth<r>` <-> `veth<r>_br` attached to a root
# Linux bridge `adder_br0`) and binding a per-namespace Soft-RoCE instance
# (`rxe_ns<r>` on `veth<r>`), every RoCEv2 UDP/4791 packet must traverse:
#   rxe_ns<src> -> dev_queue_xmit(veth<src>) [tc netem fires here!]
#               -> veth<src>_br [XDP ingress hook fires here!]
#               -> adder_br0 -> veth<dst>_br -> veth<dst> -> rxe_ns<dst>
# =============================================================================

set -euo pipefail

BRIDGE_NAME="adder_br0"
SUBNET_PREFIX="10.200.0"
BRIDGE_IP="${SUBNET_PREFIX}.1"
BASE_HOST_OCTET=10   # Rank r gets 10.200.0.$((10 + r))
NUM_NODES=4
NETDEV_MTU=1500      # 1500B Ethernet MTU -> 1024B active RoCE MTU (4200 -> 4096B)

usage() {
    cat <<EOF
Usage: sudo $0 <command> [options]

Commands:
  setup [--nodes N] [--mtu BYTES]   Create N isolated netns + veth + bridge + Soft-RoCE links
  teardown [--nodes N]              Idempotently remove all adder_ns* namespaces, rxe_ns*, and bridge
  status [--nodes N]                Display namespace IPs, RDMA link states, active MTUs, and qdiscs
  exec <rank> <cmd...>              Execute a command inside adder_ns<rank>

Options:
  --nodes <N>       Number of isolated nodes to provision (default: 4, max: 16)
  --mtu <BYTES>     Ethernet MTU on bridge and veth pairs (default: 1500 -> 1024B RoCE MTU;
                    use 4200 or 9000 for 4096B RoCE active MTU)

Address Mapping:
  Bridge (${BRIDGE_NAME}): ${BRIDGE_IP}/24
  Rank r (adder_ns<r>):   veth<r> -> ${SUBNET_PREFIX}.$((BASE_HOST_OCTET))..${SUBNET_PREFIX}.$((BASE_HOST_OCTET + NUM_NODES - 1))/24
  RDMA Device in Rank r:  rxe_ns<r> (bound to veth<r>, GID index 1 = RoCEv2 IPv4-mapped)
EOF
}

require_root() {
    if [[ "${EUID}" -ne 0 ]]; then
        echo "[ERROR] $0 requires root privileges (use sudo)." >&2
        exit 1
    fi
}

parse_common_flags() {
    while [[ $# -gt 0 ]]; do
        case "$1" in
            --nodes)
                NUM_NODES="$2"
                shift 2
                ;;
            --mtu)
                NETDEV_MTU="$2"
                shift 2
                ;;
            -h|--help)
                usage
                exit 0
                ;;
            *)
                echo "[ERROR] Unknown option: $1" >&2
                usage
                exit 1
                ;;
        esac
    done
}

rank_ip() {
    local rank="$1"
    echo "${SUBNET_PREFIX}.$((BASE_HOST_OCTET + rank))"
}

do_teardown() {
    require_root
    echo "[Teardown] Cleaning up Adder netns + Soft-RoCE cluster (nodes=${NUM_NODES})..."

    # Remove per-namespace Soft-RoCE devices and network namespaces
    for ((r = 0; r < 16; r++)); do
        local ns="adder_ns${r}"
        local rxe="rxe_ns${r}"
        local veth_br="veth${r}_br"

        if ip netns list | grep -qw "^${ns}"; then
            ip netns exec "${ns}" rdma link delete "${rxe}" 2>/dev/null || true
            ip netns delete "${ns}" 2>/dev/null || true
            echo "  - Removed namespace ${ns} and RDMA device ${rxe}"
        fi

        if ip link show "${veth_br}" >/dev/null 2>&1; then
            ip link delete "${veth_br}" 2>/dev/null || true
        fi
    done

    # Remove root bridge if present
    if ip link show "${BRIDGE_NAME}" >/dev/null 2>&1; then
        ip link set "${BRIDGE_NAME}" down 2>/dev/null || true
        ip link delete "${BRIDGE_NAME}" type bridge 2>/dev/null || true
        echo "  - Removed bridge ${BRIDGE_NAME}"
    fi

    echo "[Teardown] Clean baseline restored."
}

do_setup() {
    require_root

    # Ensure required kernel modules are loaded
    modprobe ib_uverbs || {
        echo "[ERROR] Failed to load ib_uverbs kernel module." >&2
        exit 1
    }
    modprobe rdma_rxe || {
        echo "[ERROR] Failed to load rdma_rxe (Soft-RoCE) kernel module." >&2
        exit 1
    }

    # Idempotently clean any stale topology first
    do_teardown

    echo "[Setup] Provisioning ${NUM_NODES}-node Soft-RoCE cluster on bridge ${BRIDGE_NAME} (MTU=${NETDEV_MTU})..."

    # 1. Create and configure the root Linux bridge
    ip link add name "${BRIDGE_NAME}" type bridge
    ip link set dev "${BRIDGE_NAME}" mtu "${NETDEV_MTU}"
    ip addr add "${BRIDGE_IP}/24" dev "${BRIDGE_NAME}"
    ip link set dev "${BRIDGE_NAME}" up

    # Disable bridge netfilter call-iptables if sysctl is present so bridge
    # packets are not dropped by host firewall rules
    sysctl -w net.bridge.bridge-nf-call-iptables=0 >/dev/null 2>&1 || true
    sysctl -w net.bridge.bridge-nf-call-ip6tables=0 >/dev/null 2>&1 || true

    # 2. Create each namespace, veth pair, IP address, and Soft-RoCE device
    for ((r = 0; r < NUM_NODES; r++)); do
        local ns="adder_ns${r}"
        local veth_ns="veth${r}"
        local veth_br="veth${r}_br"
        local rxe_dev="rxe_ns${r}"
        local ip_addr
        ip_addr="$(rank_ip "${r}")"

        # Create netns and bring up loopback
        ip netns add "${ns}"
        ip netns exec "${ns}" ip link set dev lo up

        # Create veth pair and attach bridge side
        ip link add "${veth_ns}" mtu "${NETDEV_MTU}" type veth peer name "${veth_br}" mtu "${NETDEV_MTU}"
        ip link set "${veth_br}" master "${BRIDGE_NAME}"
        ip link set "${veth_br}" up

        # Move namespace side of veth into adder_ns<r>
        ip link set "${veth_ns}" netns "${ns}"
        ip netns exec "${ns}" ip link set dev "${veth_ns}" mtu "${NETDEV_MTU}"
        ip netns exec "${ns}" ip addr add "${ip_addr}/24" dev "${veth_ns}"
        ip netns exec "${ns}" ip link set dev "${veth_ns}" up
        ip netns exec "${ns}" ip route add default via "${BRIDGE_IP}" dev "${veth_ns}"

        # Create Soft-RoCE instance inside the namespace bound to veth<r>
        ip netns exec "${ns}" rdma link add "${rxe_dev}" type rxe netdev "${veth_ns}"

        echo "  + Rank ${r}: netns=${ns} | netdev=${veth_ns} (${ip_addr}/24) | rdma=${rxe_dev}"
    done

    # 3. Quick mesh connectivity verification (Rank 0 -> all peers)
    echo "[Setup] Verifying IPv4 connectivity across ${BRIDGE_NAME}..."
    local rank0_ns="adder_ns0"
    for ((r = 1; r < NUM_NODES; r++)); do
        local peer_ip
        peer_ip="$(rank_ip "${r}")"
        if ! ip netns exec "${rank0_ns}" ping -c 1 -W 1 "${peer_ip}" >/dev/null 2>&1; then
            echo "[WARNING] Ping from ${rank0_ns} to ${peer_ip} failed; check host firewall/bridge forwarding." >&2
        fi
    done

    echo "[Setup] Cluster ready. Use '$0 status' to inspect or '$0 exec <rank> <cmd>' to run workloads."
}

do_status() {
    echo "========================================================================="
    echo " Adder Soft-RoCE Network Namespace Cluster Status"
    echo "========================================================================="
    if ip link show "${BRIDGE_NAME}" >/dev/null 2>&1; then
        ip -brief addr show "${BRIDGE_NAME}"
    else
        echo "[Status] Bridge ${BRIDGE_NAME} is NOT active."
    fi
    echo "-------------------------------------------------------------------------"

    for ((r = 0; r < NUM_NODES; r++)); do
        local ns="adder_ns${r}"
        local veth_ns="veth${r}"
        if ip netns list | grep -qw "^${ns}"; then
            echo "Rank ${r} (${ns}):"
            ip netns exec "${ns}" ip -brief addr show "${veth_ns}" | sed 's/^/  [IP]    /'
            ip netns exec "${ns}" rdma link show | sed 's/^/  [RDMA]  /'
            ip netns exec "${ns}" tc qdisc show dev "${veth_ns}" | sed 's/^/  [QDISC] /'
        else
            echo "Rank ${r} (${ns}): OFFLINE"
        fi
    done
    echo "========================================================================="
}

do_exec() {
    require_root
    if [[ $# -lt 2 ]]; then
        echo "[ERROR] Usage: sudo $0 exec <rank> <command...>" >&2
        exit 1
    fi
    local rank="$1"
    shift
    local ns="adder_ns${rank}"
    if ! ip netns list | grep -qw "^${ns}"; then
        echo "[ERROR] Namespace ${ns} does not exist. Run 'sudo $0 setup' first." >&2
        exit 1
    fi
    exec ip netns exec "${ns}" "$@"
}

if [[ $# -lt 1 ]]; then
    usage
    exit 1
fi

COMMAND="$1"
shift

case "${COMMAND}" in
    setup)
        parse_common_flags "$@"
        do_setup
        ;;
    teardown)
        parse_common_flags "$@"
        do_teardown
        ;;
    status)
        parse_common_flags "$@"
        do_status
        ;;
    exec)
        do_exec "$@"
        ;;
    -h|--help)
        usage
        ;;
    *)
        echo "[ERROR] Unknown subcommand: ${COMMAND}" >&2
        usage
        exit 1
        ;;
esac

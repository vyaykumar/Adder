#!/usr/bin/env bash
# =============================================================================
# Adder — Off-Hot-Path Straggler & Tail-Latency Fault Injector (D3)
# File: scripts/inject_straggler_chaos.sh
#
# Supports three orthogonal OS/network straggler mechanisms on a target rank
# (default: Rank 2 / adder_ns2 / veth2):
#   1. netem-delay <delay_us> [jitter_us]
#      Injects kernel packet-level egress delay (and optional normal-distributed
#      jitter) on veth<rank> inside adder_ns<rank> via `tc qdisc replace ... netem`.
#      NOTE: Requires the multi-namespace topology from `netns_rxe_cluster.sh`
#      so Soft-RoCE packets traverse `dev_queue_xmit()` instead of `rxe_loopback()`.
#
#   2. netem-loss <loss_pct>
#      Injects synthetic UDP/4791 RoCEv2 packet drop on veth<rank> to trigger
#      RC transport RNR/ACK timeout retransmissions.
#
#   3. cgroup-throttle <quota_pct> [pid...]
#      Creates a cgroups v2 slice (`/sys/fs/cgroup/adder_straggler`) and caps
#      CPU bandwidth via `cpu.max = <quota_us> 100000` (e.g., 20% = 20000 100000),
#      simulating thermal throttling or noisy neighbor hypervisor steal time.
#
#   4. status
#      Prints active `tc qdisc` rules and cgroup v2 `cpu.max` / `cpu.stat`.
#
#   5. clear
#      Restores clean unthrottled baseline (removes netem qdiscs and cgroup).
# =============================================================================

set -euo pipefail

TARGET_RANK=2
PERIOD_US=100000
CGROUP_ROOT="/sys/fs/cgroup"
CGROUP_PATH="${CGROUP_ROOT}/adder_straggler"

usage() {
    cat <<EOF
Usage: sudo $0 [--rank <id>] <subcommand> [args...]

Global Options:
  --rank <id>                           Target straggler rank / netns ID (default: 2 -> adder_ns2)

Subcommands:
  netem-delay <delay_us> [jitter_us]    Inject packet egress delay (and optional jitter) in microseconds
  netem-loss <loss_pct>                 Inject packet loss percentage (e.g. 0.5 or 1.0)
  cgroup-throttle <quota_pct> [pid...]  Cap CPU bandwidth to <quota_pct>% (1..100) via cgroups v2 cpu.max
  status                                Inspect active netem qdisc and cgroup v2 throttling counters
  clear                                 Remove all netem rules and cgroup v2 CPU caps
EOF
}

require_root() {
    if [[ "${EUID}" -ne 0 ]]; then
        echo "[ERROR] $0 requires root privileges (use sudo)." >&2
        exit 1
    fi
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --rank)
            TARGET_RANK="$2"
            shift 2
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            break
            ;;
    esac
done

if [[ $# -lt 1 ]]; then
    usage
    exit 1
fi

SUBCMD="$1"
shift

NS_NAME="adder_ns${TARGET_RANK}"
VETH_DEV="veth${TARGET_RANK}"

ensure_netns() {
    if ! ip netns list | grep -qw "^${NS_NAME}"; then
        echo "[ERROR] Network namespace '${NS_NAME}' not found." >&2
        echo "        Run 'sudo ./scripts/netns_rxe_cluster.sh setup' first." >&2
        exit 1
    fi
}

do_netem_delay() {
    require_root
    ensure_netns
    if [[ $# -lt 1 ]]; then
        echo "[ERROR] Usage: sudo $0 [--rank R] netem-delay <delay_us> [jitter_us]" >&2
        exit 1
    fi
    local delay_us="$1"
    local jitter_us="${2:-0}"

    if [[ "${jitter_us}" -gt 0 ]]; then
        ip netns exec "${NS_NAME}" tc qdisc replace dev "${VETH_DEV}" root netem \
            delay "${delay_us}us" "${jitter_us}us" distribution normal
        echo "[Chaos] Injected netem delay=${delay_us}us jitter=${jitter_us}us (normal) on ${NS_NAME}/${VETH_DEV}"
    else
        ip netns exec "${NS_NAME}" tc qdisc replace dev "${VETH_DEV}" root netem \
            delay "${delay_us}us"
        echo "[Chaos] Injected netem delay=${delay_us}us on ${NS_NAME}/${VETH_DEV}"
    fi
}

do_netem_loss() {
    require_root
    ensure_netns
    if [[ $# -lt 1 ]]; then
        echo "[ERROR] Usage: sudo $0 [--rank R] netem-loss <loss_pct>" >&2
        exit 1
    fi
    local loss_pct="$1"
    ip netns exec "${NS_NAME}" tc qdisc replace dev "${VETH_DEV}" root netem \
        loss "${loss_pct}%"
    echo "[Chaos] Injected netem packet loss=${loss_pct}% on ${NS_NAME}/${VETH_DEV}"
}

do_cgroup_throttle() {
    require_root
    if [[ $# -lt 1 ]]; then
        echo "[ERROR] Usage: sudo $0 [--rank R] cgroup-throttle <quota_pct> [pid...]" >&2
        exit 1
    fi
    local quota_pct="$1"
    shift
    local pids=("$@")

    if [[ ! -f "${CGROUP_ROOT}/cgroup.controllers" ]]; then
        echo "[ERROR] cgroups v2 unified hierarchy not mounted at ${CGROUP_ROOT}." >&2
        exit 1
    fi

    # Enable CPU controller in root subtree_control if not already enabled
    if ! grep -qw "cpu" "${CGROUP_ROOT}/cgroup.subtree_control" 2>/dev/null; then
        echo "+cpu" > "${CGROUP_ROOT}/cgroup.subtree_control" || true
    fi

    mkdir -p "${CGROUP_PATH}"

    local quota_us=$(( (PERIOD_US * quota_pct) / 100 ))
    if [[ "${quota_us}" -lt 1000 ]]; then
        quota_us=1000
    fi

    echo "${quota_us} ${PERIOD_US}" > "${CGROUP_PATH}/cpu.max"
    echo "[Chaos] Configured ${CGROUP_PATH}/cpu.max = '${quota_us} ${PERIOD_US}' (${quota_pct}% CPU cap)"

    # If no explicit PIDs were passed, auto-discover processes running inside adder_ns<TARGET_RANK>
    if [[ ${#pids[@]} -eq 0 ]] && ip netns list | grep -qw "^${NS_NAME}"; then
        mapfile -t pids < <(ip netns pids "${NS_NAME}" 2>/dev/null || true)
    fi

    for pid in "${pids[@]}"; do
        if [[ -n "${pid}" && -d "/proc/${pid}" ]]; then
            echo "${pid}" > "${CGROUP_PATH}/cgroup.procs"
            echo "  + Assigned PID ${pid} to ${CGROUP_PATH}"
        fi
    done
}

do_status() {
    echo "========================================================================="
    echo " Adder Straggler Fault Injector Status (Target Rank ${TARGET_RANK} / ${NS_NAME})"
    echo "========================================================================="
    if ip netns list | grep -qw "^${NS_NAME}"; then
        echo "[tc netem qdisc on ${NS_NAME}/${VETH_DEV}]:"
        ip netns exec "${NS_NAME}" tc -s qdisc show dev "${VETH_DEV}" | sed 's/^/  /'
    else
        echo "[tc netem]: Namespace ${NS_NAME} is not active."
    fi
    echo "-------------------------------------------------------------------------"
    if [[ -d "${CGROUP_PATH}" ]]; then
        echo "[cgroup v2 slice ${CGROUP_PATH}]:"
        echo "  cpu.max:   $(cat "${CGROUP_PATH}/cpu.max" 2>/dev/null || echo 'n/a')"
        echo "  procs:     $(tr '\n' ' ' < "${CGROUP_PATH}/cgroup.procs" 2>/dev/null || echo 'none')"
        if [[ -f "${CGROUP_PATH}/cpu.stat" ]]; then
            grep -E "nr_periods|nr_throttled|throttled_usec" "${CGROUP_PATH}/cpu.stat" | sed 's/^/  /'
        fi
    else
        echo "[cgroup v2]: No active throttle slice at ${CGROUP_PATH}."
    fi
    echo "========================================================================="
}

do_clear() {
    require_root
    echo "[Chaos] Clearing all synthetic straggler perturbations..."

    # Clear netem qdiscs across all present adder_ns* namespaces
    for ((r = 0; r < 16; r++)); do
        local ns="adder_ns${r}"
        local veth="veth${r}"
        if ip netns list | grep -qw "^${ns}"; then
            ip netns exec "${ns}" tc qdisc del dev "${veth}" root 2>/dev/null || true
        fi
    done

    # Migrate any throttled PIDs back to root cgroup and remove slice
    if [[ -d "${CGROUP_PATH}" ]]; then
        if [[ -f "${CGROUP_PATH}/cgroup.procs" ]]; then
            while read -r pid; do
                if [[ -n "${pid}" && -d "/proc/${pid}" ]]; then
                    echo "${pid}" > "${CGROUP_ROOT}/cgroup.procs" 2>/dev/null || true
                fi
            done < "${CGROUP_PATH}/cgroup.procs"
        fi
        echo "max ${PERIOD_US}" > "${CGROUP_PATH}/cpu.max" 2>/dev/null || true
        rmdir "${CGROUP_PATH}" 2>/dev/null || true
        echo "  - Removed cgroup v2 throttle slice ${CGROUP_PATH}"
    fi

    echo "[Chaos] Clean baseline restored."
}

case "${SUBCMD}" in
    netem-delay)
        do_netem_delay "$@"
        ;;
    netem-loss)
        do_netem_loss "$@"
        ;;
    cgroup-throttle)
        do_cgroup_throttle "$@"
        ;;
    status)
        do_status
        ;;
    clear)
        do_clear
        ;;
    *)
        echo "[ERROR] Unknown subcommand: ${SUBCMD}" >&2
        usage
        exit 1
        ;;
esac

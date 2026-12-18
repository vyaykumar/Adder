#!/usr/bin/env bash
# =============================================================================
# Adder — Master Benchmark Sweep Orchestrator (D2, D3, D4)
# File: scripts/run_d2_d3_d4_sweeps.sh
#
# Automates reproducible data collection across:
#   - D2: Ring vs. Binary Tree All-Reduce (1 KB .. 16 MB) + OpenMPI TCP baseline
#   - D3: Straggler-Aware Chunk Scheduling (200us, 500us, 1000us, 2000us)
#         with both software delay and optional tc-netem / cgroups v2 chaos
#   - D4: Socket Ring vs. eBPF/XDP & C23 Fixed-Point In-Network Aggregation
#
# Supports two execution modes:
#   --mode local-loopback : All N=4 ranks run in root namespace over rxe0 / 127.0.0.1
#   --mode netns          : Each rank r runs inside `adder_ns<r>` over `rxe_ns<r>`
#                           (`10.200.0.$((10 + r))`), forcing traffic through veth
#                           and bridge `adder_br0` so tc-netem and XDP hooks fire.
#
# Hardware-Aware Core Pinning (per docs/instructions/Traps.txt & hardware_config.md):
#   - Profile 1 (12th Gen Intel Core i3-1220P, 2 P-cores + 8 E-cores):
#     Automatically pins N=4 ranks to homogeneous Gracemont E-cores 4,5,6,7
#     (sharing a single 2MB L2 cluster) to prevent a permanent 2x P/E straggler.
#   - Profile 2 (Debian 12 Bare-Metal AMD A9-9425, 2 Cores / 2 Threads):
#     Detects N=4 > 2 physical cores, warns about 250Hz (4ms) OS scheduler
#     quantum lockstep convoys, and pins modulo core count (0,1,0,1).
#   - Profile 3 (Azure Standard_D4s_v5 / F4s_v2, >=4 homogeneous vCPUs):
#     Pins 1:1 to cores 0,1,2,3.
# =============================================================================

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"

MODE="local-loopback"
SUITE="d2"
BUILD_DIR="${REPO_ROOT}/build"
RESULTS_DIR="${REPO_ROOT}/results"
RDMA_DEV="rxe0"
IB_PORT=1
GID_IDX=1
WORLD_SIZE=4
ITERS=1000
WARMUP=100
BASE_PORT=18515
DRY_RUN=0
ENABLE_NETEM_CHAOS=0

usage() {
    cat <<EOF
Usage: $0 [options]

Options:
  --mode <local-loopback|netns>   Execution mode (default: local-loopback)
  --suite <all|d2|d3|d4>          Benchmark deliverable suite to run (default: all)
  --build-dir <path>              CMake build directory containing binaries (default: ./build)
  --results-dir <path>            Directory for CSV outputs (default: ./results)
  --device <rxe_dev>              RDMA device for local-loopback mode (default: rxe0)
  --gid-idx <idx>                 RoCEv2 GID index (default: 1)
  --world-size <N>                Number of ranks for D2/D3 (default: 4)
  --iters <count>                 Timed iterations per data point (default: 1000)
  --warmup <count>                Warmup iterations per data point (default: 100)
  --with-netem-chaos              Also run kernel tc-netem delay sweeps in --mode netns
  --dry-run                       Print commands and detected CPU pinning without executing
  -h, --help                      Show this help message
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --mode)
            MODE="$2"
            shift 2
            ;;
        --suite)
            SUITE="$2"
            shift 2
            ;;
        --build-dir)
            BUILD_DIR="$2"
            shift 2
            ;;
        --results-dir)
            RESULTS_DIR="$2"
            shift 2
            ;;
        --device)
            RDMA_DEV="$2"
            shift 2
            ;;
        --gid-idx)
            GID_IDX="$2"
            shift 2
            ;;
        --world-size)
            WORLD_SIZE="$2"
            shift 2
            ;;
        --iters)
            ITERS="$2"
            shift 2
            ;;
        --warmup)
            WARMUP="$2"
            shift 2
            ;;
        --with-netem-chaos)
            ENABLE_NETEM_CHAOS=1
            shift
            ;;
        --dry-run)
            DRY_RUN=1
            shift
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

mkdir -p "${RESULTS_DIR}"

# -----------------------------------------------------------------------------
# Hardware Topology Detection & Core Pinning Strategy
# -----------------------------------------------------------------------------
CPU_MODEL="$(grep -m1 'model name' /proc/cpuinfo 2>/dev/null | cut -d: -f2 | xargs || echo 'Unknown CPU')"
NUM_LOGICAL_CPUS="$(nproc 2>/dev/null || echo 4)"
declare -a PIN_CORES=()

detect_pinning_topology() {
    if [[ "${CPU_MODEL}" == *"i3-1220P"* ]] || [[ "${CPU_MODEL}" == *"12th Gen Intel"* && "${NUM_LOGICAL_CPUS}" -ge 8 ]]; then
        # Profile 1: Hybrid Alder Lake (2 P-cores [0..3 SMT] + 8 Gracemont E-cores [4..11])
        # Pin all 4 ranks to a single 4-core Gracemont L2 cluster (Cores 4,5,6,7)
        echo "[Topology] Detected Hybrid Alder Lake CPU (${CPU_MODEL})."
        echo "           Pinning ranks to homogeneous Gracemont E-Core L2 cluster: 4, 5, 6, 7 (Traps.txt Rule #1)."
        PIN_CORES=(4 5 6 7 8 9 10 11)
    elif [[ "${NUM_LOGICAL_CPUS}" -lt "${WORLD_SIZE}" ]]; then
        # Profile 2: Dual-Core Bare-Metal (e.g. AMD A9-9425 2C/2T)
        echo "[Topology] WARNING: Oversubscribed CPU (${CPU_MODEL}, logical_cpus=${NUM_LOGICAL_CPUS} < world_size=${WORLD_SIZE})."
        echo "           2 ranks per core guarantees 250Hz (4ms quantum) Linux CFS context switches."
        for ((r = 0; r < WORLD_SIZE; r++)); do
            PIN_CORES+=("$((r % NUM_LOGICAL_CPUS))")
        done
    else
        # Profile 3: Homogeneous Server / Cloud VM (e.g. Azure Standard_D4s_v5)
        echo "[Topology] Detected Homogeneous ${NUM_LOGICAL_CPUS}-vCPU Host (${CPU_MODEL})."
        echo "           Pinning ranks 1:1 to cores 0..$((WORLD_SIZE - 1))."
        for ((r = 0; r < WORLD_SIZE; r++)); do
            PIN_CORES+=("${r}")
        done
    fi
}

detect_pinning_topology

run_cmd() {
    if [[ "${DRY_RUN}" -eq 1 ]]; then
        echo "[DRY-RUN] $*"
    else
        "$@"
    fi
}

# Helper to launch a multi-rank collective job across local-loopback or netns
launch_multi_rank() {
    local binary="$1"
    local tcp_port="$2"
    shift 2
    local extra_args=("$@")

    local master_ip="127.0.0.1"
    if [[ "${MODE}" == "netns" ]]; then
        master_ip="10.200.0.10"
    fi

    local pids=()
    for ((r = 0; r < WORLD_SIZE; r++)); do
        local core="${PIN_CORES[$r]}"
        local dev="${RDMA_DEV}"
        if [[ "${MODE}" == "netns" ]]; then
            dev="rxe_ns${r}"
        fi

        local rank_cmd=(
            "${binary}"
            --rank "${r}"
            --world-size "${WORLD_SIZE}"
            --pin-core "${core}"
        )

        # Add transport flags only for binaries that accept them (allreduce_bench)
        if [[ "$(basename "${binary}")" == "allreduce_bench" ]]; then
            rank_cmd+=(
                --device "${dev}"
                --ib-port "${IB_PORT}"
                --gid-idx "${GID_IDX}"
                --master-ip "${master_ip}"
                --port "${tcp_port}"
            )
        fi

        rank_cmd+=("${extra_args[@]}")

        if [[ "${MODE}" == "netns" ]]; then
            if [[ "${DRY_RUN}" -eq 1 ]]; then
                echo "[DRY-RUN] ip netns exec adder_ns${r} ${rank_cmd[*]} &"
            else
                ip netns exec "adder_ns${r}" "${rank_cmd[@]}" &
                pids+=("$!")
            fi
        else
            if [[ "${DRY_RUN}" -eq 1 ]]; then
                echo "[DRY-RUN] ${rank_cmd[*]} &"
            else
                "${rank_cmd[@]}" &
                pids+=("$!")
            fi
        fi
    done

    if [[ "${DRY_RUN}" -eq 0 ]]; then
        local fail=0
        for pid in "${pids[@]}"; do
            wait "${pid}" || fail=1
        done
        if [[ "${fail}" -ne 0 ]]; then
            echo "[ERROR] One or more ranks exited with non-zero status." >&2
            return 1
        fi
    fi
}

# =============================================================================
# D2 Sweep: Ring vs. Binary Tree All-Reduce (1 KB .. 16 MB) + OpenMPI Parity
# =============================================================================
run_d2_sweep() {
    local bin="${BUILD_DIR}/allreduce_bench"
    local d2_csv="${RESULTS_DIR}/d2_ring_vs_tree.csv"
    local mpi_csv="${RESULTS_DIR}/d2_mpi_comparison.csv"

    echo "========================================================================="
    echo " [D2] Running Ring vs. Tree All-Reduce Sweep (1 KB .. 16 MB, mode=${MODE})"
    echo "========================================================================="

    # 8 power-of-four / power-of-two message sizes from 1 KB to 16 MB
    local sizes=(1024 4096 16384 65536 262144 1048576 4194304 16777216)
    local port_offset=0

    for alg in ring tree; do
        for sz in "${sizes[@]}"; do
            local port=$((BASE_PORT + port_offset))
            port_offset=$((port_offset + 10))
            echo "  -> D2 algorithm=${alg} size=${sz}B (${Iters:-${ITERS}} iters, port=${port})"
            launch_multi_rank "${bin}" "${port}" \
                --algorithm "${alg}" \
                --size "${sz}" \
                --iters "${ITERS}" \
                --warmup "${WARMUP}" \
                --check \
                --output "${d2_csv}"
        done
    done

    # Optional MPI comparison over TCP (--mca btl tcp,self) at >= 1 MB
    if command -v mpirun >/dev/null 2>&1; then
        echo "  -> Running OpenMPI TCP comparison (--mca btl tcp,self) at 1MB, 4MB, 16MB..."
        local core_list
        core_list="$(IFS=,; echo "${PIN_CORES[*]:0:${WORLD_SIZE}}")"
        for sz in 1048576 4194304 16777216; do
            local port=$((BASE_PORT + port_offset))
            port_offset=$((port_offset + 10))
            run_cmd mpirun -np "${WORLD_SIZE}" \
                --mca btl tcp,self \
                --bind-to core \
                --cpu-set "${core_list}" \
                "${bin}" \
                --algorithm ring \
                --world-size "${WORLD_SIZE}" \
                --device "${RDMA_DEV}" \
                --gid-idx "${GID_IDX}" \
                --port "${port}" \
                --size "${sz}" \
                --iters "${ITERS}" \
                --warmup "${WARMUP}" \
                --compare-mpi \
                --output "${mpi_csv}"
        done
    else
        echo "  [INFO] mpirun not found in PATH; skipping live MPI_Allreduce run."
    fi
}

# =============================================================================
# D3 Sweep: Straggler-Aware Chunk Scheduling (200us, 500us, 1000us, 2000us)
# =============================================================================
run_d3_sweep() {
    local bin="${BUILD_DIR}/straggler_bench"
    if [[ ! -x "${bin}" ]]; then
        echo "[INFO] Skipping D3 sweep (${bin} not built in v1.0)."
        return 0
    fi
    local d3_csv="${RESULTS_DIR}/d3_straggler_mitigation.csv"
    local delays=(200 500 1000 2000)

    echo "========================================================================="
    echo " [D3] Running Straggler Detection & Adaptive Scheduling Sweep"
    echo "========================================================================="

    for delay_us in "${delays[@]}"; do
        echo "  -> D3 delay=${delay_us}us on Rank 2 [Static Baseline / No Mitigation]"
        launch_multi_rank "${bin}" "${BASE_PORT}" \
            --chunks 16 \
            --inject-rank 2 \
            --delay-us "${delay_us}" \
            --iters "${ITERS}" \
            --output "${d3_csv}"

        echo "  -> D3 delay=${delay_us}us on Rank 2 [Adaptive Mitigation Enabled]"
        launch_multi_rank "${bin}" "${BASE_PORT}" \
            --chunks 16 \
            --inject-rank 2 \
            --delay-us "${delay_us}" \
            --mitigate \
            --iters "${ITERS}" \
            --output "${d3_csv}"
    done

    # Optional kernel tc-netem injection when running in isolated netns mode
    if [[ "${MODE}" == "netns" && "${ENABLE_NETEM_CHAOS}" -eq 1 ]]; then
        local d3_netem_csv="${RESULTS_DIR}/d3_straggler_netem.csv"
        echo "  -> [D3 Chaos] Running kernel tc-netem delay sweeps on adder_ns2/veth2..."
        for delay_us in "${delays[@]}"; do
            run_cmd "${SCRIPT_DIR}/inject_straggler_chaos.sh" --rank 2 netem-delay "${delay_us}" 50
            launch_multi_rank "${bin}" "${BASE_PORT}" \
                --chunks 16 \
                --inject-rank 2 \
                --delay-us 0 \
                --mitigate \
                --iters "${ITERS}" \
                --output "${d3_netem_csv}"
            run_cmd "${SCRIPT_DIR}/inject_straggler_chaos.sh" --rank 2 clear
        done
    fi
}

# =============================================================================
# D4 Sweep: Socket Ring Baseline vs. In-Network Aggregation (N = 2, 4, 8)
# =============================================================================
run_d4_sweep() {
    local bin="${BUILD_DIR}/sock_ring_bench"
    if [[ ! -x "${bin}" ]]; then
        echo "[INFO] Skipping D4 sweep (${bin} not built in v1.0)."
        return 0
    fi
    local d4_csv="${RESULTS_DIR}/innet_bytes_per_node.csv"

    echo "========================================================================="
    echo " [D4] Running Socket Ring vs. In-Network Aggregation Scaling (N = 2, 4, 8)"
    echo "========================================================================="

    for n in 2 4 8; do
        echo "  -> D4 world_size=${n} (Fixed-point Q16.16 vs. Socket Ring)"
        run_cmd "${bin}" \
            --world-size "${n}" \
            --output "${d4_csv}"
    done
}

case "${SUITE}" in
    all)
        run_d2_sweep
        run_d3_sweep
        run_d4_sweep
        ;;
    d2)
        run_d2_sweep
        ;;
    d3)
        run_d3_sweep
        ;;
    d4)
        run_d4_sweep
        ;;
    *)
        echo "[ERROR] Invalid suite '${SUITE}'. Expected: all, d2, d3, or d4." >&2
        exit 1
        ;;
esac

echo "[Done] Benchmark sweep complete. Run 'python3 scripts/plot_results.py' to render figures."

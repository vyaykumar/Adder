# Adder 🐍
> **A Low-Latency RDMA Collective Communication Engine & Latency Profiling Suite**  
> *Named after the Ouroboros (the serpent consuming its own tail, symbolizing the Ring All-Reduce) and the fundamental arithmetic addition operation.*

[![C++ Standard](https://img.shields.io/badge/C%2B%2B-23-blue.svg)](https://en.cppreference.com/w/cpp/23)
[![C Standard](https://img.shields.io/badge/C-23-green.svg)](https://en.cppreference.com/w/c/23)
[![eBPF Target](https://img.shields.io/badge/eBPF-XDP-purple.svg)](https://ebpf.io/)
[![Transport](https://img.shields.io/badge/Transport-Soft--RoCE%20%7C%20RoCEv2%20%7C%20InfiniBand-orange.svg)]()
[![Status](https://img.shields.io/badge/Status-v1.0%20Complete%20(D1%20%2B%20D2)-brightgreen.svg)]()

---

> [!IMPORTANT]
> **Soft-RoCE Execution Note**: Soft-RoCE (`rdma_rxe`) executes the RDMA protocol in kernel software on the CPU. Latency and bandwidth measurements over Soft-RoCE reflect CPU, memory bus, and Linux kernel networking characteristics rather than dedicated ASIC offload. Hardware baseline numbers will be acquired through cloud/bare-metal RDMA deployments.

---

## 1. Project Motivation & Scope

Project **Adder** extends the lock-free single-host IPC techniques developed in Project Icarus (SPSC queues, core pinning, busy-polling) across distributed network nodes using `libibverbs`.

Designed with the primitives underpinning modern AI infrastructure—such as **NCCL**, **Mooncake** (disaggregated KV-cache streaming), and **GPUDirect RDMA**—Adder implements low-level Queue Pair management, memory registration pools, and distributed collective algorithms from first principles.

---

## 2. Deliverables & Performance Targets

Adder is organized into four sequential deliverables, each governed by quantitative engineering targets:

```
┌────────────────────────────────────────────────────────────────────────┐
│ D1: Ping-Pong Tool     │ Target: Match ib_send_lat within 20% (1M+ smp)│
│ D2: Ring All-Reduce    │ Target: 70–80% of MPI_Allreduce (>= 1MB)      │
│ D3: Straggler Schedule │ Target: <= 50% P99 degradation under 2x delay │
│ D4: In-Network Agg     │ Target: Reduce egress from 2(N-1)/N * S to S  │
└────────────────────────────────────────────────────────────────────────┘
```

### D1: RDMA Ping-Pong Latency Harness (`pingpong/`)
* **Objective**: Measure one-way microsecond-scale network latency across transports and memory modes.
* **Scope**:
  * Reliable Connection (RC) vs. Unreliable Datagram (UD).
  * Two-sided (`IBV_WR_SEND`/`RECV`) vs. One-sided (`IBV_WR_RDMA_WRITE`).
  * Registered Memory vs. Inline (`IBV_SEND_INLINE`).
  * Message size sweep from 64 B to 1 MB.
* **Target Milestones**:
  * **P50 Latency Target**: Match `ib_send_lat` on the same testbed within $\le 20$%.
  * **Sampling Rigour**: Full HDR percentile distribution ($P_{50}, P_{90}, P_{99}, P_{99.9}, P_{99.99}$) over $\ge 1{,}000{,}000$ timed iterations.
  * **UD Compliance**: Enforce 40-byte Global Routing Header (GRH) buffer offsets and strict active MTU clamping.

### D2: Bandwidth-Optimal Ring All-Reduce (`allreduce/`)
* **Objective**: Implement collective communication moving the theoretical minimum $2\frac{N-1}{N}S$ bytes across $2(N-1)$ steps.
* **Scope**:
  * Two-phase pipeline: Scatter-Reduce followed by All-Gather.
  * Binary Tree All-Reduce implementation ($2\log_2 N \cdot S$ bytes) to identify message-size crossover boundaries.
  * Credit-loop flow control over lock-free SPSC rings to eliminate Receiver Not Ready (RNR) hardware retries.
* **Target Milestones**:
  * **Throughput Target**: Achieve 70% to 80% of `MPI_Allreduce` bandwidth at buffer sizes $\ge 1\text{ MB}$.
  * **Correctness Target**: Bit-exact sum verification on integer buffers; floating-point verification within defined rounding epsilon.
  * **Scaling Target**: Clean, non-oversubscribed verification across $N=2$ and $N=4$ nodes, with $N=8$ as a stress test.

### D3: Straggler-Aware Adaptive Chunk Scheduling (`[Sunset / Shifted]`)
> *Note: Pruned from Adder `v1.0`; straggler telemetry shifted conceptually to a dedicated `eBPF` + `CUPTI` profiler (**Parallax**).*
* **Objective**: Prevent tail-latency collapse ($P_{99} / P_{99.9}$) in distributed collectives caused by slow nodes.
* **Scope**:
  * Online monitoring of chunk and round completion times via Completion Queue timestamps.
  * Exponential Moving Average (EMA) mean and variance estimation flagging nodes exceeding $\mu + 2\sigma$ for 3 consecutive rounds.
  * Dynamic schedule rebalancing that redistributes chunk workloads while strictly maintaining the **Conservation Invariant** ($\sum \text{chunks}_i = \text{Total Chunks}$).
  * Out-of-band TCP epoch synchronization with start round $R \ge \text{current} + 2$ to guarantee zero intra-round schedule divergence.
* **Target Milestones**:
  * **Tail Latency Target**: Under an injected $2\times$ straggler delay, $P_{99}$ degradation must not exceed 50% (compared to $\ge 200$% without mitigation).
  * **Detection Target**: Flag the straggler within $\le 2$ all-reduce rounds with $\ge 90$% accuracy.

### D4: In-Network Aggregation Emulation (`[Sunset / Stretch Goal]`)
> *Note: Pruned from Adder `v1.0`.*
* **Objective**: Emulate programmable network switch aggregation using eBPF/XDP with a C23 userspace fallback.
* **Scope**:
  * Ingress XDP packet parsing with SwitchML-style 32-bit fixed-point integer quantization.
  * BPF array map gradient accumulation with bounded unrolled loops.
  * Packet replication in all-gather via TC clone-redirect or unicast fanout.
* **Target Milestones**:
  * **Traffic Target**: Reduce node egress volume from $2\frac{N-1}{N}S$ down to $S$ bytes per node.
  * **Baseline Comparison**: Benchmark against an isolated socket-based UDP/TCP ring (`sock_ring.cc`).

---

## 3. Repository Structure

```text
Adder/
├── CMakeLists.txt              # Unified build configuration (C++23, C23, eBPF target)
├── README.md                   # Project roadmap, deliverables, and performance goals
├── METHODOLOGY.md              # Experimental protocol, core isolation, and provenance
│
├── shared/                     # Zero-overhead low-latency primitives
│   ├── adder.h                 # Master umbrella header
│   ├── affinity.h              # Dynamic CPU topology discovery & L2 cluster-aware pinning
│   ├── busy_poll.h             # Zero-allocation CQ spin-polling & event-channel wait
│   ├── latency_harness.h       # Nanosecond clock, HDR histograms, and CSV metadata headers
│   ├── ring_buffer.h           # SPSC circular credit buffer with 64-byte cacheline isolation
│   ├── free_list_pool.h        # Pre-registered RDMA memory pool (supports 2MB hugepages)
│   ├── guarded_memory_pool.h   # Per-chunk PROT_NONE guard pages for buffer overrun traps
│   └── verbs/                  # C++23 RAII libibverbs wrappers (Context, PD, MR, CQ, QP, AH, PeerLink)
│
├── pingpong/                   # Deliverable D1: Ping-Pong tool
│   ├── pingpong.cc             # C++23 latency tool (RC & UD, 1-sided vs 2-sided)
│   └── README.md               # Usage instructions and perftest comparison guide
│
├── allreduce/                  # Deliverable D2: Collectives
│   ├── wr_id.h                 # 64-bit strongly-typed wr_id pack/unpack for shared_cq
│   ├── ring.h/.cc              # Ring all-reduce data path and credit loop
│   ├── tree.h/.cc              # Binary tree all-reduce for crossover analysis
│   ├── main.cc                 # Benchmark driver and correctness validator
│   └── README.md               # Scaling documentation and MPI comparison
│
├── straggler/                  # [Sunset / Shifted to Parallax] D3 Tail Latency Mitigation
│   └── (pruned from v1.0)
│
├── innet_agg/                  # [Sunset] D4 In-Network Aggregation
│   └── (pruned from v1.0)
│
├── scripts/                    # Offline visualization, cluster setup & sweep automation
│   ├── netns_rxe_cluster.sh    # 4-node isolated network namespace + Soft-RoCE setup
│   ├── inject_straggler_chaos.sh # tc-netem / cgroups v2 fault injection helper
│   ├── run_d2_d3_d4_sweeps.sh  # Automated D2 Ring vs Tree + OpenMPI sweep driver
│   └── plot_results.py         # Provenance-aware D1/D2 matplotlib figure generator
│
├── results/                    # Bare-metal D1 baseline CSVs
├── results_epyc_v2/            # Post-fix (447a025) EPYC 7B13 D1+D2 CSVs, perf, AVX2 & plots/
│
└── docs/                       # Engineering logs & specifications
    ├── instructions/           # Project execution instructions & guidelines
    ├── man/                    # Modular systems reference manual (Man 00 through Man 11)
    ├── manual/                 # In-depth RDMA, verbs, & latency theory handbooks
    ├── git_commands.md         # CLI Git command reference & cheat sheet
    ├── hardware_config.md      # Multi-machine testbed documentation
    ├── gap_analysis.md         # Hypothesis -> Test -> Conclusion logs
    ├── straggler_analysis.md   # Tail-latency evaluation records
    └── innet_agg_analysis.md   # Verifier logs and fixed-point precision notes
```

---

## 4. Hardware Environment & Deployment Targets

Adder is architected to evaluate performance across two distinct environments:

### Local & Bare-Metal Testbeds
* **Machine Profile 1 (Windows 11 / Intel i3-1220P)**: Local code editing, IDE integration, and build verification.
* **Machine Profile 2 (Debian 12 Bare-Metal)**: Dedicated standalone Linux host for unthrottled native kernel execution and local loopback reference profiling. Physical cross-host cable bridging is omitted in favor of cloud distributed instances.

### Primary Distributed Target (GCP `c2d-standard-8` — AMD EPYC 7B13 Zen 3)
* **Measured VM**: GCP `c2d-standard-8` (`AMD EPYC 7B13` Milan, 4 physical cores / 8 vCPUs, 32 MiB shared L3, Ubuntu 24.04 `Linux 7.0.0-1021-gcp`, Clang 18.1 `-O3 -march=native -stdlib=libc++`, `rxe0` MTU 1024B).
* **Role**: Non-oversubscribed `N=4` (1 rank/physical core `0..3`) and `N=8` SMT scaling runs, AVX2 disassembly verification, and `perf stat` OS telemetry.

---

## 5. Verified Benchmarks (`v1.0` — `results_epyc_v2/`)

### D1 Ping-Pong Parity (`100,000` Samples, `MTU=1024`)
| Workload | Bare-Metal `AMD A9-9425` (`Linux 6.1`) | Cloud KVM `AMD EPYC 7B13` (`Linux 7.0`) | Key Takeaway |
| :--- | :--- | :--- | :--- |
| `ib_send_lat` 64B Baseline | `3.110 us` typ (`2.95` min) | `7.590 us` typ (`4.40` min) | `+4.48 us` KVM + kernel 7.0 Soft-RoCE tax |
| `Adder` RC 64B (`P50` / `P90`) | **`3.176 us`** / `3.480 us` (`+2.12%`) | **`7.460 us`** / `9.670 us` (`-1.71%`) | Zero userspace abstraction penalty |
| `Adder` RC Inline 64B (`P50`) | `3.438 us` (`+262 ns` regression) | `7.345 us` (`-115 ns` faster) | Zen 3 32 MiB L3 absorbs WQE double-copy |
| `Adder` RC 4096B (`P50` / `P90`) | `10.833 us` / `10.983 us` | `16.145 us` / `20.335 us` | `4 × 1024 B` MTU packets |

### D2 Ring vs. Binary Tree All-Reduce (`AMD EPYC 7B13`, `N=4`, `447a025`)
* **RNR NAK Fix (`140.1×` 1 KB Speedup):** Pipelined next-step `RECV` pre-posting + FIFO `buffered_sends_`/`buffered_recvs_` CQ counters dropped `1 KB` Ring P50 from `11,991.6 us` $\to$ **`85.61 us`** (`4 KB`: `11,994.7 us` $\to$ **`94.60 us`**).
* **Hockney $\alpha\text{--}\beta$ Crossover (`64 KB < S* ≤ 256 KB`):** Tree leads up to `64 KB` (`40.75 us` at `1 KB`); Ring overtakes at **`256 KB`** (`1.487 ms` vs `3.428 ms`, `2.30×`) and sustains **`2.37–2.38×`** through `16 MB` (`1.561 Gbps` algbw / **`2.341 Gbps` Bus BW** vs Tree `0.660 Gbps`).
* **SIMD & Profiling:** Clang 18 `-Rpass=loop-vectorize` + `objdump -d` confirms 256-bit AVX2 (`vpaddd %ymm0`, 4-way unrolled `vaddps %ymm0..%ymm3`); `sudo perf stat` confirms **`99.2%` userspace** execution (`4.822 s` user vs `0.040 s` sys across 55 × `16 MB` collectives).

Plots: [`d1_pingpong_latency_cdf.png`](results_epyc_v2/plots/d1_pingpong_latency_cdf.png) | [`d2_ring_vs_tree_crossover.png`](results_epyc_v2/plots/d2_ring_vs_tree_crossover.png) | [`d2_mpi_parity_bar.png`](results_epyc_v2/plots/d2_mpi_parity_bar.png)

---

## 5. Hot-Path Constraints & Systems Discipline

To achieve deterministic microsecond-scale measurements, all timed paths strictly enforce:
1. **Zero Heap Allocation**: Memory buffers, queue pairs, and tracking structs are pre-allocated and registered before measurement loops begin.
2. **Zero Virtual Calls**: Execution loops avoid runtime polymorphism and `std::function` type erasure in favor of templates and inlined calls.
3. **Zero Exceptions on the Data Path**: Errors are propagated via `std::expected` and `std::optional`.
4. **Stream-Safe TCP Control**: Out-of-band QP exchanges use bounded `read_exact()`/`write_exact()` loops to eliminate TCP stream fragmentation bugs.
5. **Ordered Verbs RAII**: Protection Domains are only deallocated after all associated Memory Regions and Address Handles have been explicitly destroyed.

---

## 6. Build Instructions

### Prerequisites
```bash
# Ubuntu / Debian packages
sudo apt update && sudo apt install -y \
    build-essential cmake ninja-build \
    gcc-14 g++-14 clang llvm \
    libibverbs-dev librdmacm-dev libbpf-dev bpftool perftest \
    libopenmpi-dev openmpi-bin
```

### Build Steps
```bash
# Configure with Release optimizations (-O3 -march=native)
cmake -B build -DCMAKE_BUILD_TYPE=Release

# Build all deliverables
cmake --build build -j$(nproc)
```

Available executables upon compilation:
* `build/pingpong` — Deliverable D1 latency tool.
* `build/allreduce_bench` — Deliverable D2 collective benchmark.
* `build/straggler_bench` — Deliverable D3 straggler mitigation harness.
* `build/sock_ring_bench` — Deliverable D4 socket ring baseline.
* `build/agg_userspace` — Deliverable D4 C23 fallback aggregator.

---

## 7. Progress & Definition of Done

- [x] **Phase 0: Architecture & Scaffolding** — Complete project structure, unified CMake build system, and hardware-agnostic shared primitives.
- [x] **Phase 0.5: Systems & Protocol Hardening** — Fixed TCP stream fragmentation, UD GRH padding, verbs destruction sequencing, and L2 cache cluster discovery.
- [ ] **Phase 1: Environment Baseline** — Verify `rxe0` Port Active status; record `ib_send_lat` and `ib_send_bw` baseline numbers.
- [ ] **Phase 2: D1 Ping-Pong Completion** — Implement verbs state machine (INIT $\to$ RTR $\to$ RTS); generate latency curves across RC and UD.
- [ ] **Phase 3: D2 Ring All-Reduce Core** — Implement scatter-reduce and all-gather steps; verify integer bit-exact sum.
- [ ] **Phase 4: D2 Collective Scaling** — Benchmark $N=2$ and $N=4$ nodes; report Ring vs. Tree crossover size; compare against `MPI_Allreduce`.
- [ ] **Phase 5: D3 Straggler Mitigation** — Validate online EMA detection ($\le 2$ rounds) and verify P99 tail latency improvement under injected delay.
- [ ] **Phase 6: Methodology & Gap Analysis** — Complete hypothesis-versus-result entries in `docs/gap_analysis.md`.
- [ ] **Phase 7: Cloud Cross-Host Runs** — Execute cross-node benchmarks on Azure instances; publish multi-node results.
- [ ] **Phase 8: D4 In-Network Aggregation** (Stretch) — Evaluate eBPF/XDP gradient reduction against socket ring baseline.

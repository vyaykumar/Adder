# Hardware-Calibrated Pre-Experiment Hypothesis Peer Review (D2, D3, D4)

> **Purpose (Per [`docs/instructions/AI Instructions.txt`](../instructions/AI%20Instructions.txt) Rule #6 & [`docs/instructions/Traps.txt`](../instructions/Traps.txt))**:
> Before executing the full $N=4$ and $N=8$ collective sweeps for **D2 (Ring vs. Binary Tree All-Reduce)**, **D3 (Straggler-Aware Adaptive Chunk Scheduling)**, and **D4 (Switch-Level eBPF/XDP In-Network Aggregation)**, this document provides a rigorous architectural peer review answering:
> *"Are there any hardware, cache-hierarchy, kernel-scheduler, or Soft-RoCE datapath bottlenecks we forgot to account for before running these experiments?"*

All equations and threshold predictions below are calibrated directly to the three hardware targets in [`docs/hardware_configs/hardware_config.md`](../hardware_configs/hardware_config.md) and the empirical D1 ground-truth measurements in [`docs/analyses/gap_analysis.md`](gap_analysis.md) (**Entry 000** and **Entry 001**):
- **Small-message one-way startup latency ($\alpha$)**: $\alpha_{\text{bare}} = 3.176\ \mu\text{s}$ ($64\text{ B}$ Standard RC $P_{50}$, $+2.12\%$ vs. `ib_send_lat`'s $3.110\ \mu\text{s}$).
- **Multi-packet fragmentation slope**: $4096\text{ B}$ ($4 \times 1024\text{ B}$ active MTU segments) $P_{50} = 10.833\ \mu\text{s}$ ($\approx +2.55\ \mu\text{s}$ per additional $1024\text{ B}$ RoCEv2 segment).
- **Large-message asymptotic Soft-RoCE bandwidth ($\beta$)**: $\beta_{\text{bare}} \approx 412\ \text{MB/s}$ ($1\text{ MB}$ transfer in $2541.57\ \mu\text{s}$) to $373\ \text{MB/s}$ at $8\text{ MB}$.

---

## 1. Exact Hockney $\alpha\text{--}\beta$ Analytical Model & Crossover Derivation ($S^*$)

### 1.1 Collective Latency Equations for $N$ Nodes and Payload Size $S$

In an $N$-node collective over full-duplex point-to-point links with per-step startup latency $\alpha$ and per-link asymptotic bandwidth $\beta$:

1. **Ring All-Reduce** executes $N-1$ Reduce-Scatter steps followed by $N-1$ All-Gather steps ($2(N-1)$ sequential dependency steps total). In every step, each rank transmits a chunk of size $S/N$ to its clockwise neighbor `(rank + 1) % N` while receiving a chunk of size $S/N$ from `(rank + N - 1) % N`:
   $$T_{\text{ring}}(N, S) = 2(N - 1)\alpha + 2\frac{N - 1}{N}\frac{S}{\beta}$$

2. **Binary Tree All-Reduce** executes $\log_2(N)$ Upward Reduction steps to Rank 0 followed by $\log_2(N)$ Downward Broadcast steps ($2\log_2(N)$ steps total), transmitting the full un-chunked buffer $S$ at each tree level:
   $$T_{\text{tree}}(N, S) = 2\log_2(N)\alpha + 2\log_2(N)\frac{S}{\beta}$$
   *(Note: When an internal parent node's single NIC or single CPU core serializes the two incoming child transfers of size $S$ during the upward reduction and two outgoing child sends during the downward broadcast, the bandwidth term doubles to $4\log_2(N)\frac{S}{\beta}$. We derive both cases below.)*

### 1.2 Exact Analytical Crossover Payload Size $S^*(N)$

Setting $T_{\text{ring}}(N, S^*) = T_{\text{tree}}(N, S^*)$:

$$2(N - 1)\alpha + 2\frac{N - 1}{N}\frac{S^*}{\beta} = 2\log_2(N)\alpha + 2\log_2(N)\frac{S^*}{\beta}$$

Grouping the startup latency ($\alpha$) terms on the left and the bandwidth ($\beta$) terms on the right:

$$2\left(N - 1 - \log_2 N\right)\alpha = 2\left(\log_2 N - \frac{N - 1}{N}\right)\frac{S^*}{\beta}$$

Solving for the exact crossover message size $S^*(N)$:

$$\boxed{S^*(N) = \alpha \cdot \beta \cdot \frac{N - 1 - \log_2 N}{\log_2 N - \frac{N - 1}{N}}}$$

For our primary cluster sizes $N = 4$ and $N = 8$:
- **At $N = 4$** ($\log_2 4 = 2$):
  $$S^*(4) = \alpha \cdot \beta \cdot \frac{4 - 1 - 2}{2 - \frac{3}{4}} = \alpha \cdot \beta \cdot \frac{1}{1.25} = \mathbf{0.8\,\alpha\beta} \quad \left(\text{or } \frac{4}{13}\alpha\beta \approx \mathbf{0.308\,\alpha\beta} \text{ with parent dual-child serialization}\right)$$
- **At $N = 8$** ($\log_2 8 = 3$):
  $$S^*(8) = \alpha \cdot \beta \cdot \frac{8 - 1 - 3}{3 - \frac{7}{8}} = \alpha \cdot \beta \cdot \frac{4}{2.125} = \frac{32}{17}\alpha\beta \approx \mathbf{1.882\,\alpha\beta}$$

### 1.3 Hardware-Calibrated Crossover Predictions Across Environments

| Execution Environment | Effective Per-Step $\alpha$ | Effective Link $\beta$ | Bandwidth-Delay Product ($\alpha\beta$) | Predicted $S^*(4) = 0.8\alpha\beta$ | Predicted $S^*(8) = 1.88\alpha\beta$ | Dominant Physical Mechanism |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **1. Raw `rxe_loopback()` (D1 Point-to-Point)** | $3.176\ \mu\text{s}$ | $412\ \text{MB/s}$ | $1{,}308.5\ \text{B}$ | **$1{,}047\ \text{B}$ ($\approx 1.02\ \text{KiB}$)** | **$2{,}463\ \text{B}$ ($\approx 2.41\ \text{KiB}$)** | Ultra-low kernel memory short-circuit latency makes Ring win almost immediately above 1 MTU ($1024\text{ B}$). |
| **2. $N=4$ Multi-Namespace `veth` + Credit Loop** | $\sim 18\text{--}28\ \mu\text{s}$ | $380\text{--}412\ \text{MB/s}$ | $7.4\text{--}11.5\ \text{KB}$ | **$6.0\text{--}9.2\ \text{KiB}$** | **$14.0\text{--}21.7\ \text{KiB}$** | Each Ring step adds a 4B credit message + `veth`/`adder_br0` softirq wakeup across 4 namespaces. |
| **3. Azure Cloud Distributed VNet (`Standard_D4s_v5`)** | $\sim 45\text{--}75\ \mu\text{s}$ | $1{,}100\text{--}1{,}250\ \text{MB/s}$ | $50\text{--}93.8\ \text{KB}$ | **$40\text{--}75\ \text{KiB}$** | **$94\text{--}176\ \text{KiB}$** | Cloud VNet fabric RTT elevates $\alpha$ by $15\text{--}20\times$ while 10 Gbps NIC elevates $\beta$ by $3\times$, shifting $S^*$ to the textbook $32\text{--}64\ \text{KB}$ boundary. |

> [!IMPORTANT]
> **Critical Peer-Review Insight for `gap_analysis.md` Entry 002**:
> Entry 002's textbook hypothesis predicts a Ring-vs-Tree crossover at $32\text{--}64\ \text{KB}$. While that holds on distributed Azure VMs ($\alpha \approx 50\ \mu\text{s}, \beta \approx 1.25\ \text{GB/s} \implies S^*(4) \approx 50\ \text{KB}$), on **single-host Soft-RoCE** the bandwidth-delay product $\alpha\beta$ is $40\times$ smaller ($1.31\ \text{KB}$ raw; $\sim 8\text{--}12\ \text{KB}$ with credit-loop synchronization). Expect the local Soft-RoCE crossover to occur much earlier (**between $4\ \text{KB}$ and $16\ \text{KB}$**)—a classic hardware-vs-textbook gap to highlight in interviews!

---

## 2. Machine Profile 1 Peer Review: Intel Core i3-1220P (Hybrid Alder Lake: 2 P-Cores + 8 E-Cores)

### 2.1 The P-Core / E-Core Asymmetric Clock & IPC Trap
- **Architecture**: 2 Golden Cove P-cores (Cores 0–1, SMT threads 0–3, up to $4.4\ \text{GHz}$, wider 6-wide decode + 512-entry ROB) and 8 Gracemont E-cores (logical CPUs 4–11, single-threaded, up to $3.3\ \text{GHz}$, 4-wide clustered decode).
- **Failure Mode**: In a lockstep ring or tree collective, the collective round time is gated by the slowest rank:
  $$T_{\text{round}} = \max_{r \in \{0..N-1\}} T_r$$
  If Ranks 0 and 1 run on Golden Cove P-cores while Ranks 2 and 3 run on Gracemont E-cores, the E-core ranks execute `memcpy` inside `rxe_req` and SIMD `int32_t` accumulation at $\sim 0.55\text{--}0.65\times$ the speed of the P-cores. That creates a **permanent $1.6\text{--}2.0\times$ structural straggler** on Ranks 2 and 3 before D3's `StragglerInjector` even injects a single microsecond of synthetic delay!

### 2.2 The Gracemont Dual-L2 Cache Cluster Boundary Trap (`2 x 4 E-Cores`)
- **Microarchitectural Detail Often Overlooked**: The 8 Gracemont E-cores on the i3-1220P are **not** a single uniform cache pool. They are partitioned into **two distinct 4-core modules (clusters)**, each sharing a dedicated **$2\ \text{MB}$ L2 cache**:
  - **Gracemont Cluster 0**: Logical CPUs `4, 5, 6, 7` $\rightarrow$ Shared $2\ \text{MB}$ L2 cache ($\sim 17\ \text{ns}$ L2 hit latency).
  - **Gracemont Cluster 1**: Logical CPUs `8, 9, 10, 11` $\rightarrow$ Separate $2\ \text{MB}$ L2 cache.
- **Implication for Soft-RoCE (`rdma_rxe`)**:
  Because Soft-RoCE performs kernel `sk_buff` allocations and payload copies entirely through the CPU cache hierarchy:
  - Pinning $N=4$ ranks across **one** Gracemont cluster (`--pin-core` on `4, 5, 6, 7`) keeps all 4 ranks' `sk_buff` headers, WQE rings, and chunk buffers up to $256\ \text{KB}\text{--}512\ \text{KB}$ hot inside the **same $2\ \text{MB}$ L2 cache** via fast intra-cluster snoop hits ($\sim 17\ \text{ns}$).
  - Splitting ranks across both clusters (e.g., `4, 5, 8, 9`) forces every cross-rank `sk_buff` cache-line transfer to traverse the Alder Lake L3 ring interconnect ($12\ \text{MB}$ LLC, $\sim 42\text{--}55\ \text{ns}$ cross-stop snoop latency), adding $\sim 25\text{--}38\ \text{ns}$ per cache line ($\sim +1.6\text{--}2.4\ \mu\text{s}$ per $4\ \text{KB}$ chunk).
  - **Mitigation Enforced in [`scripts/run_d2_d3_d4_sweeps.sh`](../../scripts/run_d2_d3_d4_sweeps.sh)**: Automatically pins $N=4$ to `PIN_CORES=(4 5 6 7)`.
  - **Working-Set Cliff Prediction**: When total concurrent buffers across the 4 ranks ($4 \times (S_{\text{tensor}} + S_{\text{staging}}) + \text{sk\_buffs}$) exceed the $2\ \text{MB}$ shared L2 capacity (which occurs at **$S \ge 256\ \text{KB}$ per rank**), expect a distinct throughput knee as working sets spill from the $2\ \text{MB}$ Gracemont L2 into the $12\ \text{MB}$ L3 cache, and a second cliff at **$S = 4\ \text{MB}\text{--}16\ \text{MB}$** when the 4-rank working set ($16\ \text{MB}\text{--}64\ \text{MB}$) spills out of L3 into main DDR4/DDR5 DRAM.

---

## 3. Machine Profile 2 Peer Review: Debian 12 Bare-Metal (AMD A9-9425 Dual-Core, 3.7 GiB RAM, `rxe0` MTU 1024B)

### 3.1 The 2-Core Oversubscription & $250\ \text{Hz}$ ($4\ \text{ms}$) CFS Lockstep Convoy Trap
- **Hardware Reality**: The AMD A9-9425 (Excavator / Stoney Ridge microarchitecture) has **only 2 physical CPU cores and 2 threads total** (`CPUs 0, 1`, shared $1\ \text{MB}$ L2 cache), running Debian 12 (`Linux 6.1.0-54-amd64 #1 SMP PREEMPT_DYNAMIC`) compiled with `CONFIG_HZ_250=y` ($4.0\ \text{ms}$ scheduler tick quantum).
- **Why D1 Worked Cleanly ($N=2$)**: In D1 `pingpong`, exactly 2 user processes ran (Server on Core 0, Client on Core 1). Both processes could busy-poll `ibv_poll_cq()` simultaneously without deadlocking each other; only periodic kernel softirqs or daemon wakeups caused the bimodal $P_{99} = 3.972\ \text{ms}$ tail spike documented in `gap_analysis.md` Entry 001.
- **What Happens When Running $N=4$ Ranks (`allreduce_bench` or `straggler_bench`) on 2 Cores**:
  - At any instant, at most **2 of the 4 ranks** can execute on physical CPUs 0 and 1; the other **2 ranks are descheduled** in the Linux CFS runqueue!
  - In a **pure busy-polling `ibv_poll_cq()` loop** (`_mm_pause()` without yielding), if Rank 0 (on Core 0) and Rank 1 (on Core 1) send a chunk or credit to Rank 2 and then spin waiting for Rank 3/Rank 2's reply, **Rank 2 cannot run until the Linux kernel's $250\ \text{Hz}$ timer interrupt ($4.0\ \text{ms}$) preempts Core 0 or Core 1!**
  - Without cooperative yielding on oversubscribed cores, a 6-step Ring All-Reduce on 2 physical cores will stall for one $4\ \text{ms}$ CFS scheduling quantum on *every single ring hop*, inflating a $30\ \mu\text{s}$ collective into **$6 \times 4\ \text{ms} = 24\ \text{ms}$**!
  - **Architectural Consequence for D2 & D3 on Profile 2**:
    1. On the 2-core AMD A9-9425, Binary Tree ($2\log_2 4 = 4$ dependency steps) suffers fewer CFS context-switch barriers than Ring ($2(4-1) = 6$ dependency steps) whenever threads spin past a scheduler tick.
    2. In D3, a $200\ \mu\text{s}$ or $500\ \mu\text{s}$ synthetic straggler delay on Rank 2 is **smaller than the $4{,}000\ \mu\text{s}$ ($4\ \text{ms}$) CFS timeslice preemption noise** on an oversubscribed 2-core CPU! Therefore, true sub-millisecond D3 straggler detection ($200\ \mu\text{s}\text{--}1000\ \mu\text{s}$) **must** be evaluated on an un-oversubscribed $\ge 4$-core host (Profile 1's 4 Gracemont E-cores or Profile 3's 4-vCPU Azure `Standard_D4s_v5`).

### 3.2 The $1024\ \text{B}$ Active MTU Fragmentation & Soft-RoCE WQE Window Trap
- On `rxe0` over standard $1500\ \text{B}$ Ethernet, the active RoCEv2 MTU is the largest power-of-two payload that fits inside $1500\ \text{B}$ after Ethernet ($14\ \text{B}$) + IPv4/IPv6 ($20\text{--}40\ \text{B}$) + UDP ($8\ \text{B}$) + BTH ($12\ \text{B}$) + ICRC ($4\ \text{B}$) headers: **$\text{Active MTU} = 1024\ \text{B}$**.
- For a $16\ \text{MB}$ Ring All-Reduce across $N=4$ nodes, each chunk is $S/N = 4\ \text{MB}$, which the `rdma_rxe` responder fragments into **$4{,}096$ back-to-back $1024\ \text{B}$ UDP/4791 packets per ring step** ($24{,}576$ packets per rank per all-reduce call!).
- **Socket Receive Buffer (`sk_rcvbuf`) Overrun Risk in Soft-RoCE**:
  Because `rdma_rxe` encapsulates RoCEv2 packets inside kernel UDP socket buffers (`rxe_net.c` UDP tunnel socket), a burst of $4{,}096$ packets across 4 concurrent ranks can overflow `net.core.rmem_default` ($212\ \text{KB}$ on Debian 12), causing silent UDP packet drops in the kernel socket queue, triggering RC PSN sequence nak/timeout retries (`retry_cnt`), and producing massive $100+\ \text{ms}$ latency spikes at $S \ge 4\ \text{MB}$.
- **Pre-Flight Kernel Tuning Remedy**:
  Before running $4\ \text{MB}$ and $16\ \text{MB}$ sweeps on Debian 12 or Azure Linux, increase kernel UDP receive buffers:
  ```bash
  sudo sysctl -w net.core.rmem_max=67108864
  sudo sysctl -w net.core.rmem_default=16777216
  sudo sysctl -w net.core.wmem_max=67108864
  sudo sysctl -w net.core.netdev_max_backlog=30000
  ```
  Or, when using [`scripts/netns_rxe_cluster.sh`](../../scripts/netns_rxe_cluster.sh), pass `--mtu 4200` (or `--mtu 9000`) on the virtual `veth` and `adder_br0` interfaces to raise `rxe_ns0..3` active MTU from $1024\ \text{B}$ to **$4096\ \text{B}$**, cutting packet count and softirq overhead by **$4\times$**!

### 3.3 The $3.7\ \text{GiB}$ RAM & Locked Memory (`RLIMIT_MEMLOCK`) Footprint Check
- At $S = 16\ \text{MB}$ with $N = 4$ ranks on the same $3.7\ \text{GiB}$ Debian host:
  - Each rank registers `tensor_mr` ($16\ \text{MB}$) + `staging_mr` ($4\ \text{MB}\text{--}16\ \text{MB}$) + `FreeListPool` pre-registered buffers, pinning $\sim 48\text{--}64\ \text{MB}$ of physical pages via `ibv_reg_mr()`.
  - Total pinned memory across 4 ranks is $\sim 256\ \text{MB}$—well within $3.7\ \text{GiB}$ RAM provided `ulimit -l` is `unlimited` (already verified in `hardware_config.md`) and memory regions are destroyed via RAII (`ibv_dereg_mr`) between size sweeps rather than leaked.

---

## 4. Machine Profile 3 Peer Review: Azure Linux Cloud VM (`Standard_D4s_v5` / `Standard_F4s_v2`)

### 4.1 Accelerated Networking (SR-IOV VF) vs. Synthetic `hv_netvsc` Path for `rdma_rxe`
- On Azure Linux VMs with **Accelerated Networking** enabled, the guest OS sees **two** network interfaces for the same NIC:
  1. `eth0` (the Hyper-V synthetic `hv_netvsc` master interface), and
  2. `enP*s*` / `eth1` (the PCIe SR-IOV Virtual Function slave, e.g., `mlx5_core` ConnectX-4/5 Lx or Microsoft MANA).
- **Bottleneck Trap**:
  - When attaching Soft-RoCE via `rdma link add rxe0 type rxe netdev eth0`, packet transmission flows through the `hv_netvsc` synthetic path if VF steering is bypassed, or conversely, if XDP (`xdp_agg.bpf.o` in D4) is attached in generic mode (`XDP_FLAGS_SKB_MODE`) to `eth0`, packets arriving on the SR-IOV VF slave interface may bypass the master device's generic XDP hook depending on kernel `netvsc_vf_xmit` bonding!
  - **Verification Rule for D4 on Azure**: Always run single-host D4 XDP experiments across the deterministic `veth` + `adder_br0` topology created by `sudo ./scripts/netns_rxe_cluster.sh setup`, where `XDP_FLAGS_SKB_MODE` on `veth<r>_br` is guaranteed to intercept every UDP packet regardless of cloud NIC bonding.

### 4.2 Hypervisor vCPU Steal Time & SMT Sibling Contention on `Standard_D4s_v5`
- An Azure `Standard_D4s_v5` instance provides **4 vCPUs**, which map to **2 physical Intel Xeon Platinum 8370C (Ice Lake) cores with Hyper-Threading (SMT) enabled** (vCPUs `0,1` share Physical Core A; vCPUs `2,3` share Physical Core B).
- **Bottleneck Trap**:
  - When all 4 ranks spin at $100\%$ CPU inside `ibv_poll_cq()` with `_mm_pause()`, vCPU 0 and vCPU 1 compete for the **same physical execution ports and L1/L2 cache** on Physical Core A, while the kernel's `rxe` softirq threads (`ksoftirqd/0..3`) also compete for those same 2 physical cores!
  - In D3 (`straggler_bench`), if Rank 0 and Rank 2 land on SMT sibling vCPUs (`0` and `1`), injecting a busy-spin software delay on Rank 2 steals execution cycles from its SMT sibling Rank 0, artificially slowing down Rank 0 as well.
  - **Remedy**: Use `cgroups v2` CPU quota throttling (`sudo ./scripts/inject_straggler_chaos.sh --rank 2 cgroup-throttle 25`) or `tc netem` packet delay (`netem-delay 500`) in `--mode netns` so the straggler delay does not starve the sibling hyperthread's execution units.

---

## 5. Pre-Experiment Checklist for `docs/analyses/gap_analysis.md` (Entries 002, 003, 004)

Before launching `./scripts/run_d2_d3_d4_sweeps.sh`, verify the following 6 invariants:

1. ** Bypass `rxe_loopback()` for `tc netem` and `XDP`**:
   Always run `sudo ./scripts/netns_rxe_cluster.sh setup --nodes 4` before testing `tc qdisc netem` (D3) or `xdp_agg.bpf.o` (D4). Verify with `sudo ./scripts/netns_rxe_cluster.sh status` that `rxe_ns0`..`rxe_ns3` report `STATE ACTIVE`.
2. **Enforce Homogeneous Core Pinning**:
   - Profile 1 (`i3-1220P`): Pin to `4, 5, 6, 7` (Gracemont E-core Cluster 0).
   - Profile 2 (`AMD A9-9425`): Record in `gap_analysis.md` that $N=4$ on 2 physical cores incurs $2\times$ CFS time-slicing ($4\ \text{ms}$ quantum at $250\ \text{Hz}$).
   - Profile 3 (`Azure D4s_v5`): Pin `0, 1, 2, 3` and record SMT sibling topology from `lscpu -e`.
3. **Prevent Soft-RoCE UDP Socket Buffer Drops at $\ge 4\ \text{MB}$**:
   Raise `net.core.rmem_max` and `net.core.rmem_default` to $\ge 16\ \text{MB}$ (or use `--mtu 4200` on `netns_rxe_cluster.sh` for $4096\ \text{B}$ RoCE active MTU) so $16\ \text{MB}$ collectives do not suffer UDP tunnel buffer drops.
4. **Enforce the Credit-Loop Invariant (`min_rnr_timer`)**:
   Never post an `IBV_WR_SEND` chunk before a pre-posted `ibv_post_recv` and credit token confirm receiver readiness; otherwise a single RNR NAK stalls the QP in hardware/kernel retry timers and destroys $P_{99.9}$ tail latency.
5. **Verify D3 Conservation & Epoch Synchrony Invariants**:
   Confirm that across every epoch transition at round $R_{\text{switch}} \ge k + 2$, the rebalanced schedule satisfies $\sum_{i=0}^{N-1} c_i = C_{\text{total}} = 16$ and no rank switches mid-round.
6. **Verify D4 Q16.16 Overflow Guard (`ckd_add`)**:
   Confirm that fixed-point scaling ($S_{\text{scale}} = 2^{16} = 65{,}536$) satisfies $N \times V_{\max} \times 65{,}536 < 2^{31} - 1$ ($\implies |V_{\max}| < 4{,}095.99$ for $N=8$) with zero overflows recorded by C23 `ckd_add`.

# Project Adder — Adversarial Protocol Red-Team Audit (D2, D3, D4)

> **Document Scope**: Deep adversarial systems analysis of subtle mathematical, concurrency, RDMA hardware state-machine, and Linux kernel eBPF verifier traps across **D2 (`allreduce/`)**, **D3 (`straggler/`)**, and **D4 (`innet_agg/`)**.  
> **Companion Formal Specs**:
> - [spsc_credit_flow.tla](file:///d:/Code/MultiArch/Adder/docs/specs/spsc_credit_flow.tla) — TLA+ / PlusCal specification of RDMA SPSC credit flow control and double-buffered staging slot safety.
> - [epoch_straggler_sync.tla](file:///d:/Code/MultiArch/Adder/docs/specs/epoch_straggler_sync.tla) — TLA+ specification of asynchronous epoch-based straggler schedule transitions and split-brain conditions.

---

## Executive Risk Matrix

| ID | Deliverable & Component | Vulnerability Class | Failure Symptom if Triggered | Severity |
| :--- | :--- | :--- | :--- | :--- |
| **D3-T1** | [detector.cc](file:///d:/Code/MultiArch/Adder/straggler/detector.cc) | Statistical Self-Poisoning | Straggler latency step-jump inflates $\sigma_t$ so rapidly that `consecutive_slow_rounds` resets before reaching $3$; straggler is **never detected**. | **CRITICAL** |
| **D3-T2** | [scheduler.cc](file:///d:/Code/MultiArch/Adder/straggler/scheduler.cc) & [main.cc](file:///d:/Code/MultiArch/Adder/straggler/main.cc) | Topology / Work-Conservation Mismatch | Rebalancing `[4,4,4,4]` $\to$ `[5,5,2,4]` fails to remove Rank 2 from a strict lockstep ring critical path, or loses remainder chunks (`sum != total_chunks`). | **CRITICAL** |
| **D3-T3** | [scheduler.cc](file:///d:/Code/MultiArch/Adder/straggler/scheduler.cc) & [main.cc](file:///d:/Code/MultiArch/Adder/straggler/main.cc) | Distributed Split-Brain at Round $R$ | If TCP control plane jitter exceeds $(R - r_{\text{curr}}) \cdot T_{\text{round}}$, ranks enter Round $R$ with mismatched chunk schedules and deadlock. | **HIGH** |
| **D2-T1** | [ring.cc](file:///d:/Code/MultiArch/Adder/allreduce/ring.cc) & [tree.cc](file:///d:/Code/MultiArch/Adder/allreduce/tree.cc) | Shared CQ Demux & DMA Overwrite Race | Single-slot `staging_mr_` corrupted by step $k+1$ DMA during step $k$ SIMD `vector_add`, or RNR NAK retry storms from unposted receives. | **CRITICAL** |
| **D2-T2** | [main.cc](file:///d:/Code/MultiArch/Adder/allreduce/main.cc) (Step 6) | $N$-Rank TCP Bootstrap Deadlock | Simultaneous blocking `connect()` around the ring hangs indefinitely; single-host loopback ranks collide on port `18515` (`EADDRINUSE`). | **HIGH** |
| **D4-T1** | [xdp_agg.bpf.c](file:///d:/Code/MultiArch/Adder/innet_agg/xdp_agg.bpf.c) | eBPF Verifier, Concurrency & L4 Checksum | Variable `ip->ihl * 4` bounds rejection, multi-core torn map increments, multi-chunk map aliasing, and silent UDP drop on `XDP_TX` due to stale `udp->check`. | **CRITICAL** |

---

## 1. D3 Trap #1 — The EMA Variance Self-Poisoning Bug ([straggler/detector.cc](file:///d:/Code/MultiArch/Adder/straggler/detector.cc))

### 1.1 The Trap Mechanics
In [detector.cc](file:///d:/Code/MultiArch/Adder/straggler/detector.cc), `StragglerDetector::record_completion(node_rank, latency_ns)` tracks an Exponential Moving Average (EMA) of each node's mean latency $\mu_t$ (`ema_mean`) and variance $\sigma_t^2$ (`ema_var`) using smoothing factor $\alpha \in (0, 1)$ (default $\alpha = 0.2$) and threshold multiplier $k = \text{sigma\_threshold} = 2.0$. A rank is flagged as a straggler only after **3 consecutive slow rounds** (`consecutive_slow_rounds >= 3`) where:

$$L_t > \mu_{\text{ref}} + k \cdot \sigma_{\text{ref}}$$

A naive implementation falls into one of two closely related mathematical traps using the standard exponential recurrence:

$$\delta_t = L_t - \mu_{t-1}$$

$$\mu_t = \mu_{t-1} + \alpha \delta_t$$

$$\sigma_t^2 = (1 - \alpha)\left(\sigma_{t-1}^2 + \alpha \delta_t^2\right)$$

1. **Failure Mode A (Post-Update Threshold Evaluation)**: Updating `ema_mean` ($\mu_t$) and `ema_var` ($\sigma_t^2$) *first*, and then comparing the current sample $L_t$ against the newly updated threshold $T_t = \mu_t + k\sigma_t$.
2. **Failure Mode B (Unconditional Variance Adaptation Across the 3-Round Window)**: Comparing $L_t$ against the *pre-update* threshold $T_{t-1} = \mu_{t-1} + k\sigma_{t-1}$, **but still folding the anomalous sample $L_t$ into $\mu_t$ and $\sigma_t^2$ on Rounds 1 and 2**.

Both failure modes make it mathematically impossible for `consecutive_slow_rounds` to reach `3` under a sustained step-function straggler delay!

---

### 1.2 Rigorous Mathematical Proof with Concrete Numbers

Assume a healthy node operates at steady-state baseline latency $\mu_0 = 100\ \mu\text{s}$ with baseline standard deviation $\sigma_0 = 2\ \mu\text{s}$ ($\sigma_0^2 = 4\ \mu\text{s}^2$), threshold multiplier $k = 2.0$, and smoothing factor $\alpha \in [0.1, 0.5]$.

At Round $t = 1$, `StragglerInjector` activates a $400\ \mu\text{s}$ fault so the node's observed latency step-jumps to $L_1 = L_2 = L_3 = 500\ \mu\text{s}$ ($\delta_1 = L_1 - \mu_0 = 400\ \mu\text{s}$).

#### Proof of Failure Mode A (Post-Update Evaluation)
Suppose the threshold test is evaluated *after* updating $\mu_1$ and $\sigma_1^2$ on Round 1:

$$\mu_1 = \mu_0 + \alpha \delta_1$$

$$\sigma_1 = \sqrt{(1 - \alpha)\sigma_0^2 + \alpha(1 - \alpha)\delta_1^2} > \sqrt{\alpha(1 - \alpha)} \cdot \delta_1 \quad (\text{since } \sigma_0^2 > 0)$$

Therefore, the post-update threshold $T_1 = \mu_1 + k\sigma_1$ exceeds $L_1 = \mu_0 + \delta_1$ whenever:

$$T_1 - L_1 = (\mu_0 + \alpha\delta_1 + k\sigma_1) - (\mu_0 + \delta_1) > \left(\alpha - 1 + k\sqrt{\alpha(1 - \alpha)}\right)\delta_1 \ge 0$$

For $k = 2$, solve $\alpha - 1 + 2\sqrt{\alpha(1 - \alpha)} \ge 0$:

$$2\sqrt{\alpha(1 - \alpha)} \ge 1 - \alpha \iff 4\alpha(1 - \alpha) \ge (1 - \alpha)^2 \iff 5\alpha \ge 1 \iff \alpha \ge 0.2$$

Substituting our exact baseline parameters ($\mu_0 = 100\ \mu\text{s}, \sigma_0 = 2\ \mu\text{s}, L_1 = 500\ \mu\text{s}, \alpha = 0.2$):
- $\delta_1 = 500 - 100 = 400\ \mu\text{s}$
- $\mu_1 = 100 + 0.2(400) = 180.00\ \mu\text{s}$
- $\sigma_1^2 = 0.8 \times \left(4 + 0.2 \times 400^2\right) = 0.8 \times 32,004 = 25,603.20\ \mu\text{s}^2 \implies \sigma_1 = 160.01\ \mu\text{s}$
- Post-update threshold on Round 1:

$$T_1 = \mu_1 + 2\sigma_1 = 180.00 + 2(160.01) = 500.02\ \mu\text{s} > 500.00\ \mu\text{s}$$

Because $L_1 = 500.00\ \mu\text{s} < 500.02\ \mu\text{s}$, **Round 1 is not even classified as slow** (`consecutive_slow_rounds` remains `0`)! For larger $\alpha$, e.g. $\alpha = 0.5$, $\mu_1 = 300\ \mu\text{s}, \sigma_1 = 200.005\ \mu\text{s}, T_1 = 700.01\ \mu\text{s} \gg 500\ \mu\text{s}$.

#### Proof of Failure Mode B (Pre-Update Evaluation, Unconditional EMA Update Across Rounds 1–3)
Now suppose the engineer fixes the ordering so $L_t$ is compared against the **pre-update** threshold $T_{t-1} = \mu_{t-1} + 2\sigma_{t-1}$, and then updates $(\mu_t, \sigma_t^2)$ using $L_t$. Look at the trajectory across Rounds 1, 2, and 3:

| Round $t$ | Observed $L_t$ ($\mu\text{s}$) | Pre-Update $\mu_{t-1}$ ($\mu\text{s}$) | Pre-Update $\sigma_{t-1}$ ($\mu\text{s}$) | Pre-Update Threshold $T_{t-1} = \mu_{t-1} + 2\sigma_{t-1}$ | Test $L_t > T_{t-1}$? | `consecutive_slow_rounds` | Post-Round Updated $(\mu_t, \sigma_t)$ |
| :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **$\alpha = 0.2$** | | | | | | | |
| **1** | $500.0$ | $100.00$ | $2.00$ | **$104.00\ \mu\text{s}$** | **PASS** ($500 > 104$) | `1` | $\mu_1 = 180.00,\ \sigma_1 = 160.01$ |
| **2** | $500.0$ | $180.00$ | $160.01$ | **$500.02\ \mu\text{s}$** | **FAIL** ($500 \le 500.02$) | **`0` (RESET!)** | $\mu_2 = 244.00,\ \sigma_2 = 192.01$ |
| **3** | $500.0$ | $244.00$ | $192.01$ | **$628.02\ \mu\text{s}$** | **FAIL** ($500 \le 628.02$) | **`0`** | $\mu_3 = 295.20,\ \sigma_3 = 199.78$ |
| **$\alpha = 0.15$** | | | | | | | |
| **1** | $500.0$ | $100.00$ | $2.00$ | **$104.00\ \mu\text{s}$** | **PASS** ($500 > 104$) | `1` | $\mu_1 = 160.00,\ \sigma_1 = 142.84$ |
| **2** | $500.0$ | $160.00$ | $142.84$ | **$445.68\ \mu\text{s}$** | **PASS** ($500 > 445.68$) | `2` | $\mu_2 = 211.00,\ \sigma_2 = 179.16$ |
| **3** | $500.0$ | $211.00$ | $179.16$ | **$569.32\ \mu\text{s}$** | **FAIL** ($500 \le 569.32$) | **`0` (RESET!)** | $\mu_3 = 254.35,\ \sigma_3 = 194.88$ |
| **$\alpha = 0.10$** | | | | | | | |
| **1** | $500.0$ | $100.00$ | $2.00$ | **$104.00\ \mu\text{s}$** | **PASS** ($500 > 104$) | `1` | $\mu_1 = 140.00,\ \sigma_1 = 120.01$ |
| **2** | $500.0$ | $140.00$ | $120.01$ | **$380.03\ \mu\text{s}$** | **PASS** ($500 > 380.03$) | `2` | $\mu_2 = 176.00,\ \sigma_2 = 156.93$ |
| **3** | $500.0$ | $176.00$ | $156.93$ | **$489.86\ \mu\text{s}$** | *Barely passes if noiseless; fails if $\sigma_0 \ge 16\ \mu\text{s}$ or $L_3 \le 489\ \mu\text{s}$* | *Fragile; resets to `0` on Round 4 ($T_3 = 561.7\ \mu\text{s}$)* | $\mu_3 = 208.40,\ \sigma_3 = 176.65$ |

> [!CAUTION]
> **Why This Happens**: The quadratic term $\alpha(1-\alpha)\delta_1^2$ injects $(400\ \mu\text{s})^2 = 160,000\ \mu\text{s}^2$ into `ema_var` on the very first slow round, multiplying $\sigma$ by $80\times$ (from $2\ \mu\text{s}$ to $160\ \mu\text{s}$). By Round 2 or Round 3, the detector's $2\sigma$ envelope has expanded to $> 500\ \mu\text{s}$, swallowing the straggler anomaly before the 3-round confirmation counter can trip! Furthermore, even if $\alpha = 0.10$ barely reaches `consecutive_slow_rounds == 3` on Round 3, by Round 4 $T_3 = 561.7\ \mu\text{s} > 500\ \mu\text{s}$, so `consecutive_slow_rounds` immediately resets to `0` and `is_straggler` flips back to `false`!

---

### 1.3 Two Clean Architectural Fixes

1. **Fix A — Pre-Update Threshold Evaluation + Outlier Gating (Baseline Freeze During Anomaly)**:
   - **Invariant**: Always evaluate whether $L_t > \mu_{t-1} + k \cdot \max(\sigma_{t-1}, \sigma_{\min})$ **before** mutating `ema_mean` or `ema_var`.
   - **Outlier Gating**: When a sample breaches the threshold, increment `consecutive_slow_rounds` and **do not fold the anomalous $\delta_t^2$ at full weight $\alpha$ into the baseline reference frame** (either freeze `ema_mean` / `ema_var` while `consecutive_slow_rounds > 0`, or clamp update weight to $\alpha_{\text{outlier}} \ll \alpha$, e.g. $0.005$). Only normal rounds update the healthy baseline $(\mu, \sigma^2)$ at rate $\alpha$.
   - **Cold-Start Noise Floor ($\sigma_{\min}$)**: Notice in [detector.cc](file:///d:/Code/MultiArch/Adder/straggler/detector.cc#L20-L24) that after the first observation, `ema_var = 0.0`. If Round 2 is even $+1\ \text{ns}$ slower than Round 1 ($100,001\ \text{ns} > 100,000\ \text{ns} + 2 \times 0$), a zero variance floor triggers a false anomaly! Enforce a minimum standard deviation floor (e.g., $\sigma_{\text{eff}} = \max(\sqrt{\text{ema\_var}}, 0.05 \cdot \text{ema\_mean})$) or a warmup sample count before arming threshold checks.

2. **Fix B — Cross-Rank Spatial Reference (Peer Median / Modified Z-Score)**:
   - Because Coordinator Rank 0 observes the completion latencies $\{L_t^{(0)}, L_t^{(1)}, \dots, L_t^{(N-1)}\}$ of all $N$ ranks in Round $t$, comparing rank $r$ against the **spatial peer distribution** (or updating a shared healthy cluster baseline from the median / non-straggling ranks) prevents a persistently slow rank from normalizing its own fault.

---

## 2. D3 Trap #2 — Ring vs. Chunk-Ownership Topology Mismatch ([straggler/scheduler.cc](file:///d:/Code/MultiArch/Adder/straggler/scheduler.cc) & [straggler/main.cc](file:///d:/Code/MultiArch/Adder/straggler/main.cc))

### 2.1 Why a Lockstep Unidirectional Ring Cannot Skip a Node via `chunks_per_node` Alone
In a classical $N$-node Ring All-Reduce ([ring.cc](file:///d:/Code/MultiArch/Adder/allreduce/ring.cc)), the tensor of size $S$ is divided into $N$ segments. In every step $k \in \{0, \dots, N-2\}$ of Scatter-Reduce and every step of All-Gather, **every rank $r$ simultaneously sends one segment to $(r+1) \bmod N$ and receives one segment from $(r-1+N) \bmod N$**.
- Every single segment must traverse all $N-1$ directed ring links to accumulate contributions from all $N$ ranks.
- Consequently, the latency of every ring step is bounded by the slowest link/node in the ring:

$$T_{\text{ring-step}} = \max_{r \in \{0, \dots, N-1\}} t_r \implies T_{\text{RingAllReduce}} = 2(N - 1) \cdot \max_{r} t_r$$

If Rank 2 injects a $500\ \mu\text{s}$ stall on every ring step it participates in, simply changing a counter `chunks_per_node` from `[4, 4, 4, 4]` to `[5, 5, 2, 4]` while still routing every chunk through a 4-hop lockstep ring **does not reduce round latency at all**—Rank 3 still stalls waiting for Rank 2 on every hop!

### 2.2 Valid Collective Topologies Where `chunks_per_node = [5, 5, 2, 4]` Eliminates the Straggler Bottleneck
Look at the parameters in [straggler/main.cc](file:///d:/Code/MultiArch/Adder/straggler/main.cc#L17-L18): `world_size = 4`, `total_chunks = 16` ($C = 16 = 4N$). For `ChunkAllocationSchedule::chunks_per_node` to physically reduce collective tail latency when Rank 2 is throttled from $4$ chunks to $2$ chunks:

```mermaid
flowchart LR
    subgraph Epoch0["Epoch 0: Static Balanced Schedule [4, 4, 4, 4]"]
        direction TB
        E0_R0["Rank 0 (Fast): Owns 4 chunks"]
        E0_R1["Rank 1 (Fast): Owns 4 chunks"]
        E0_R2["Rank 2 (Straggler +500us): Owns 4 chunks"]
        E0_R3["Rank 3 (Fast): Owns 4 chunks"]
    end
    subgraph Epoch1["Epoch 1 (Round >= R): Rebalanced Schedule [5, 5, 2, 4]"]
        direction TB
        E1_R0["Rank 0 (Fast): Owns 5 chunks (+1)"]
        E1_R1["Rank 1 (Fast): Owns 5 chunks (+1)"]
        E1_R2["Rank 2 (Straggler): Owns 2 chunks (-2)"]
        E1_R3["Rank 3 (Fast): Owns 4 chunks (+0)"]
    end
    Epoch0 -->|"3 slow rounds -> Broadcast (E=1, R=r+2)"| Epoch1
```

There are two architecturally sound execution models for [straggler/main.cc](file:///d:/Code/MultiArch/Adder/straggler/main.cc):

1. **Model 1 — Chunk-Owner / Rooted Reduction Semantics (Direct-Peer Scatter-Reduce + Broadcast)**:
   - The tensor is sliced into `total_chunks` ($C = 16$) fine-grained chunks.
   - `chunks_per_node[r]` defines the number of chunks for which **Rank $r$ serves as the designated Reduction Owner (root accumulator and broadcaster)** during the current epoch.
   - Because Rank 2's CPU/memory pipeline is throttled (`StragglerInjector`), offloading 2 of Rank 2's owned chunks to Ranks 0 and 1 shifts the heavy $N$-way receive accumulation, SIMD `vector_add`, and fan-out broadcast work off Rank 2 onto fast nodes.
2. **Model 2 — Pipelined Micro-Batch Waves with Straggler Bypass Links**:
   - The reduction runs in $C = 16$ micro-chunk waves (or variable-sized slice partitions proportional to `chunks_per_node[r] / total_chunks`).
   - During the offloaded waves, fast nodes aggregate over a bypass sub-ring / direct QP (`Rank 1 -> Rank 3`) or reduce asymmetrically-sized tensor partitions so Rank 2's compute/DMA duty cycle is cut by $50\%$.

### 2.3 Secondary Arithmetic Traps in `AdaptiveScheduler::rebalance()`
When implementing [scheduler.cc](file:///d:/Code/MultiArch/Adder/straggler/scheduler.cc#L21-L45), guard against three boundary conditions that violate the **Conservation Invariant** ($\sum_{r=0}^{N-1} \text{chunks\_per\_node}[r] = C_{\text{total}}$):
1. **Integer Remainder Loss (`removed_chunks % num_fast_nodes != 0`)**:
   - Suppose `chunks_per_node = [4, 4, 4, 4]`. Rank 2 is detected as a straggler and its allocation is halved: $4 \to 2$ ($\text{removed} = 2$).
   - There are $F = 3$ fast nodes (`Ranks 0, 1, 3`). Integer division gives `2 / 3 = 0`! If you only add `removed / F` to each fast node, the schedule becomes `[4, 4, 2, 4]` with sum $14 \ne 16$!
   - You **must** distribute `base_add = removed / F` to all fast nodes AND distribute the remainder `rem = removed % F` one chunk at a time to the first `rem` fast nodes (yielding `[5, 5, 2, 4]`, sum $= 16$).
2. **All-Straggler Degeneracy ($F = 0$)**:
   - If a system-wide pause causes all $N$ ranks to trip `is_straggler == true` simultaneously, $F = 0$. Dividing by `F` causes a fatal `SIGFPE` divide-by-zero, and any removed chunks have no fast recipient. If $F == 0$ (or $F == N$), `rebalance()` must preserve the current valid schedule unchanged.
3. **Repeated Rebalance Decay Trap**:
   - Look at [straggler/main.cc](file:///d:/Code/MultiArch/Adder/straggler/main.cc#L111-L115): `if (cfg.enable_mitigation && detector.check_and_update_stragglers())` runs on every round!
   - If `rebalance()` starts from `current_schedule_.chunks_per_node` and triggers again on Round $r+1$ while Rank 2 is still flagged (or before Epoch $E+1$ has even taken effect at $R = r + 2$), it will halve Rank 2 again ($4 \to 2 \to 1$) and spawn redundant epochs on every consecutive round!
   - **Guard**: Enforce an epoch cooldown (`current_round >= active_schedule.start_round + cooldown_rounds`) or reset `consecutive_slow_rounds = 0` upon scheduling an epoch transition so the scheduler evaluates the efficacy of Epoch $E+1$ before emitting Epoch $E+2$.

---

## 3. D2 Trap #1 — Shared CompletionQueue `wr_id` Demultiplexing & Credit Deadlocks ([allreduce/ring.cc](file:///d:/Code/MultiArch/Adder/allreduce/ring.cc), [tree.cc](file:///d:/Code/MultiArch/Adder/allreduce/tree.cc))

### 3.1 Why D1's CQ Polling Loop Breaks in D2
In D1 (`pingpong.cc`), a single `QueuePair` existed per process, and traffic followed a half-duplex stop-and-wait token protocol (Client sent Ping, then waited for Pong; Server waited for Ping, then sent Pong). Every `ibv_poll_cq` call returned the single expected CQE.

In D2 ([ring.cc](file:///d:/Code/MultiArch/Adder/allreduce/ring.cc) and [tree.cc](file:///d:/Code/MultiArch/Adder/allreduce/tree.cc)), all `PeerLink` instances on a rank (`qp_next_` and `qp_prev_` in Ring; `qp_parent_`, `qp_left_`, and `qp_right_` in Tree) are bound to a **single `shared_cq`**. During every step $k$:
1. Full-duplex traffic is in flight simultaneously: an outbound `IBV_WR_SEND` on `qp_next_` and an inbound `IBV_WR_RECV` on `qp_prev_`.
2. **Arbitrary CQE Ordering**: Depending on OS scheduling and wire propagation, `ibv_poll_cq` may dequeue the `SEND` CQE first, the `RECV` CQE first, or both together.
3. **Cross-Step Pipelining Overlap**: Once Rank $(r-1)$ observes both its Step $k$ CQEs, it immediately enters Step $k+1$ and posts its Step $k+1$ `SEND` to us. If our pre-posted Step $k+1$ `RECV` is already queued in `qp_prev_`, the incoming Step $k+1$ `RECV` CQE can arrive on `shared_cq` **before** our own Step $k$ `SEND` CQE to Rank $(r+1)$ completes!

### 3.2 Deterministic 64-Bit `wr_id` Bitfield Encoding
Never leave `wr.wr_id = 0` or use bare integers `1` and `2`. Encode a structured 64-bit descriptor into every `ibv_send_wr::wr_id` and `ibv_recv_wr::wr_id`:

```
 63                              32 31            16 15       8 7          0
+----------------------------------+----------------+----------+------------+
|        step_or_round (32b)       | peer_link (16b)| op (8b)  |  slot (8b) |
+----------------------------------+----------------+----------+------------+
```

- **Bits `[63:32]` (`step_or_round`)**: Monotonic collective step index $k \in [0, 2N - 3]$ (or tree phase `{1, 2}`).
- **Bits `[31:16]` (`peer_link`)**: Peer rank or link role (`0 = NEXT`, `1 = PREV`, `2 = PARENT`, `3 = LEFT_CHILD`, `4 = RIGHT_CHILD`).
- **Bits `[15:8]` (`op`)**: Operation tag (`0x01 = SEND`, `0x02 = RECV`).
- **Bits `[7:0]` (`slot`)**: Staging buffer slot index (`0` or `1` for double-buffering).

When polling `shared_cq`, inspect `wc.status != IBV_WC_SUCCESS` first (reporting `ibv_wc_status_str(wc.status)` and the decoded `wr_id` fields on failure), then demultiplex by `(op, peer_link, step, slot)`.

### 3.3 The Single-Buffer `staging_mr_` DMA Overwrite Race vs. RNR NAK Deadlock

Consider what happens at the boundary between Step $k$ and Step $k+1$ in `RingAllReduce::execute()` Phase 1 (Scatter-Reduce):

```mermaid
sequenceDiagram
    participant Prev as Upstream Rank (r-1)
    participant NIC as Rank r NIC (qp_prev_ + staging_mr_)
    participant CPU as Rank r CPU (SIMD vector_add)

    Note over NIC: DANGER: Suppose 2 Recv WRs both point to staging_mr_[0]
    Prev->>NIC: Step k SEND arrives -> DMA writes staging_mr_[0]
    NIC->>CPU: Step k RECV CQE posted to shared_cq
    CPU->>NIC: CPU begins vector_add(tensor[chunk_k], staging_mr_[0])
    Prev->>NIC: Prev finishes Step k early, posts Step k+1 SEND!
    NIC->>NIC: Step k+1 DMA overwrites staging_mr_[0] WHILE CPU reads it!
    Note over CPU: SILENT DATA CORRUPTION (sum != N*(N+1)/2)
```

You face a classic **two-sided RDMA dilemma**:
- **If you pre-post multiple `ibv_recv_wr`s pointing to the SAME single-chunk `staging_mr_` address**: A slightly faster upstream neighbor $(r-1)$ entering Step $k+1$ will DMA-overwrite `staging_mr_` while your CPU is still executing `vector_add_int32` on Step $k$'s data!
- **If you only post 1 `ibv_recv_wr` at a time and wait until `vector_add_int32` finishes before calling `ibv_post_recv` for Step $k+1$**: If upstream neighbor $(r-1)$ finishes `vector_add` even $500\ \text{ns}$ earlier than you and posts its Step $k+1$ `ibv_post_send`, its packet arrives at your `qp_prev_` while your Receive Queue is **empty (`0` posted WRs)**. The RoCEv2/IB hardware immediately replies with an **RNR (Receiver Not Ready) NAK**, stalling the wire for `min_rnr_timer` ($\ge 640\ \mu\text{s}$) or crashing the QP with `IBV_WC_RNR_RETRY_EXC_ERR`!
- **In `TreeAllReduce::execute()` Phase 1**: An internal tree node has **two children** (`qp_left_` and `qp_right_`) that transmit their sub-tree reductions up to the parent simultaneously. If the parent posts receive WRs on `qp_left_` and `qp_right_` pointing to the **same** `staging_mr_` base address, the two children's concurrent DMAs will overwrite each other in memory!

#### The Clean Architectural Solution: Double-Buffered Staging Slots
1. **In `RingAllReduce` (Phase 1 Scatter-Reduce)**:
   - Allocate `staging_mr_` with size **`2 * chunk_size`** (two slots: `slot 0` at offset `0` and `slot 1` at offset `chunk_size`), or acquire 2 chunks from `FreeListMemoryPool`.
   - In `setup_mesh()`, pre-post 2 receive WRs on `qp_prev_`: `slot 0` for Step $0$ and `slot 1` for Step $1$.
   - During Step $k$:
     - Incoming data for Step $k$ lands deterministically in `slot = k & 1`.
     - Even if upstream Rank $(r-1)$ races ahead into Step $k+1$, its Step $k+1$ packet lands in `slot = (k + 1) & 1`, leaving `slot = k & 1` completely untouched during `vector_add`!
     - As soon as `vector_add` on `slot = k & 1` completes, immediately re-post `ibv_post_recv` for `slot = k & 1` (which will serve Step $k+2$) before advancing.
2. **In `RingAllReduce` (Phase 2 All-Gather)**:
   - No staging buffer or `vector_add` is needed! Every incoming chunk in All-Gather is already fully reduced and writes to a **disjoint** destination offset `tensor_mr_ + recv_chunk_idx * chunk_size`. You can pre-post receives directly into the target `tensor_mr_` chunk slots.
3. **In `TreeAllReduce` (Phase 1 Reduce)**:
   - Allocate `staging_mr_` with size **`2 * total_bytes`**: bind `qp_left_` receives to `[0, total_bytes)` (`slot 0`) and `qp_right_` receives to `[total_bytes, 2 * total_bytes)` (`slot 1`). Both children can DMA concurrently at full line rate with zero aliasing.

---

## 4. D2 Trap #2 — $N$-Rank TCP Ring/Tree Bootstrap Deadlock ([allreduce/main.cc](file:///d:/Code/MultiArch/Adder/allreduce/main.cc) Step 6)

### 4.1 Trap A: Single-Host Loopback Port Collision (`EADDRINUSE`)
When testing $N = 4$ or $N = 8$ ranks on a single machine (`--master-ip 127.0.0.1` over SoftRoCE `rxe0`), all $N$ processes share the same loopback network namespace. If every rank attempts to `bind()` a listening socket on `cfg.tcp_port` (`18515`), Rank 0 succeeds and Ranks $1 \dots N-1$ fail with `EADDRINUSE`.

- **Deterministic Port Mapping**: Derive each rank's listening port deterministically from `cfg.tcp_port`:
  $$\text{listen\_port}(r) = \text{base\_port} + r$$
  (or for directed peer edges $(u \to v)$, $\text{port}(u, v) = \text{base\_port} + v \cdot N + u$). Always set `SO_REUSEADDR` before calling `bind()`.

### 4.2 Trap B: Circular Blocking `connect()` / `accept()` Deadlock
In a Ring of $N$ nodes, Rank $r$ must exchange `RemoteEndpoint` metadata (`qpn`, `lid`, `psn`, `gid`, `vaddr`, `rkey`) with both `(r + 1) % N` and `(r - 1 + N) % N`:
- Suppose every rank $r$ executes a helper function that first calls blocking `connect()` + `send()`/`recv()` to `(r + 1) % N`, and only *afterward* creates its listening socket and calls `accept()` from `(r - 1 + N) % N`.
- Every rank blocks waiting for its downstream neighbor to `accept()` (or if `listen()` has not been called yet, every rank gets `ECONNREFUSED`), resulting in a total cycle deadlock:

$$\text{Rank } 0 \xrightarrow{\text{waits on}} \text{Rank } 1 \xrightarrow{\text{waits on}} \dots \xrightarrow{\text{waits on}} \text{Rank } (N-1) \xrightarrow{\text{waits on}} \text{Rank } 0$$

#### Two Deadlock-Free Bootstrap Architectures
1. **Architecture 1 — Listen-First, Then Retry-Connect + Accept**:
   - **Step 6a**: Every rank $r$ creates its listening socket on `base_port + r`, enables `SO_REUSEADDR`, binds, and calls `listen(listen_fd, N)` **before any rank attempts an outbound `connect()`**.
   - **Step 6b**: To establish an undirected link between rank $u$ and rank $v$, enforce a canonical symmetry breaker: e.g., for every directed ring edge $r \to (r+1) \bmod N$, Rank $r$ initiates an outbound `connect()` (retrying on `ECONNREFUSED` with a $1\ \text{ms}$ sleep in case peer $(r+1)$ is still spawning) into peer $(r+1)$'s pre-opened `listen()` backlog (which kernel TCP completes via the 3-way SYN/SYN-ACK/ACK handshake even before peer $(r+1)$ calls userspace `accept()`!), and then calls `accept()` on its own `listen_fd` to receive the connection from $(r-1+N) \bmod N$.
2. **Architecture 2 — Rank-0 Coordinator Star Gather/Scatter**:
   - Rank 0 opens a single listening socket on `cfg.tcp_port` (`18515`).
   - All worker ranks $r \in \{1, \dots, N-1\}$ connect to Rank 0 and send a fixed-size `RankEndpointBundle` containing their `rank` and the `local_endpoint()` structs for their local QPs (`qp_next`, `qp_prev`, or `qp_parent`, `qp_left`, `qp_right`).
   - Once Rank 0 collects bundles from all $N$ ranks, it constructs the global adjacency routing table and broadcasts it back over the same $N-1$ client sockets.

### 4.3 Trap C: The Missing Post-RTR / Pre-RTS Global Synchronization Barrier
Even after `RemoteEndpoint` exchange completes, **do not enter the benchmark loop (`execute()`) immediately after calling `PeerLink::connect_rc()`**!
- If Rank 0 finishes `connect_rc()` and `setup_mesh()` $200\ \mu\text{s}$ before Rank 1 and fires Warmup Round 0's `ibv_post_send`, Rank 1's `qp_prev_` may still be in `IBV_QPS_RESET` or `IBV_QPS_INIT` (or may not have called `setup_mesh()` to pre-post its initial receive WRs yet).
- RoCEv2/IB hardware will silently drop the packet or return an RNR NAK, causing Warmup Round 0 to time out.
- **Invariant**: Every rank must complete `connect_rc()` **and** `setup_mesh()` (pre-posting initial receive WRs), and then execute a 1-byte TCP (or `MPI_Barrier`) "All-QPs-Armed" synchronization barrier before starting `warmup` iteration 0.

---

## 5. D4 Trap #1 — eBPF XDP Verifier Bounds, Concurrency, Endianness, and `XDP_TX` Bounce ([innet_agg/xdp_agg.bpf.c](file:///d:/Code/MultiArch/Adder/innet_agg/xdp_agg.bpf.c))

### 5.1 Variable IP Header Offset (`ip->ihl * 4`) Verifier Bounds Check
In [xdp_agg.bpf.c](file:///d:/Code/MultiArch/Adder/innet_agg/xdp_agg.bpf.c#L60-L63):
```c
struct udphdr *udp = (void *)((void *)ip + (ip->ihl * 4));
if ((void *)(udp + 1) > data_end) {
    return XDP_PASS;
}
```
- **The Verifier Hazard**: `ip->ihl` is a 4-bit unsigned integer (`0..15`). If a malformed or fuzzed packet arrives with `ip->ihl < 5` (e.g., `ip->ihl == 0`), then `ip->ihl * 4 < sizeof(struct iphdr)`, so `udp` points *backward* into the middle of the IP header! Even though `(void *)(udp + 1) <= data_end` holds (because `(void *)(ip + 1) <= data_end` was already proven), reading `udp + 1` or `hdr` at a smaller offset can confuse older kernel BPF verifiers tracking minimum packet offset bounds (`r0_min_value`).
- **Fix**: Explicitly validate `if (ip->ihl != 5) return XDP_PASS;` (or `if (ip->ihl < 5) return XDP_PASS;`) immediately after the `ip + 1 > data_end` check, or compute `udp = (void *)(ip + 1)` when standard 20-byte IPv4 headers (`ihl == 5`) are enforced.

### 5.2 Multi-Chunk Map Aliasing in `grad_accum_map`
Compare the two BPF map definitions in [xdp_agg.bpf.c](file:///d:/Code/MultiArch/Adder/innet_agg/xdp_agg.bpf.c#L20-L34):
- `grad_accum_map` has `max_entries = MAX_GRADIENT_ELEMENTS` (`256`).
- `chunk_counter_map` has `max_entries = 16` (supporting up to 16 distinct `chunk_id`s).
- **The Aliasing Trap**: If workers pipeline chunks `chunk_id = 0` and `chunk_id = 1` concurrently, and `xdp_aggregate_prog` indexes `grad_accum_map` solely by element index `key = i` ($i \in [0, 255]$), then packets belonging to `chunk_id = 1` will accumulate directly into `chunk_id = 0`'s elements!
- **Fix**: Either:
  1. Dimension `grad_accum_map` with `max_entries = 16 * MAX_GRADIENT_ELEMENTS` (`4096`) and index by `key = chunk_id * MAX_GRADIENT_ELEMENTS + i` (after bounds-checking `chunk_id < 16`), **or**
  2. Enforce strict sequential chunk flight (1 active `chunk_id` at a time) and verify `chunk_id < 16`.

### 5.3 Multi-Queue XDP Rx Concurrency & Reset Race
XDP runs in softirq/NAPI context on **every NIC Rx queue concurrently across CPU cores**. If 4 worker nodes transmit UDP packets to port `9999` simultaneously and RSS hashes them across Rx queues 0..3:
1. A non-atomic `*accum += payload[i]` on `BPF_MAP_TYPE_ARRAY` performs a non-locked load-add-store, causing **lost gradient updates** under concurrent execution.
2. A non-atomic `(*counter)++` followed by `if (*counter == hdr->world_size)` can suffer a race where two cores increment `2 -> 3` and `3 -> 4` concurrently, or where `grad_accum_map` is not cleared back to `0` before the next round's packets arrive!
- **Fix**:
  - Use atomic built-ins (`__sync_fetch_and_add(accum, val)`) for gradient accumulation and `new_count = __sync_add_and_fetch(counter, 1)` for arrival counting.
  - When `new_count == world_size`, copy the reduced sums out of `grad_accum_map` into `payload[i]` and reset `*accum = 0` and `*counter = 0` for the next collective round.

### 5.4 Endianness & Fixed-Point Overflow Semantics ([xdp_agg.bpf.c](file:///d:/Code/MultiArch/Adder/innet_agg/xdp_agg.bpf.c) vs. [agg_userspace.c](file:///d:/Code/MultiArch/Adder/innet_agg/agg_userspace.c))
1. **Header & Payload Endianness**:
   - In [xdp_agg.bpf.c](file:///d:/Code/MultiArch/Adder/innet_agg/xdp_agg.bpf.c), `eth->h_proto` and `udp->dest` are checked in network byte order (`bpf_htons(ETH_P_IP)`, `bpf_htons(AGG_PORT)`).
   - For `struct agg_hdr` (`chunk_id`, `seq_num`, `node_id`, `world_size`, `count`) and `__s32 payload[i]`, ensure consistent byte ordering between sender ([agg_test.cc](file:///d:/Code/MultiArch/Adder/innet_agg/agg_test.cc)), userspace aggregator ([agg_userspace.c](file:///d:/Code/MultiArch/Adder/innet_agg/agg_userspace.c)), and XDP (`xdp_agg.bpf.c`). On little-endian x86_64 hosts communicating within a cluster, document whether `agg_hdr` and `payload` use native little-endian fixed-point (`__s32`) or `bpf_ntohl`/`bpf_htonl` (note: in two's complement arithmetic, addition is **not** endian-invariant across byte boundaries because carries propagate from LSB to MSB!).
2. **Signed Fixed-Point Overflow (`stdckdint.h` vs. eBPF)**:
   - In C23 userspace ([agg_userspace.c](file:///d:/Code/MultiArch/Adder/innet_agg/agg_userspace.c)), signed `int32_t` overflow is Undefined Behavior in C unless performed via C23 `ckd_add(&result, a, b)` from `<stdckdint.h>`, which wraps deterministically and returns `true` on overflow so `accum.overflow_count` can be incremented (and saturated to `INT32_MAX` / `INT32_MIN` if desired).
   - Choosing fixed-point scaling factor $2^{16} = 65,536$ (`Q15.16` in `int32_t`) supports values in $[-32768.0, +32767.99998]$ with resolution $1.525 \times 10^{-5}$; ensure the sum of $N$ nodes does not exceed $\pm 32767.0$ or choose a scale factor $S_{\text{scale}} \le \lfloor 2^{31}-1 / (N \cdot \max |g_i|) \rfloor$.

### 5.5 In-Place `XDP_TX` Packet Bounce & The Silent UDP Checksum Drop Trap
Look at the return value at the bottom of [xdp_agg.bpf.c](file:///d:/Code/MultiArch/Adder/innet_agg/xdp_agg.bpf.c#L95): `return XDP_PASS;`.
- **What `XDP_PASS` vs. `XDP_DROP` vs. `XDP_TX` actually does**:
  - **Hybrid Mode (XDP Map Accumulation + Userspace Socket Read, or XDP Pass-On-Completion)**:
    - If `arrivals < world_size`: the packet's gradients have already been accumulated into `grad_accum_map`. Passing intermediate packets up to the Linux socket stack wastes kernel SKB allocation overhead—returning `XDP_DROP` discards absorbed intermediate packets at the driver ring in $< 20\ \text{ns}$!
    - When the final packet arrives (`arrivals == world_size`), writing the fully reduced array from `grad_accum_map` into `payload[0..255]` and returning either `XDP_PASS` (delivering the single completed reduced packet to a local listener socket) or `XDP_TX` (bouncing the reduced packet directly back out the NIC at line rate) completes the aggregation.
  - **If Bouncing via `XDP_TX`**:
    1. **Swap L2 Ethernet MACs**: `eth->h_dest[0..5]` $\leftrightarrow$ `eth->h_source[0..5]`.
    2. **Swap L3 IPv4 Addresses**: `ip->saddr` $\leftrightarrow$ `ip->daddr` (note: swapping two 32-bit fields inside the IPv4 header leaves the 16-bit ones'-complement sum invariant, so `ip->check` remains valid without recomputation!).
    3. **Swap L4 UDP Ports**: `udp->source` $\leftrightarrow$ `udp->dest`.
    4. **CRITICAL — Zero Out `udp->check` (`udp->check = 0`)**:
       - Because you overwrote `payload[0..255]` in place with the summed gradients (and reset `grad_accum_map`), the original sender's L4 UDP checksum stored in `udp->check` no longer matches the packet payload!
       - If you return `XDP_TX` (or `XDP_PASS`!) after modifying `payload[i]` without updating `udp->check`, the receiving kernel's `udp4_lib_rcv()` will verify the checksum, detect a mismatch, increment `UdpInCsumErrors`, and **silently drop the reduced packet**!
       - Under RFC 768 (UDP over IPv4), setting `udp->check = 0` is completely valid and tells the receiver's IPv4 UDP stack that checksum verification is omitted—avoiding a 256-word checksum loop inside eBPF!

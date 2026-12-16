## Project Adder — Engineering Journal

---

## P0: Initial Scaffolding & Homelab Environment Setup — completed

### P0.1: Repository Bootstrap & Early Refactoring (`0ddd4e6`, `35bab5f`) — completed
Initial C++23 project scaffolding across `shared/`, `pingpong/`, `allreduce/`, `straggler/`, and `innet_agg/`, followed by early build and portability fixes.

### P0.2: Homelab Scripts & Parity Setup (`79f67b5`, `9775d3d`, `4dbbd35`) — completed
Environment setup and synchronization scripts configured for the Debian 12 bare-metal homelab node.

---

## D1: RDMA Ping-Pong & Core Verbs RAII (`shared/verbs/`, `pingpong/`) — completed

### D1.1: Hardware Topology Mapping & Soft-RoCE Baseline (`11e7ecc` – `fb0d8cb`) — completed
Verified `rdma_rxe` (`rxe0`, active MTU 1024B) on the Debian 12 bare-metal node (`AMD A9-9425`), mapped CPU topology, and recorded the `ib_send_lat` reference baseline ($P_{50} = 3.11\ \mu\text{s}$ at 64B, target parity envelope $\le 3.73\ \mu\text{s}$).

### D1.2: C++23 RAII Verbs Wrappers (`198fae3`, `135f1c4`) — 7th November
Implemented `DeviceList`, `Context`, `ProtectionDomain`, `MemoryRegion`, `CompletionQueue`, `QueuePair`, and `qp_state` state machine transitions (`RESET -> INIT -> RTR -> RTS`).

Author note (7th November):
Done with the verb wrappers. Will merge branch `verbs-wrappers`. Will be back onto PingPong. Didn't do a smoke test to try out the wrappers. PingPong might be the test itself. Learnt good stuff. Majorly was verbose logs for control plane, std::generic_category().message(errno), cause strerror(errno) isn't thread-safe.

### D1.3: Custom `pingpong` Implementation & Spin-Timeout Guard (`2bd1c0f` – `1c62506`) — completed
Implemented RC/UD data paths, TCP out-of-band QP exchange, and bounded CQ busy-polling in `pingpong/pingpong.cc`.

### D1.4: Debian Bare-Metal Benchmark Datasets & Gap Analysis (`bb9bbe7` – `e996147`) — completed
Recorded 100,000-sample datasets for 64B RC ($P_{50} = 3.176\ \mu\text{s}$, $+2.12\%$ vs `ib_send_lat`), 64B Inline RC ($3.438\ \mu\text{s}$, exposing the $+262\ \text{ns}$ Soft-RoCE DRAM double-copy regression), and 4096B multi-MTU RC ($10.833\ \mu\text{s}$, $+8.44\%$ parity), plus root-caused the $4\ \text{ms}$ 250 Hz Linux scheduler tick tail on dual-core hardware. Merged `feat/D1-PingPong`.

---

## D2: Bandwidth-Optimal Ring All-Reduce & Binary Tree (`allreduce/`)

### D2.0: Multi-Peer Verbs Hardening & Pre-Collective Audit

#### D2.0.1: Collective Signatures & `PeerLink` Migration (`daaa9b8`, `1a86199`) — completed
Retired `allreduce/verbs_qp.*` and migrated multi-peer QP management to `shared/verbs/peer_link.h` sharing a rank-wide `Context`, `ProtectionDomain`, and `CompletionQueue`.

#### D2.0.2: `PeerLink`, `AddressHandle` & Verbs Cleanup (`1fbb730` – `1e87b06`) — completed
Implemented `PeerLink::create()`, `PeerLink::connect_rc()`, and `qp_state::generate_psn()`, added the move-only `AddressHandle` RAII wrapper (`shared/verbs/address_handle.h`), configured CMake build checks, and tidied `CompletionQueue::poll_one()`, `MemoryRegion::register_buffer()`, and `shared/verbs/verbs.h`.

#### D2.0.3: TLA+ Credit Spec, Red-Team Audit & Netns Cluster Tooling (`11c26cf`, `ea545c9`) — completed
Added formal double-buffered SPSC credit specification (`docs/specs/spsc_credit_flow.tla`), red-team and Hockney peer-review analyses (`docs/analyses/`), and the 4-node `veth` + per-netns Soft-RoCE cluster script (`scripts/netns_rxe_cluster.sh`).

#### D2.0.4: Remaining D1 & `shared/verbs` Audit Follow-Ups (Optional Pre-Baseline)

##### D2.0.4.1: Split `RemoteEndpoint` vs Memory Descriptor & RoCEv2 GID Discovery
Separate QP connection identity (`qpn`, `lid`, `psn`, `gid`, `active_mtu`) from memory region keys (`vaddr`, `rkey`) in `shared/verbs/state_transitions.h`, expose `rnr_retry` (for `rnr_retry = 0` validation runs), and add sysfs `RoCE v2` IPv4-mapped GID discovery in `shared/verbs/context.h`.

##### D2.0.4.2: D1 `pingpong.cc` Receive-Posting Race & `--write` / `--write-imm` Modes
Pre-post a receive window and repost `RECV` before `post_send` on the server, add a post-`RTR` TCP ready barrier, support `--write-imm` (`IBV_WR_RDMA_WRITE_WITH_IMM`) and `--write` (`IBV_WR_RDMA_WRITE` + tail-byte `std::atomic_ref` sentinel), and verify clean `p99.9` with `rnr_retry = 0`.

### 3A.1 (D2a): Hockney Alpha-Beta Model & N-Rank CQ Bootstrap — 2026-12-16 18:16

#### 3A.1.1: Hockney Alpha-Beta Crossover Prediction (`docs/analyses/gap_analysis.md`) — 2026-12-16 18:16
Record the Ring ($T_{\text{ring}}(S) = 2(N-1)\alpha + 2\frac{N-1}{N}\beta S$) vs. Binary Tree ($T_{\text{tree}}(S) = 2\log_2(N)\alpha + 2\log_2(N)\beta S$) analytical equations and compute the $N=4$ theoretical crossover payload $S^*(4) = 0.8\,\alpha/\beta$ from D1 `rxe0` latency/bandwidth parameters before running D2 sweeps.

#### 3A.1.2: 64-Bit `wr_id` Bit-Packing & Demultiplexer on `shared_cq` — 2026-12-14 23:07
Define zero-overhead pack/unpack helpers encoding `[63:32] step | [31:16] peer_link | [15:8] op_type (SEND/RECV) | [7:0] slot` into `ibv_send_wr::wr_id` and `ibv_recv_wr::wr_id` so full-duplex completions on `shared_cq` demultiplex deterministically regardless of arrival order.

#### 3A.1.3: Shared Hardware Root & Double-Buffered Memory Registration (`allreduce/main.cc`) — 2026-12-14 23:07
Initialize rank-wide `Context`, `ProtectionDomain`, and `CompletionQueue`, and pre-register page-aligned `tensor_mr` plus double-buffered `staging_mr` (`2 * chunk_bytes` for Ring; `2 * total_bytes` for Tree) outside the hot loop.

#### 3A.1.4: Deadlock-Free N-Rank TCP Bootstrap & Pre-RTS Barrier (`allreduce/main.cc`) — 2026-12-16 18:16
Exchange `RemoteEndpoint` records across all $N$ ranks using deterministic port offsets (or a Rank-0 rendezvous gather/broadcast) with listen-before-connect discipline, transition all active `PeerLink` QPs to `RTS`, and synchronize across a TCP barrier before Round 0. Verify 4 ranks reach `RTS` cleanly on `scripts/netns_rxe_cluster.sh`.

### 3A.2 (D2b): Bandwidth-Optimal Ring All-Reduce (`allreduce/ring.h`, `allreduce/ring.cc`)

#### 3A.2.1: Mesh Binding & Initial Receive Credit Seeding (`RingAllReduce::setup_mesh`)
Bind `qp_next_`, `qp_prev_`, `shared_cq`, `tensor_mr_`, and double-buffered `staging_mr_`, and pre-post initial `RECV` credits on `qp_prev_` matching `docs/specs/spsc_credit_flow.tla` so no sender can trigger an RNR NAK.

#### 3A.2.2: SIMD-Friendly Vector Reduction Kernels (`vector_add_int32`, `vector_add_float`)
Implement cacheline/AVX2-aligned in-place reduction kernels (`dst[i] += src[i]`) with C++23 alignment hints and scalar tail handling for arbitrary chunk element counts, preserving zero heap allocations and bit-exact `int32_t` arithmetic.

#### 3A.2.3: Phase 1 — Scatter-Reduce Pipeline ($N - 1$ Steps)
Across steps $k \in [0, N-2]$, alternate staging slots (`slot = step & 1`), maintain credit flow control before posting `SEND` of chunk $(r - k + N) \pmod N$ to `qp_next_`, poll `shared_cq` for `SEND` and `RECV` completions of chunk $(r - k - 1 + N) \pmod N$ from `qp_prev_`, and accumulate `staging_mr_[slot]` into `tensor_mr_[recv_idx]`.

#### 3A.2.4: Phase 2 — All-Gather Pipeline ($N - 1$ Steps)
Across steps $k \in [0, N-2]$, circulate fully reduced chunks $(r - k + 1 + N) \pmod N$ around the ring with zero-copy `RECV` placement directly into `tensor_mr_[recv_idx]` (bypassing `staging_mr_` and vector addition).

#### 3A.2.5: Multi-Rank & Payload Scaling Verification
Validate bit-exact `int32_t` reduction ($\sum_{r=1}^N r = N(N+1)/2$) and float $\epsilon$-tolerance across $N \in \{2, 4\}$ (clean) and $N = 8$ (oversubscribed stress) from $64\text{ B}$ to $16\text{ MB}$ with zero RNR retries (`rnr_retry = 0`).

### 3A.3 (D2c): Binary Tree All-Reduce & Comparative MPI Sweep (`allreduce/tree.*`, `allreduce/main.cc`)

#### 3A.3.1: Tree Topology Link Binding & Disjoint Staging Slices (`TreeAllReduce::setup`)
Bind nullable `qp_parent_`, `qp_left_`, and `qp_right_` per `TreeTopology::compute(rank, world_size)` and partition `staging_mr_` into disjoint `[0, S)` (left child) and `[S, 2S)` (right child) slices so concurrent child `RECV` DMAs never collide.

#### 3A.3.2: Phase 1 — Bottom-Up Tree Reduction to Root (Rank 0)
Receive full buffers from active left and right children into their respective staging slices, accumulate both into local `tensor_mr_`, and if `rank != 0`, transmit the accumulated buffer up to `qp_parent_`.

#### 3A.3.3: Phase 2 — Top-Down Broadcast to Leaves
If `rank != 0`, receive the final reduced tensor from `qp_parent_` directly into `tensor_mr_`, then forward `tensor_mr_` down to active left and right children.

#### 3A.3.4: Side-by-Side `MPI_Allreduce` Benchmark Harness (`--compare-mpi`)
Wire timed `LatencyHistogram` loops comparing Adder Ring/Tree against `MPI_Allreduce(MPI_IN_PLACE, ...)` under `mpirun --mca btl tcp,self`, targeting $70\text{--}80\%$ of `MPI_Allreduce` effective bandwidth at payload sizes $\ge 1\text{ MB}$.

#### 3A.3.5: 1KB–16MB Crossover Sweep, Plots & Gap Analysis Synthesis
Execute the Ring vs. Tree sweep across $64\text{ B} \to 16\text{ MB}$, generate latency/bandwidth crossover plots via `scripts/plot_results.py` / `scripts/plot_allreduce.py`, and compare the empirical crossover against the `3A.1.1` Hockney $S^*(4)$ prediction in `docs/analyses/gap_analysis.md`.

# Adder Off-Hot-Path Testbed Automation & Provenance Plotting Scripts

This directory contains the Linux network-namespace testbed orchestrator, straggler fault-injection tools, automated benchmark sweep driver, and provenance-aware matplotlib/pandas plotting suite for **Deliverables D1, D2, D3, and D4**.

---

## 1. Script Inventory

| Script | Deliverable | Purpose |
| :--- | :--- | :--- |
| [`netns_rxe_cluster.sh`](netns_rxe_cluster.sh) | D2 / D3 / D4 | Provisions an isolated 4-node (or $N$-node) Linux network-namespace cluster (`adder_ns0`..`adder_ns3`) linked via `veth` pairs to a Linux bridge (`adder_br0`, `10.200.0.10`..`13/24`) with per-namespace Soft-RoCE devices (`rxe_ns0`..`rxe_ns3`). |
| [`inject_straggler_chaos.sh`](inject_straggler_chaos.sh) | D3 | Injects and clears out-of-band OS and network straggler faults on a target rank (`netem-delay`, `netem-loss`, `cgroup-throttle` via cgroups v2 `cpu.max`, `status`, `clear`). |
| [`run_d2_d3_d4_sweeps.sh`](run_d2_d3_d4_sweeps.sh) | D2 / D3 / D4 | Hardware-aware benchmark sweep driver supporting both `--mode local-loopback` and `--mode netns`, automatically pinning homogeneous Gracemont E-cores (`4,5,6,7`) on Intel Core i3-1220P or flagging 2-core oversubscription on AMD A9-9425. |
| [`plot_results.py`](plot_results.py) | D1 / D2 / D3 / D4 | Parses `# provenance:` CSV comment headers emitted by [`shared/latency_harness.h`](../shared/latency_harness.h) and generates all 5 publication figures in `results/plots/`. |

---

## 2. Why Isolated Network Namespaces (`netns_rxe_cluster.sh`) Are Mandatory for `tc netem` & `XDP`

On a single-namespace loopback setup (where all ranks share `rxe0` in the root namespace), the Linux kernel's Soft-RoCE driver (`drivers/infiniband/sw/rxe/rxe_net.c`) detects that the destination IPv4/IPv6 address belongs to a local interface, sets `RXE_LOOPBACK_MASK`, and short-circuits packets through `rxe_loopback(skb)` directly into `rxe_rcv(skb)`.

Because `rxe_loopback()` **completely bypasses `dev_queue_xmit()`**, neither `tc qdisc netem` (egress packet delay/jitter for D3) nor `XDP` ingress hooks (`xdp_agg.bpf.o` for D4) ever trigger on single-namespace loopback!

By placing each rank $r \in \{0, 1, 2, 3\}$ inside `adder_ns<r>` with its own `veth<r>` interface and `rxe_ns<r>` Soft-RoCE instance bridged across `adder_br0`, every RoCEv2 UDP/4791 packet is forced through the full kernel `dev_queue_xmit()` and `veth` ingress datapath.

```bash
# 1. Provision the 4-node isolated Soft-RoCE cluster (1500B Ethernet MTU -> 1024B RoCE active MTU)
sudo ./scripts/netns_rxe_cluster.sh setup --nodes 4 --mtu 1500

# 2. Verify IP addresses, rxe_ns0..rxe_ns3 state, and active qdiscs
sudo ./scripts/netns_rxe_cluster.sh status

# 3. Run an ad-hoc command inside Rank 2's namespace (adder_ns2)
sudo ./scripts/netns_rxe_cluster.sh exec 2 ibv_devinfo -d rxe_ns2

# 4. Tear down all namespaces, veth pairs, Soft-RoCE devices, and bridge
sudo ./scripts/netns_rxe_cluster.sh teardown
```

---

## 3. Injecting Synthetic Stragglers (`inject_straggler_chaos.sh`)

```bash
# Mechanism 1: Kernel packet egress delay + jitter on Rank 2 (adder_ns2 / veth2)
sudo ./scripts/inject_straggler_chaos.sh --rank 2 netem-delay 1000 100

# Mechanism 2: Packet loss (triggers RoCEv2 RC sequence timeout / RNR recovery)
sudo ./scripts/inject_straggler_chaos.sh --rank 2 netem-loss 0.5

# Mechanism 3: cgroups v2 CPU bandwidth throttling (cap Rank 2 at 20% CPU quota = 20000/100000 us)
sudo ./scripts/inject_straggler_chaos.sh --rank 2 cgroup-throttle 20

# Inspect active perturbations
sudo ./scripts/inject_straggler_chaos.sh --rank 2 status

# Restore clean unthrottled baseline
sudo ./scripts/inject_straggler_chaos.sh --rank 2 clear
```

---

## 4. Running Full D2, D3, and D4 Benchmark Sweeps (`run_d2_d3_d4_sweeps.sh`)

```bash
# Preview detected CPU topology & core pinning strategy without running binaries
./scripts/run_d2_d3_d4_sweeps.sh --dry-run

# Run all suites (D2, D3, D4) in fast single-namespace loopback mode
./scripts/run_d2_d3_d4_sweeps.sh --mode local-loopback --suite all --device rxe0

# Run all suites across isolated network namespaces with kernel tc-netem straggler sweeps
sudo ./scripts/netns_rxe_cluster.sh setup --nodes 4
sudo ./scripts/run_d2_d3_d4_sweeps.sh --mode netns --suite all --with-netem-chaos
```

---

## 5. Rendering Provenance-Stamped Plots (`plot_results.py`)

```bash
# Verify the plotting pipeline end-to-end using temporary synthetic data in /tmp
python3 ./scripts/plot_results.py --self-test

# Generate all 5 publication figures in results/plots/ from results/*.csv
python3 ./scripts/plot_results.py --results-dir results --output-dir results/plots
```

### Generated Figures in `results/plots/`
1. **`d1_pingpong_latency_cdf.png`**: Empirical percentile profile ($P_{50} \dots P_{99.99}$) for 64B Standard RC, 64B Inline RC (`+262 ns` Soft-RoCE double-copy inversion), 64B UD, and 4096B Multi-MTU RC against the `ib_send_lat` $+20\%$ parity envelope.
2. **`d2_ring_vs_tree_crossover.png`**: Ring vs. Binary Tree All-Reduce latency and effective Gbps bandwidth across `1 KB .. 16 MB`, highlighting the analytical Hockney $\alpha\text{--}\beta$ crossover $S^*$.
3. **`d2_mpi_parity_bar.png`**: Adder C++23 Ring All-Reduce vs. `OpenMPI MPI_Allreduce (--mca btl tcp,self)` at $1\text{ MB}, 4\text{ MB}, 16\text{ MB}$ against the $70\text{--}80\%+$ parity target band.
4. **`d3_straggler_tail_mitigation.png`**: Static vs. Adaptive Chunk Scheduler $P_{50}/P_{99}/P_{99.9}$ comparison (`200us..2000us` Rank 2 straggler) and round-by-round $2\sigma$ detection & synchronous epoch switch timeline ($R \ge k+2$).
5. **`d4_innet_egress_reduction.png`**: Per-node egress volume ($2\frac{N-1}{N}S$ vs. $S$) and percentage traffic reduction ($0\%, 33.3\%, 42.9\%$) across $N \in \{2, 4, 8\}$ for switch-level eBPF/XDP Q16.16 aggregation.

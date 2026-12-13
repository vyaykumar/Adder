#include <iostream>
#include <vector>
#include <string>
#include <fstream>
#include <cmath>

#include "shared/latency_harness.h"

int main(int argc, char* argv[]) {
    std::cout << "=========================================================\n"
              << " Adder In-Network Aggregation Benchmark Driver (D4)\n"
              << "=========================================================\n";

    size_t chunk_elements = 256;
    uint32_t world_size = 4;
    std::string output_csv = "../results/innet_bytes_per_node.csv";

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--world-size" && i + 1 < argc) {
            world_size = static_cast<uint32_t>(std::stoul(argv[++i]));
        } else if (arg == "--output" && i + 1 < argc) {
            output_csv = argv[++i];
        }
    }

    // Measure bytes sent per node:
    // In standard ring: 2 * (N - 1) / N * S
    // In in-network aggregation: S
    size_t data_bytes = chunk_elements * sizeof(int32_t);
    double ring_bytes = 2.0 * static_cast<double>(world_size - 1) / static_cast<double>(world_size) * static_cast<double>(data_bytes);
    double innet_bytes = static_cast<double>(data_bytes);

    std::cout << "[Analysis] Data Size S:       " << data_bytes << " bytes\n"
              << "  - Standard Ring Volume:     " << ring_bytes << " bytes/node\n"
              << "  - In-Network Agg Volume:    " << innet_bytes << " bytes/node\n"
              << "  - Network Volume Reduction: " << (1.0 - (innet_bytes / ring_bytes)) * 100.0 << "%\n";

    // =========================================================================
    // Fixed-Point Quantization, In-Network UDP Dispatch & Baseline Comparison
    // Goal: Quantize FP32 gradients into Q15.16 fixed-point `int32_t` payloads,
    // transmit `world_size` worker shards to the XDP/userspace aggregator on
    // UDP port 9999, measure P50/P99 latency vs. `SocketRingBaseline`, and
    // verify bounded dequantization error against an FP64 reference sum.
    // =========================================================================
    //
    // Q: Why must we quantize `float` gradients to fixed-point `int32_t` (`__s32`)
    //    before sending them to `xdp_agg.bpf.c`?
    // A: The Linux kernel eBPF ISA forbids hardware floating-point instructions
    //    (no SSE/AVX/FPU state saving on the XDP fast path). Fixed-point scaling
    //    (e.g., `q_i = llround(g_i * 65536.0f)`) converts addition into exact two's-
    //    complement integer addition (`__s32`), which is associative, commutative,
    //    and supported natively by eBPF atomic ALU instructions!
    //
    // TODO [D4.5.1]: Quantize synthetic `float` gradients to fixed-point `int32_t`,
    //   populate `agg_hdr` (`chunk_id`, `seq_num`, `node_id`, `world_size`, `count`),
    //   and transmit `world_size` UDP packets to the aggregator (`AGG_PORT = 9999`).
    //
    // TODO [D4.5.2]: Measure end-to-end aggregation latency in `LatencyHistogram`
    //   and compare against `adder::innet_agg::SocketRingBaseline`.
    //
    // TODO [D4.5.3]: Dequantize the returned `int32_t` sum back to `float` and
    //   compute max absolute and relative L2 quantization error vs. FP64 ground truth.

    auto prov = adder::shared::ProvenanceMetadata::capture("innet_agg");
    std::ofstream csv(output_csv, std::ios::app);
    csv << prov.to_csv_header_comment();
    csv << "world_size,data_size_bytes,ring_bytes_per_node,innet_bytes_per_node,reduction_pct\n";
    csv << world_size << ","
        << data_bytes << ","
        << ring_bytes << ","
        << innet_bytes << ","
        << (1.0 - (innet_bytes / ring_bytes)) * 100.0 << "\n";

    std::cout << "[Output] Results written to " << output_csv << "\n";
    return 0;
}

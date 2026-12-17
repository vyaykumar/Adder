#include <iostream>
#include <vector>
#include <string>
#include <cstring>
#include <cstdlib>
#include <cmath>
#include <fstream>
#include <chrono>
#include <algorithm>

#include <allreduce/ring.h>
#include <allreduce/tree.h>
#include <allreduce/wr_id.h>
#include <arpa/inet.h>
#include <bits/socket.h>
#include <netinet/in.h>

#include <shared/verbs.h>
#include <shared/latency_harness.h>
#include <shared/affinity.h>
#include <shared/free_list_pool.h>
#include <sys/socket.h>

#ifdef HAVE_MPI
#include <mpi.h>
#endif

namespace {

struct BenchmarkConfig {
    uint32_t rank{0};
    uint32_t world_size{4};
    std::string algorithm{"ring"}; // "ring" or "tree"
    std::string device_name{};   // RDMA device (e.g. rxe0, mlx5_0)
    uint8_t ib_port{1};            // InfiniBand port number (default: 1)
    int g_index{1};                // GID index (default: 1 for RoCEv2/IPv4)
    std::string master_ip{"127.0.0.1"};
    uint16_t tcp_port{18515};
    size_t message_size{1024 * 1024}; // 1MB default
    size_t iterations{1000};
    size_t warmup{100};
    int pin_core{-1};
    bool check_correctness{true};
    bool run_mpi_comparison{false};
    std::string output_csv{""};
};

void print_usage(const char* prog) {
    std::cout << "Usage: " << prog << " [options]\n"
              << "Options:\n"
              << "  --rank <id>           Node rank (0 to world_size - 1)\n"
              << "  --world-size <N>      Total number of nodes (2, 4, 8)\n"
              << "  --algorithm <alg>     Collective algorithm: ring, tree (default: ring)\n"
              << "  --device <dev>        RDMA device name (e.g. rxe0, mlx5_0)\n"
              << "  --ib-port <num>       InfiniBand port number (default: 1)\n"
              << "  --gid-idx <idx>       GID table index (default: 1 for RoCEv2/IPv4)\n"
              << "  --master-ip <ip>      Coordinator / peer base IP (default: 127.0.0.1)\n"
              << "  --port <port>         TCP side-channel base port (default: 18515)\n"
              << "  --size <bytes>        Message size in bytes (1024 to 16777216)\n"
              << "  --iters <count>       Timed iterations (default: 1000)\n"
              << "  --warmup <count>      Warmup iterations (default: 100)\n"
              << "  --pin-core <id>       Pin node to core ID\n"
              << "  --check               Verify bit-exact reduction against reference\n"
              << "  --compare-mpi         Run side-by-side MPI_Allreduce comparison\n"
              << "  --output <file>       CSV output file\n";
}

bool write_exact(int fd, const void* buf, size_t len) {
    const char* p = static_cast<const char*>(buf);
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return false;
        }
        p += n;
        len -= static_cast<size_t>(n);
    }
    return true;
}

bool read_exact(int fd, void* buf, size_t len) {
    char* p = static_cast<char*>(buf);
    while (len > 0) {
        ssize_t n = read(fd, p, len);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return false;
        }
        p += n;
        len -= static_cast<size_t>(n);
    }
    return true;
}

} // namespace

int main(int argc, char* argv[]) {
#ifdef HAVE_MPI
    MPI_Init(&argc, &argv);
#endif

    BenchmarkConfig cfg;
    bool rank_set_cli = false;
    bool world_size_set_cli = false;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--rank" && i + 1 < argc) {
            cfg.rank = static_cast<uint32_t>(std::stoul(argv[++i]));
            rank_set_cli = true;
        } else if (arg == "--world-size" && i + 1 < argc) {
            cfg.world_size = static_cast<uint32_t>(std::stoul(argv[++i]));
            world_size_set_cli = true;
        } else if (arg == "--algorithm" && i + 1 < argc) {
            cfg.algorithm = argv[++i];
        } else if (arg == "--device" && i + 1 < argc) {
            cfg.device_name = argv[++i];
        } else if (arg == "--ib-port" && i + 1 < argc) {
            cfg.ib_port = static_cast<uint8_t>(std::stoi(argv[++i]));
        } else if (arg == "--gid-idx" && i + 1 < argc) {
            cfg.g_index = std::stoi(argv[++i]);
        } else if (arg == "--master-ip" && i + 1 < argc) {
            cfg.master_ip = argv[++i];
        } else if (arg == "--port" && i + 1 < argc) {
            cfg.tcp_port = static_cast<uint16_t>(std::stoi(argv[++i]));
        } else if (arg == "--size" && i + 1 < argc) {
            cfg.message_size = static_cast<size_t>(std::stoul(argv[++i]));
        } else if (arg == "--iters" && i + 1 < argc) {
            cfg.iterations = static_cast<size_t>(std::stoul(argv[++i]));
        } else if (arg == "--warmup" && i + 1 < argc) {
            cfg.warmup = static_cast<size_t>(std::stoul(argv[++i]));
        } else if (arg == "--pin-core" && i + 1 < argc) {
            cfg.pin_core = std::stoi(argv[++i]);
        } else if (arg == "--check") {
            cfg.check_correctness = true;
        } else if (arg == "--compare-mpi") {
            cfg.run_mpi_comparison = true;
        } else if (arg == "--output" && i + 1 < argc) {
            cfg.output_csv = argv[++i];
        } else {
            print_usage(argv[0]);
            return 1;
        }
    }

#ifdef HAVE_MPI
    {
        int mpi_rank = 0;
        int mpi_size = 1;
        MPI_Comm_rank(MPI_COMM_WORLD, &mpi_rank);
        MPI_Comm_size(MPI_COMM_WORLD, &mpi_size);
        if (!rank_set_cli && mpi_size > 1) {
            cfg.rank = static_cast<uint32_t>(mpi_rank);
        }
        if (!world_size_set_cli && mpi_size > 1) {
            cfg.world_size = static_cast<uint32_t>(mpi_size);
        }
    }
#endif

    if (cfg.pin_core >= 0) {
        adder::shared::CpuTopology::pin_current_thread(static_cast<uint32_t>(cfg.pin_core));
    }

    if (cfg.rank == 0) {
        std::cout << "=========================================================\n"
                  << " Adder All-Reduce Benchmark (D2)\n"
                  << " Algorithm:   " << cfg.algorithm << "\n"
                  << " World Size:  " << cfg.world_size << "\n"
                  << " Buffer Size: " << cfg.message_size / 1024 << " KB (" << cfg.message_size << " B)\n"
                  << " Iterations:  " << cfg.iterations << " (warmup: " << cfg.warmup << ")\n"
                  << "=========================================================\n";
    }

    // Allocate memory buffer with integer elements for bit-exact verification
    const size_t num_elements = cfg.message_size / sizeof(int32_t);
    std::vector<int32_t> buffer(num_elements, static_cast<int32_t>(cfg.rank + 1));
    std::vector<int32_t> reference(num_elements, 0);

    // Theoretical bit-exact sum: sum_{r=1}^N r = N*(N+1)/2
    auto expected_sum = static_cast<int32_t>(cfg.world_size * (cfg.world_size + 1) / 2);
    for (size_t i = 0; i < num_elements; ++i) {
        reference[i] = expected_sum;
    }

    // Benchmark harness
    adder::shared::LatencyHistogram hist(cfg.iterations);

    // Friend from pingpong.cc
    auto check = [&](auto&& res) -> bool {
        if (!res) {
            std::cerr << "[Rank " << cfg.rank << "] [Error] " << res.error() << "\n";
            return false;
        }
        return true;
    };

    auto devices = adder::verbs::DeviceList {};
    auto device_ex = devices.select_device(cfg.device_name);
    if (!check(device_ex)) return 1;
    const auto device = *device_ex;

    auto context_ex = adder::verbs::Context::open(device);
    if (!check(context_ex)) return 1;
    const auto context = std::move(*context_ex);

    auto port_ex = context.query_port(cfg.ib_port);
    if (!check(port_ex)) return 1;
    const auto port = *port_ex;
    if (port.state != IBV_PORT_ACTIVE) {
        std::cerr << "[Rank " << cfg.rank << "] [Error] Port (" << static_cast<unsigned>(cfg.ib_port) << ") isn't active.\n";
        return 1;
    }

    auto gid_ex = context.query_gid(cfg.ib_port, cfg.g_index);
    if (!check(gid_ex)) return 1;

    auto protection_domain_ex = adder::verbs::ProtectionDomain::alloc(context);
    if (!check(protection_domain_ex)) return 1;
    const auto protection_domain = std::move(*protection_domain_ex);

    uint64_t staging_bytes = (2*cfg.message_size);
    if (cfg.algorithm == "ring") staging_bytes /= cfg.world_size;

    struct CleanupCrew {
        void operator()(std::byte* pointer) const noexcept {
            operator delete[](pointer, std::align_val_t{4096});
        }
    };

    // std::unique_ptr<std::byte[], CleanupCrew> staging(
    //     new (std::align_val_t{4096}) std::byte[staging_bytes]{}
    // );

    std::vector staging (staging_bytes, std::byte{0});

    auto tensor_memory_region_ex = adder::verbs::MemoryRegion::
        register_buffer(protection_domain, buffer.data(), cfg.message_size);
    if (!check(tensor_memory_region_ex)) return 1;
    auto tensor_memory_region = std::move(*tensor_memory_region_ex);

    auto staging_memory_region_ex = adder::verbs::MemoryRegion::
        register_buffer(protection_domain, staging.data(), staging_bytes);
    if (!check(staging_memory_region_ex)) return 1;
    auto staging_memory_region = std::move(*staging_memory_region_ex);

    auto completion_queue_ex = adder::verbs::CompletionQueue::create(context, 256);
    if (!check(completion_queue_ex)) return 1;
    auto completion_queue = std::move(*completion_queue_ex);

    std::optional<adder::verbs::PeerLink> queue_pair_next, queue_pair_prev;
    std::optional<adder::verbs::PeerLink> queue_pair_parent, queue_pair_left, queue_pair_right;
    adder::verbs::QpConfig queue_pair_config {};

    if (cfg.algorithm == "ring") {
        auto peer_link_ex = adder::verbs::PeerLink
            ::create(context, protection_domain, completion_queue, cfg.ib_port, cfg.g_index, queue_pair_config);
        if (!check(peer_link_ex)) return 1;
        queue_pair_next.emplace(std::move(*peer_link_ex));

        peer_link_ex = adder::verbs::PeerLink
            ::create(context, protection_domain, completion_queue, cfg.ib_port, cfg.g_index, queue_pair_config);
        if (!check(peer_link_ex)) return 1;
        queue_pair_prev.emplace(std::move(*peer_link_ex));
    }
    else if (cfg.algorithm == "tree") {
        auto topo = adder::allreduce::TreeTopology::compute(cfg.rank, cfg.world_size);

        if (topo.parent_rank >= 0) {
            auto peer_link_ex = adder::verbs::PeerLink
                ::create(context, protection_domain, completion_queue, cfg.ib_port, cfg.g_index, queue_pair_config);
            if (!check(peer_link_ex)) return 1;
            queue_pair_parent.emplace(std::move(*peer_link_ex));
        }
        if (topo.left_child_rank >= 0) {
            auto peer_link_ex = adder::verbs::PeerLink
                ::create(context, protection_domain, completion_queue, cfg.ib_port, cfg.g_index, queue_pair_config);
            if (!check(peer_link_ex)) return 1;
            queue_pair_left.emplace(std::move(*peer_link_ex));
        }
        if (topo.right_child_rank >= 0) {
            auto peer_link_ex = adder::verbs::PeerLink
                ::create(context, protection_domain, completion_queue, cfg.ib_port, cfg.g_index, queue_pair_config);
            if (!check(peer_link_ex)) return 1;
            queue_pair_right.emplace(std::move(*peer_link_ex));
        }
    }

    struct RankEndpoints {
        uint32_t rank {0};
        union {
            struct RingEndpoints {adder::verbs::RemoteEndpoint next, prev; } ring;
            struct TreeEndpoints {adder::verbs::RemoteEndpoint parent, left, right; } tree;
        } endpoints {};
    };

    RankEndpoints local_endpoint {
        .rank = cfg.rank,
        // .endpoints =
    };
    if (cfg.algorithm == "ring") {
        local_endpoint.endpoints.ring.next = queue_pair_next -> local_endpoint();
        local_endpoint.endpoints.ring.prev = queue_pair_prev -> local_endpoint();
    }
    else if (cfg.algorithm == "tree") {
        if (queue_pair_parent) local_endpoint.endpoints.tree.parent = queue_pair_parent -> local_endpoint();
        if (queue_pair_left)   local_endpoint.endpoints.tree.left   = queue_pair_left   -> local_endpoint();
        if (queue_pair_right)  local_endpoint.endpoints.tree.right  = queue_pair_right  -> local_endpoint();
    }

    std::vector<RankEndpoints> table(cfg.world_size);
    table[0] = local_endpoint;

    std::vector<int> peer_fds (cfg.world_size - 1);
    int client_fd = -1;

    if (cfg.rank == 0) {
        int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
        if (listen_fd < 0) {
            std::cerr << "[Rank 0] [Error] Failed to create TCP listen socket\n";
            return 1;
        }

        int opt = 1;
        setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

        struct sockaddr_in serv_addr{};
        serv_addr.sin_family = AF_INET;
        serv_addr.sin_addr.s_addr = INADDR_ANY;
        serv_addr.sin_port = htons(cfg.tcp_port);

        if (bind(listen_fd, reinterpret_cast<struct sockaddr*>(&serv_addr), sizeof(serv_addr)) < 0) {
            close(listen_fd);
            std::cerr << "[Rank 0] [Error] TCP bind failed on port " << cfg.tcp_port << "\n";
            return 1;
        }

        if (listen(listen_fd, static_cast<int>(cfg.world_size)) < 0) {
            close(listen_fd);
            std::cerr << "[Rank 0] [Error] TCP listen failed\n";
            return 1;
        }

        for (auto& fd : peer_fds) {
            int cfd = accept(listen_fd, nullptr, nullptr);
            if (cfd < 0) {
                for (int open_fd : peer_fds)
                    if (open_fd > 0) close(open_fd);
                close(listen_fd);
                std::cerr << "[Rank 0] [Error] TCP accept failed\n";
                return 1;
            }
            fd = cfd;

            RankEndpoints endpoint{};
            if (!read_exact(fd, &endpoint, sizeof(endpoint))) {
                for (int open_fd : peer_fds)
                    if (open_fd > 0) close(open_fd);
                close(listen_fd);
                std::cerr << "[Rank 0] [Error] TCP read of RankEndpoints failed\n";
                return 1;
            }
            if (endpoint.rank >= cfg.world_size) {
                for (int open_fd : peer_fds)
                    if (open_fd > 0) close(open_fd);
                close(listen_fd);
                std::cerr << "[Rank 0] [Error] Invalid rank " << endpoint.rank << "\n";
                return 1;
            }
            table[endpoint.rank] = endpoint;
        }

        close(listen_fd);

        for (int fd : peer_fds) {
            if (!write_exact(fd, table.data(), table.size() * sizeof(RankEndpoints))) {
                for (int open_fd : peer_fds)
                    if (open_fd > 0) close(open_fd);
                std::cerr << "[Rank 0] [Error] TCP broadcast of RankEndpoints table failed\n";
                return 1;
            }
        }
    } else {
        sockaddr_in serv_addr{};
        serv_addr.sin_family = AF_INET;
        serv_addr.sin_port = htons(cfg.tcp_port);
        if (inet_pton(AF_INET, cfg.master_ip.c_str(), &serv_addr.sin_addr) <= 0) {
            std::cerr << "[Rank " << cfg.rank << "] [Error] Invalid master IP: " << cfg.master_ip << "\n";
            return 1;
        }

        for (int retries = 20; retries > 0; --retries) {
            int fd = socket(AF_INET, SOCK_STREAM, 0);
            if (fd < 0) {
                std::cerr << "[Rank " << cfg.rank << "] [Error] Failed to create TCP client socket\n";
                return 1;
            }
            if (connect(fd, reinterpret_cast<struct sockaddr*>(&serv_addr), sizeof(serv_addr)) == 0) {
                client_fd = fd;
                break;
            }
            close(fd);
            usleep(100'000);
        }

        if (client_fd < 0) {
            std::cerr << "[Rank " << cfg.rank << "] [Error] TCP connect failed to "
                      << cfg.master_ip << ":" << cfg.tcp_port << "\n";
            return 1;
        }

        if (!write_exact(client_fd, &local_endpoint, sizeof(local_endpoint))) {
            close(client_fd);
            std::cerr << "[Rank " << cfg.rank << "] [Error] TCP send of local_endpoint failed\n";
            return 1;
        }
        if (!read_exact(client_fd, table.data(), table.size() * sizeof(RankEndpoints))) {
            close(client_fd);
            std::cerr << "[Rank " << cfg.rank << "] [Error] TCP read of RankEndpoints table failed\n";
            return 1;
        }
    }

    
    if (cfg.algorithm == "ring") {
        auto conn_ex = queue_pair_next->connect_rc (table[(cfg.rank + 1) % cfg.world_size].endpoints.ring.prev, port.active_mtu);
        if (!check(conn_ex)) return 1;
        conn_ex = queue_pair_prev->connect_rc (table[(cfg.rank + cfg.world_size - 1) % cfg.world_size].endpoints.ring.next, port.active_mtu);
        if (!check(conn_ex)) return 1;
    }
    else if (cfg.algorithm == "tree") {
        auto topo = adder::allreduce::TreeTopology::compute(cfg.rank, cfg.world_size);
        if (queue_pair_parent) {
            auto parent_rank = static_cast<size_t>(topo.parent_rank);
            if ((cfg.rank % 2) == 1) {
                if (auto conn_ex = queue_pair_parent -> connect_rc (table[parent_rank].endpoints.tree.left, port.active_mtu); !check(conn_ex)) return 1;
            }
            else {
                if (auto conn_ex = queue_pair_parent -> connect_rc (table[parent_rank].endpoints.tree.right, port.active_mtu); !check(conn_ex)) return 1;
            }
        }
        if (queue_pair_left) {
            auto left_rank   = static_cast<size_t>(topo.left_child_rank);
            if (auto conn_ex = queue_pair_left -> connect_rc (table[left_rank].endpoints.tree.parent, port.active_mtu); !check(conn_ex)) return 1;
        }
        if (queue_pair_right) {
            auto right_rank  = static_cast<size_t>(topo.right_child_rank);
            if (auto conn_ex = queue_pair_right -> connect_rc (table[right_rank].endpoints.tree.parent, port.active_mtu); !check(conn_ex)) return 1;
        }
    }

    if (cfg.rank == 0) {
        for (int fd : peer_fds) {
            char ready{};
            if (!read_exact(fd, &ready, sizeof(ready))) {
                for (int open_fd : peer_fds)
                    if (open_fd > 0) close(open_fd);
                std::cerr << "[Rank 0] [Error] Barrier recv ready failed\n";
                return 1;
            }
        }

        char go{'G'};
        for (int fd : peer_fds) {
            if (!write_exact(fd, &go, sizeof(go))) {
                for (int open_fd : peer_fds)
                    if (open_fd > 0) close(open_fd);
                std::cerr << "[Rank 0] [Error] Barrier send go failed\n";
                return 1;
            }
            close(fd);
        }
    } else {
        char ready{'R'};
        if (!write_exact(client_fd, &ready, sizeof(ready))) {
            close(client_fd);
            std::cerr << "[Rank " << cfg.rank << "] [Error] Barrier send ready failed\n";
            return 1;
        }
        char go{};
        if (!read_exact(client_fd, &go, sizeof(go))) {
            close(client_fd);
            std::cerr << "[Rank " << cfg.rank << "] [Error] Barrier recv go failed\n";
            return 1;
        }
        close(client_fd);
    }

    // =========================================================================
    // Step 8: Collective Benchmark Loop, Bit-Exact Verification & MPI Comparison
    // Goal: Run warmup rounds, then time cfg.iterations collective executions into
    // LatencyHistogram, verify every element against reference[i] == N*(N+1)/2,
    // and optionally benchmark MPI_Allreduce side-by-side when --compare-mpi is set.
    // =========================================================================

    auto run_benchmark = [&](auto& engine) -> bool {
        const auto init_val = static_cast<int32_t>(cfg.rank + 1);

        // WarmupLoops (reset buffer before each round to avoid in-place signed overflow)
        for (size_t idx {}; idx < cfg.warmup; ++idx) {
            std::ranges::fill(buffer, init_val);
            if (!check(
                engine.execute(buffer.data(), cfg.message_size)
            )) return false;
        }

        // TimedLoops (buffer refill happens outside [t0, t1])
        for (size_t iter = 0; iter < cfg.iterations; ++iter) {
            std::ranges::fill(buffer, init_val);
            const uint64_t t0 = adder::shared::NanosecondClock::now_ns();
            if (!check(
                engine.execute(buffer.data(), cfg.message_size)
            )) return false;
            const uint64_t t1 = adder::shared::NanosecondClock::now_ns();

            hist.record(t1 - t0);
        }

        if (cfg.check_correctness) {
            std::ranges::fill(buffer, init_val);
            if (!check(engine.execute(buffer.data(), cfg.message_size))) return false;

            for (size_t idx {}; idx < num_elements; ++idx)
                if (buffer[idx] != reference[idx]) {
                    std::cerr << "[Rank " << cfg.rank << "] [FAIL] Mismatch at " << idx <<
                        ": got " << buffer[idx] << ", expected " << reference[idx] << "\n";
                    return false;
                }
        }

        return true;
    };

    if (cfg.algorithm == "ring") {
        adder::allreduce::RingNodeConfig ring_node_config {
            .rank = cfg.rank,
            .world_size = cfg.world_size,
            .chunk_size = cfg.message_size/cfg.world_size,
            .total_elements = num_elements,
            .is_float =false
        };

        adder::allreduce::RingAllReduce ring (ring_node_config);
        if (!check(ring.setup_mesh(
            &(*queue_pair_next),
            &(*queue_pair_prev),
            nullptr,
            &completion_queue,
            &tensor_memory_region,
            &staging_memory_region
        ))) return 1;

        if (!run_benchmark(ring)) return 1;
    }
    else if (cfg.algorithm == "tree") {
        adder::allreduce::TreeAllReduce tree (adder::allreduce::TreeTopology::compute(cfg.rank, cfg.world_size));
        if (!check(tree.setup(
            queue_pair_parent ? &(*queue_pair_parent) : nullptr,
            queue_pair_left ? &(*queue_pair_left) : nullptr,
            queue_pair_right ? &(*queue_pair_right) : nullptr,
            nullptr,
            &completion_queue,
            &tensor_memory_region,
            &staging_memory_region
        ))) return 1;

        if (!run_benchmark(tree)) return 1;
    }

    hist.sort_samples();
    double p50_ns = hist.percentile(50.0);
    double p99_ns = hist.percentile(99.0);
    double mean_ns = hist.mean();

    // Collective effective bandwidth = Data Size (bytes) / elapsed time (sec)
    double time_sec = mean_ns / 1e9;
    double bw_gbps = (time_sec > 0.0) ? (static_cast<double>(cfg.message_size) * 8.0 / (time_sec * 1e9)) : 0.0;

    if (cfg.rank == 0) {
        std::cout << "\n---------------- Benchmark Summary ----------------\n"
                  << " Nodes:        " << cfg.world_size << "\n"
                  << " Mean Latency: " << mean_ns / 1000.0 << " us\n"
                  << " P50 Latency:  " << p50_ns / 1000.0 << " us\n"
                  << " P99 Latency:  " << p99_ns / 1000.0 << " us\n"
                  << " Effective BW: " << bw_gbps << " Gbps\n"
                  << "---------------------------------------------------\n";

        if (!cfg.output_csv.empty()) {
            const std::string pinned_str = (cfg.pin_core >= 0) ? std::to_string(cfg.pin_core) : "none";
            auto prov = adder::shared::ProvenanceMetadata::capture("allreduce_" + cfg.algorithm, pinned_str);
            std::ofstream csv(cfg.output_csv, std::ios::app);
            csv << prov.to_csv_header_comment();
            csv << "algorithm,world_size,message_size,mean_latency_ns,p50_ns,p99_ns,bandwidth_gbps,samples\n";
            csv << cfg.algorithm << ","
                << cfg.world_size << ","
                << cfg.message_size << ","
                << mean_ns << ","
                << p50_ns << ","
                << p99_ns << ","
                << bw_gbps << ","
                << hist.count() << "\n";
            std::cout << "[Output] Results written to " << cfg.output_csv << "\n";
        }
    }

#ifdef HAVE_MPI
    if (cfg.run_mpi_comparison) {
        std::vector<int32_t> mpi_send(num_elements, static_cast<int32_t>(cfg.rank + 1));
        std::vector<int32_t> mpi_recv(num_elements, 0);
        adder::shared::LatencyHistogram mpi_hist(cfg.iterations);

        for (size_t idx = 0; idx < cfg.warmup; ++idx) {
            MPI_Allreduce(mpi_send.data(), mpi_recv.data(), static_cast<int>(num_elements),
                          MPI_INT, MPI_SUM, MPI_COMM_WORLD);
        }

        for (size_t iter = 0; iter < cfg.iterations; ++iter) {
            const uint64_t t0 = adder::shared::NanosecondClock::now_ns();
            MPI_Allreduce(mpi_send.data(), mpi_recv.data(), static_cast<int>(num_elements),
                          MPI_INT, MPI_SUM, MPI_COMM_WORLD);
            const uint64_t t1 = adder::shared::NanosecondClock::now_ns();
            mpi_hist.record(t1 - t0);
        }

        mpi_hist.sort_samples();
        double mpi_mean_ns = mpi_hist.mean();
        double mpi_time_sec = mpi_mean_ns / 1e9;
        double mpi_bw_gbps = (mpi_time_sec > 0.0)
            ? (static_cast<double>(cfg.message_size) * 8.0 / (mpi_time_sec * 1e9))
            : 0.0;
        double pct_of_mpi = (mpi_bw_gbps > 0.0) ? (bw_gbps / mpi_bw_gbps * 100.0) : 0.0;

        if (cfg.rank == 0) {
            const double mpi_p50_ns = mpi_hist.percentile(50.0);
            const double mpi_p99_ns = mpi_hist.percentile(99.0);
            std::cout << "\n---------------- MPI_Allreduce Baseline -----------\n"
                      << " Mean Latency: " << mpi_mean_ns / 1000.0 << " us\n"
                      << " P50 Latency:  " << mpi_p50_ns / 1000.0 << " us\n"
                      << " P99 Latency:  " << mpi_p99_ns / 1000.0 << " us\n"
                      << " Effective BW: " << mpi_bw_gbps << " Gbps\n"
                      << " Adder / MPI:  " << pct_of_mpi << " %\n"
                      << "---------------------------------------------------\n";

            if (!cfg.output_csv.empty()) {
                const std::string pinned_str = (cfg.pin_core >= 0) ? std::to_string(cfg.pin_core) : "none";
                auto prov = adder::shared::ProvenanceMetadata::capture("allreduce_mpi", pinned_str);
                prov.mpi_transport = "btl_tcp_self";
                std::ofstream csv(cfg.output_csv, std::ios::app);
                csv << prov.to_csv_header_comment();
                csv << "algorithm,world_size,message_size,mean_latency_ns,p50_ns,p99_ns,bandwidth_gbps,samples\n";
                csv << "mpi,"
                    << cfg.world_size << ","
                    << cfg.message_size << ","
                    << mpi_mean_ns << ","
                    << mpi_p50_ns << ","
                    << mpi_p99_ns << ","
                    << mpi_bw_gbps << ","
                    << mpi_hist.count() << "\n";
            }
        }
    }
#endif

#ifdef HAVE_MPI
    MPI_Finalize();
#endif
    return 0;
}

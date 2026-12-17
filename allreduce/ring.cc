#include <allreduce/ring.h>
#include <allreduce/wr_id.h>
#include <shared/busy_poll.h>
#include <iostream>
#include <cstring>
#include <immintrin.h>

namespace adder::allreduce {

RingAllReduce::RingAllReduce(const RingNodeConfig& config)
    : config_(config) {}

std::expected<void, std::string> RingAllReduce::setup_mesh(
    verbs::PeerLink* qp_send_next,
    verbs::PeerLink* qp_recv_prev,
    shared::FreeListMemoryPool* memory_pool,
    verbs::CompletionQueue* shared_cq,
    verbs::MemoryRegion* tensor_mr,
    verbs::MemoryRegion* staging_mr
) {
    if (!qp_send_next || !qp_recv_prev || !shared_cq || !tensor_mr || !staging_mr) {
        return std::unexpected("[RingAllReduce::setup_mesh] Null parameters");
    }
    qp_next_ = qp_send_next;
    qp_prev_ = qp_recv_prev;
    pool_ = memory_pool;
    cq_ = shared_cq;
    tensor_mr_ = tensor_mr;
    staging_mr_ = staging_mr;

    step0_recv_posted_ = false;
    buffered_sends_ = 0;
    buffered_recvs_ = 0;

    // Pre-post Iteration 0 / Step 0 RECV on qp_prev_ so an early upstream SEND
    // never hits an empty Receive Queue (avoiding hardware/Soft-RoCE RNR NAKs).
    const size_t init_chunk_bytes = config_.chunk_size;
    if (init_chunk_bytes > 0 && staging_mr_->length() >= init_chunk_bytes) {
        ibv_sge recv_sge{
            .addr = reinterpret_cast<uint64_t>(staging_mr_->addr()),
            .length = static_cast<uint32_t>(init_chunk_bytes),
            .lkey = staging_mr_->lkey()
        };
        ibv_recv_wr recv_wr{
            .wr_id = pack_WR_ID(StepID{0}, PeerLinkID{1}, WR_OP::RECV, SlotID{0}),
            .next = nullptr,
            .sg_list = &recv_sge,
            .num_sge = 1
        };
        ibv_recv_wr* bad_recv_wr = nullptr;
        if (qp_prev_->post_recv(&recv_wr, &bad_recv_wr) != 0) {
            return std::unexpected("[RingAllReduce::setup_mesh] Initial step-0 post_recv failed");
        }
        step0_recv_posted_ = true;
    }

    return {};
}

std::expected<void, std::string> RingAllReduce::execute(
    void* data_buffer,
    size_t total_bytes
) {
    if (!data_buffer || total_bytes == 0) {
        return std::unexpected("[RingAllReduce::execute] Invalid buffer or size");
    }
    if (!qp_next_ || !qp_prev_ || !cq_ || !tensor_mr_ || !staging_mr_) {
        return std::unexpected("[RingAllReduce::execute] Mesh not initialized");
    }

    const uint32_t N = config_.world_size;
    if (N <= 1) return {};

    const uint32_t rank = config_.rank;
    const size_t chunk_size = total_bytes / N;
    const size_t chunk_elems = chunk_size / (config_.is_float ? sizeof(float) : sizeof(int32_t));

    auto* tensor_base = static_cast<std::byte*>(tensor_mr_->addr());
    auto* staging_base = static_cast<std::byte*>(staging_mr_->addr());

    auto post_recv_buf = [&](void* addr, size_t bytes, uint32_t lkey, StepID step, SlotID slot)
        -> std::expected<void, std::string> {
        ibv_sge recv_sge{
            .addr = reinterpret_cast<uint64_t>(addr),
            .length = static_cast<uint32_t>(bytes),
            .lkey = lkey
        };
        ibv_recv_wr recv_wr{
            .wr_id = pack_WR_ID(step, PeerLinkID{1}, WR_OP::RECV, slot),
            .next = nullptr,
            .sg_list = &recv_sge,
            .num_sge = 1
        };
        ibv_recv_wr* bad_recv_wr = nullptr;
        if (qp_prev_->post_recv(&recv_wr, &bad_recv_wr) != 0) {
            return std::unexpected("[RingAllReduce::execute] post_recv failed");
        }
        return {};
    };

    auto post_send_buf = [&](void* addr, size_t bytes, uint32_t lkey, StepID step, SlotID slot)
        -> std::expected<void, std::string> {
        ibv_sge send_sge{
            .addr = reinterpret_cast<uint64_t>(addr),
            .length = static_cast<uint32_t>(bytes),
            .lkey = lkey
        };
        ibv_send_wr send_wr{};
        send_wr.wr_id = pack_WR_ID(step, PeerLinkID{0}, WR_OP::SEND, slot);
        send_wr.next = nullptr;
        send_wr.sg_list = &send_sge;
        send_wr.num_sge = 1;
        send_wr.opcode = IBV_WR_SEND;
        send_wr.send_flags = IBV_SEND_SIGNALED;
        ibv_send_wr* bad_send_wr = nullptr;
        if (qp_next_->post_send(&send_wr, &bad_send_wr) != 0) {
            return std::unexpected("[RingAllReduce::execute] post_send failed");
        }
        return {};
    };

    // Track per-type completions via FIFO counts so a batched poll that captures
    // an early pre-posted RECV from step k+1 never drops a completion.
    auto poll_step = [&]() -> std::expected<void, std::string> {
        struct ibv_wc wc[4]{};
        while (buffered_sends_ == 0 || buffered_recvs_ == 0) {
            const int n = cq_->poll(4, wc);
            if (n < 0) return std::unexpected("[RingAllReduce::execute] CQ poll error");
            for (int i = 0; i < n; ++i) {
                if (wc[i].status != IBV_WC_SUCCESS) {
                    return std::unexpected("[RingAllReduce::execute] CQE failed");
                }
                const auto id = unpack_WR_ID(wc[i].wr_id);
                if (id.op_type == WR_OP::SEND) ++buffered_sends_;
                if (id.op_type == WR_OP::RECV) ++buffered_recvs_;
            }
            if (buffered_sends_ == 0 || buffered_recvs_ == 0) ADDER_CPU_PAUSE();
        }
        --buffered_sends_;
        --buffered_recvs_;
        return {};
    };

    // Phase 1: Scatter-Reduce (N - 1 steps)
    for (uint32_t k = 0; k < N - 1; ++k) {
        const size_t send_idx = (rank + N - (k % N)) % N;
        const size_t recv_idx = (rank + N - ((k + 1) % N)) % N;
        const auto slot = static_cast<uint8_t>(k & 1);

        if (k == 0) {
            if (!step0_recv_posted_) {
                if (auto r = post_recv_buf(staging_base, chunk_size, staging_mr_->lkey(), StepID{0}, SlotID{0}); !r) {
                    return r;
                }
            }
            step0_recv_posted_ = false;
        }

        // Pre-post the NEXT step's RECV (into the alternate staging slot or Phase 2
        // tensor slot) before sending step k, eliminating RNR NAKs across steps.
        if (k + 1 < N - 1) {
            const auto next_slot = static_cast<uint8_t>((k + 1) & 1);
            if (auto r = post_recv_buf(staging_base + next_slot * chunk_size, chunk_size,
                                       staging_mr_->lkey(), StepID{k + 1}, SlotID{next_slot}); !r) {
                return r;
            }
        } else {
            const size_t phase2_recv0_idx = rank % N;
            if (auto r = post_recv_buf(tensor_base + phase2_recv0_idx * chunk_size, chunk_size,
                                       tensor_mr_->lkey(), StepID{N}, SlotID{0}); !r) {
                return r;
            }
        }

        if (auto r = post_send_buf(tensor_base + send_idx * chunk_size, chunk_size,
                                   tensor_mr_->lkey(), StepID{k}, SlotID{slot}); !r) {
            return r;
        }

        if (auto res = poll_step(); !res) return res;

        std::byte* dst_ptr = tensor_base + recv_idx * chunk_size;
        const std::byte* src_ptr = staging_base + slot * chunk_size;
        if (config_.is_float)
            vector_add_float(reinterpret_cast<float*>(dst_ptr), reinterpret_cast<const float*>(src_ptr), chunk_elems);
        else
            vector_add_int32(reinterpret_cast<int32_t*>(dst_ptr), reinterpret_cast<const int32_t*>(src_ptr), chunk_elems);
    }

    // Phase 2: All-Gather (N - 1 steps)
    for (uint32_t k = 0; k < N - 1; ++k) {
        const size_t send_idx = (rank + N + 1 - (k % N)) % N;

        // Pre-post the next Phase 2 RECV, or Iteration+1 Phase 1 Step 0 RECV on the final step.
        if (k + 1 < N - 1) {
            const size_t next_recv_idx = (rank + N - ((k + 1) % N)) % N;
            if (auto r = post_recv_buf(tensor_base + next_recv_idx * chunk_size, chunk_size,
                                       tensor_mr_->lkey(), StepID{N + k + 1}, SlotID{0}); !r) {
                return r;
            }
        } else {
            if (auto r = post_recv_buf(staging_base, chunk_size, staging_mr_->lkey(),
                                       StepID{0}, SlotID{0}); !r) {
                return r;
            }
            step0_recv_posted_ = true;
        }

        if (auto r = post_send_buf(tensor_base + send_idx * chunk_size, chunk_size,
                                   tensor_mr_->lkey(), StepID{N + k}, SlotID{0}); !r) {
            return r;
        }

        if (auto res = poll_step(); !res) return res;
    }

    return {};
}

    void RingAllReduce::vector_add_int32(int32_t* dst, const int32_t* src, size_t count) noexcept {
    size_t i = 0;

#if defined(__AVX2__)
    for (; i + 8 <= count; i += 8) {
        const __m256i va = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(dst + i));
        const __m256i vb = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i));
        const __m256i sum = _mm256_add_epi32(va, vb);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i), sum);
    }
#endif

    for (; i < count; ++i) {
        dst[i] += src[i];
    }
}

    void RingAllReduce::vector_add_float(float* dst, const float* src, size_t count) noexcept {
    size_t i = 0;

#if defined(__AVX2__)
    for (; i + 8 <= count; i += 8) {
        const __m256 va = _mm256_loadu_ps(dst + i);
        const __m256 vb = _mm256_loadu_ps(src + i);
        const __m256 sum = _mm256_add_ps(va, vb);
        _mm256_storeu_ps(dst + i, sum);
    }
#endif
    for (; i < count; ++i) {
        dst[i] += src[i];
    }
}

} // namespace adder::allreduce

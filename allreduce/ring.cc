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
    if (!qp_send_next || !qp_recv_prev) {
        return std::unexpected("Null PeerLink pointer passed to setup_mesh");
    }
    qp_next_ = qp_send_next;
    qp_prev_ = qp_recv_prev;
    pool_ = memory_pool;
    cq_ = shared_cq;
    tensor_mr_ = tensor_mr;
    staging_mr_ = staging_mr;

    // =========================================================================
    // Step 1: Credit Ring & Receive Readiness Initialization
    // Goal: Seed the lock-free SPSC credit_ring_ (or pre-post receive buffers on
    // qp_prev_) so the upstream neighbor never sends into an empty receive queue
    // (preventing hardware RNR NAK retry storms).
    // =========================================================================
    //
    // Q: Why do we need credit flow control or pre-posted receives before sending?
    // A: In two-sided SEND/RECV (or RDMA_WRITE_WITH_IMM), if a packet arrives at
    //    qp_prev_ before an ibv_recv_wr is posted, the NIC responds with an RNR NAK
    //    and stalls the pipeline for min_rnr_timer (~0.64ms+).
    //
    // TODO: Initialize credit loop: pre-post receive buffers on qp_prev_
    // to ensure receiver is ready before sender posts first work request.

    if (!qp_send_next or !qp_recv_prev or !shared_cq or !tensor_mr or !staging_mr)
        return std::unexpected("[RingAllReduce::setup_mesh] Null parameters\n");

    qp_next_ = qp_send_next;
    qp_prev_ = qp_recv_prev;
    pool_ = memory_pool;
    cq_ = shared_cq;
    tensor_mr_ = tensor_mr;
    staging_mr_ = staging_mr;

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

    auto poll_step = [&]() -> std::expected<void, std::string> {
        bool send_done = false;
        bool recv_done = false;
        struct ibv_wc wc[2]{};
        while (!send_done || !recv_done) {
            const int n = cq_->poll(2, wc);
            if (n < 0) return std::unexpected("[RingAllReduce::execute] CQ poll error");
            for (int i = 0; i < n; ++i) {
                if (wc[i].status != IBV_WC_SUCCESS)
                    return std::unexpected("[RingAllReduce::execute] CQE failed");

                const auto id = unpack_WR_ID(wc[i].wr_id);
                if (id.op_type == WR_OP::SEND) send_done = true;
                if (id.op_type == WR_OP::RECV) recv_done = true;
            }
            if (!send_done || !recv_done) ADDER_CPU_PAUSE();
        }
        return {};
    };

    // Phase 1: Scatter-Reduce (N - 1 steps)
    for (uint32_t k = 0; k < N - 1; ++k) {
        const size_t send_idx = (rank + N - (k % N)) % N;
        const size_t recv_idx = (rank + N - ((k + 1) % N)) % N;
        const auto slot = static_cast<uint8_t>(k & 1);

        ibv_sge recv_sge{
            .addr = reinterpret_cast<uint64_t>(staging_base + slot * chunk_size),
            .length = static_cast<uint32_t>(chunk_size),
            .lkey = staging_mr_->lkey()
        };
         ibv_recv_wr recv_wr{
            .wr_id = pack_WR_ID(StepID{k}, PeerLinkID{1}, WR_OP::RECV, SlotID{slot}),
            .next = nullptr,
            .sg_list = &recv_sge,
            .num_sge = 1
        };
        ibv_recv_wr* bad_recv_wr = nullptr;
        if (qp_prev_->post_recv(&recv_wr, &bad_recv_wr) != 0)
            return std::unexpected("[RingAllReduce::execute] Phase 1 post_recv failed");

        ibv_sge send_sge{
            .addr = reinterpret_cast<uint64_t>(tensor_base + send_idx * chunk_size),
            .length = static_cast<uint32_t>(chunk_size),
            .lkey = tensor_mr_->lkey()
        };
        ibv_send_wr send_wr{};
        send_wr.wr_id = pack_WR_ID(StepID{k}, PeerLinkID{0}, WR_OP::SEND, SlotID{slot});
        send_wr.next = nullptr;
        send_wr.sg_list = &send_sge;
        send_wr.num_sge = 1;
        send_wr.opcode = IBV_WR_SEND;
        send_wr.send_flags = IBV_SEND_SIGNALED;
        ibv_send_wr* bad_send_wr = nullptr;
        if (qp_next_->post_send(&send_wr, &bad_send_wr) != 0)
            return std::unexpected("[RingAllReduce::execute] Phase 1 post_send failed");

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
        const size_t recv_idx = (rank + N - (k % N)) % N;

        ibv_sge recv_sge{
            .addr = reinterpret_cast<uint64_t>(tensor_base + recv_idx * chunk_size),
            .length = static_cast<uint32_t>(chunk_size),
            .lkey = tensor_mr_->lkey()
        };
        ibv_recv_wr recv_wr{
            .wr_id = pack_WR_ID(StepID{k}, PeerLinkID{1}, WR_OP::RECV, SlotID{0}),
            .next = nullptr,
            .sg_list = &recv_sge,
            .num_sge = 1
        };
        ibv_recv_wr* bad_recv_wr = nullptr;
        if (qp_prev_->post_recv(&recv_wr, &bad_recv_wr) != 0) {
            return std::unexpected("[RingAllReduce::execute] Phase 2 post_recv failed");
        }

        ibv_sge send_sge{
            .addr = reinterpret_cast<uint64_t>(tensor_base + send_idx * chunk_size),
            .length = static_cast<uint32_t>(chunk_size),
            .lkey = tensor_mr_->lkey()
        };
        ibv_send_wr send_wr{};
        send_wr.wr_id = pack_WR_ID(StepID{k}, PeerLinkID{0}, WR_OP::SEND, SlotID{0});
        send_wr.next = nullptr;
        send_wr.sg_list = &send_sge;
        send_wr.num_sge = 1;
        send_wr.opcode = IBV_WR_SEND;
        send_wr.send_flags = IBV_SEND_SIGNALED;
        ibv_send_wr* bad_send_wr = nullptr;
        if (qp_next_->post_send(&send_wr, &bad_send_wr) != 0) {
            return std::unexpected("[RingAllReduce::execute] Phase 2 post_send failed");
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

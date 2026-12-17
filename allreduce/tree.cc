#include <allreduce/tree.h>
#include <allreduce/ring.h>
#include <allreduce/wr_id.h>
#include <shared/busy_poll.h>
#include <iostream>

namespace {

// =============================================================================
// Elemental Verbs Collective Primitives (Anonymous Namespace Practice)
// Goal: Build 5 tiny, composable, zero-overhead helpers so TreeAllReduce::execute()
// reads like plain English.
// =============================================================================

// TODO [Primitive 0]: Define `struct MemorySlice`
//   Fields:
//     - std::byte* ptr{nullptr};
//     - size_t bytes{0};
//     - uint32_t lkey{0};
    struct MemorySlice {
        std::byte* ptr {nullptr};
        uint32_t bytes {0};
        uint32_t lkey {0};
    };

// TODO [Primitive 1]: `post_recv_slice(adder::verbs::PeerLink* peer, MemorySlice dst, uint64_t wr_id)`
//   Returns: std::expected<void, std::string>
//   Steps:
//     1. Build `ibv_sge` from (dst.ptr, dst.bytes, dst.lkey).
//     2. Build `ibv_recv_wr` with (wr_id, next = nullptr, sg_list = &sge, num_sge = 1).
//     3. Call `peer->post_recv(&wr, &bad_wr)`; if != 0 return std::unexpected(...).
    std::expected<void, std::string> post_recv_slice (adder::verbs::PeerLink* peer, MemorySlice dst, const uint64_t wr_id) {
        ibv_sge slice {
            .addr = reinterpret_cast<uint64_t>(dst.ptr),
            .length = dst.bytes,
            .lkey = dst.lkey
        };

        ibv_recv_wr wr {
            .wr_id = wr_id,
            .next = nullptr,
            .sg_list = &slice,
            .num_sge = 1
        }, *bad_wr = nullptr;

        if (peer->post_recv(&wr, &bad_wr) != 0)
            return std::unexpected("[RecvSlice] post_recv failed\n");

        return {};
    }

// TODO [Primitive 2]: `post_send_slice(adder::verbs::PeerLink* peer, MemorySlice src, uint64_t wr_id)`
//   Returns: std::expected<void, std::string>
//   Steps:
//     1. Build `ibv_sge` from (src.ptr, src.bytes, src.lkey).
//     2. Build `ibv_send_wr` with (wr_id, next = nullptr, sg_list = &sge, num_sge = 1,
//        opcode = IBV_WR_SEND, send_flags = IBV_SEND_SIGNALED).
//     3. Call `peer->post_send(&wr, &bad_wr)`; if != 0 return std::unexpected(...).
    std::expected<void, std::string> post_send_slice (adder::verbs::PeerLink* peer, MemorySlice src, const uint64_t wr_id) {
        ibv_sge slice {
            .addr = reinterpret_cast<uint64_t>(src.ptr),
            .length = src.bytes,
            .lkey = src.lkey
        };

        ibv_send_wr send{};
        send.wr_id = wr_id;
        send.next = nullptr;
        send.sg_list = &slice;
        send.num_sge = 1;
        send.opcode = IBV_WR_SEND;
        send.send_flags = IBV_SEND_SIGNALED;
        ibv_send_wr* bad_send = nullptr;

        if (peer->post_send(&send, &bad_send) != 0)
            return std::unexpected("[SendSlice] post_send failure\n");

        return {};
    }

// TODO [Primitive 3]: `wait_cq(adder::verbs::CompletionQueue* cq, size_t expected_completions)`
//   Returns: std::expected<void, std::string>
//   Steps:
//     1. Loop `while (done < expected_completions)` polling `cq->poll(4, wc)`.
//     2. If n < 0, return std::unexpected("CQ poll error").
//     3. For each i in [0, n): verify `wc[i].status == IBV_WC_SUCCESS`, increment `done`.
//     4. If `done < expected_completions`, call `ADDER_CPU_PAUSE()`.
    std::expected<void, std::string> wait_cq (adder::verbs::CompletionQueue* cq, size_t expected_completions) {
        size_t done {};
        struct ibv_wc wc[4] {};

        while (done < expected_completions) {
            const int N = cq->poll(4, wc);
            if (N < 0) return std::unexpected("[WaitCQ] CompletionQueue poll error\n");

            for (int idx {}; idx < N; idx++) {
                if (wc[idx].status != IBV_WC_SUCCESS) return std::unexpected("[WaitCQ] WC_Failure");
                ++done;
            }

            if (done < expected_completions) ADDER_CPU_PAUSE();
        }

        return {};
    }

// TODO [Primitive 4]: `reduce_slice(MemorySlice dst, MemorySlice src, bool is_float)`
//   Returns: void (noexcept)
//   Steps:
//     1. Compute `count = dst.bytes / (is_float ? sizeof(float) : sizeof(int32_t))`.
//     2. Call `adder::allreduce::RingAllReduce::vector_add_float` or `vector_add_int32`.
    void reduce_slice (MemorySlice dst, MemorySlice src, const bool is_float) noexcept {
        uint64_t count = dst.bytes/ (is_float ? sizeof(float) : sizeof(int32_t));
        if (is_float)
            adder::allreduce::RingAllReduce::vector_add_float(reinterpret_cast<float*>(dst.ptr), reinterpret_cast<float*>(src.ptr), count);
        else
            adder::allreduce::RingAllReduce::vector_add_int32(reinterpret_cast<int32_t*>(dst.ptr), reinterpret_cast<int32_t*>(src.ptr), count);
    }

} // namespace

namespace adder::allreduce {

TreeAllReduce::TreeAllReduce(const TreeTopology& topo)
    : topo_(topo) {}

std::expected<void, std::string> TreeAllReduce::setup(
    verbs::PeerLink* qp_parent,
    verbs::PeerLink* qp_left_child,
    verbs::PeerLink* qp_right_child,
    shared::FreeListMemoryPool* memory_pool,
    verbs::CompletionQueue* shared_cq,
    verbs::MemoryRegion* tensor_mr,
    verbs::MemoryRegion* staging_mr
) {
    if (!shared_cq || !tensor_mr || !staging_mr) {
        return std::unexpected("[TreeAllReduce::setup] Null parameters");
    }

    qp_parent_ = qp_parent;
    qp_left_ = qp_left_child;
    qp_right_ = qp_right_child;
    pool_ = memory_pool;
    cq_ = shared_cq;
    tensor_mr_ = tensor_mr;
    staging_mr_ = staging_mr;
    return {};
}

std::expected<void, std::string> TreeAllReduce::execute(
    void* data_buffer,
    size_t total_bytes,
    bool is_float
) {
    if (!data_buffer || total_bytes == 0) {
        return std::unexpected("[TreeAllReduce::execute] Invalid buffer or size");
    }
    if (!cq_ || !tensor_mr_ || !staging_mr_) {
        return std::unexpected("[TreeAllReduce::execute] Tree not initialized");
    }

    const auto len = static_cast<uint32_t>(total_bytes);
    auto* tensor_base = static_cast<std::byte*>(tensor_mr_->addr());
    auto* staging_base = static_cast<std::byte*>(staging_mr_->addr());

    MemorySlice tensor_slice{tensor_base, len, tensor_mr_->lkey()};
    MemorySlice left_slice{staging_base, len, staging_mr_->lkey()};
    MemorySlice right_slice{staging_base + len, len, staging_mr_->lkey()};

    // Phase 1: Reduce Up to Root (Rank 0)
    size_t recv_count = 0;
    if (qp_left_) {
        if (auto r = post_recv_slice(qp_left_, left_slice, pack_WR_ID(StepID{0}, PeerLinkID{1}, WR_OP::RECV, SlotID{0})); !r) return r;
        ++recv_count;
    }
    if (qp_right_) {
        if (auto r = post_recv_slice(qp_right_, right_slice, pack_WR_ID(StepID{0}, PeerLinkID{2}, WR_OP::RECV, SlotID{1})); !r) return r;
        ++recv_count;
    }
    if (recv_count > 0) {
        if (auto r = wait_cq(cq_, recv_count); !r) return r;
        if (qp_left_) reduce_slice(tensor_slice, left_slice, is_float);
        if (qp_right_) reduce_slice(tensor_slice, right_slice, is_float);
    }

    if (qp_parent_) {
        // Pre-post Phase 2 RECV before Phase 1 SEND so parent's broadcast never hits RNR.
        if (auto r = post_recv_slice(qp_parent_, tensor_slice, pack_WR_ID(StepID{1}, PeerLinkID{0}, WR_OP::RECV, SlotID{0})); !r) return r;
        if (auto r = post_send_slice(qp_parent_, tensor_slice, pack_WR_ID(StepID{0}, PeerLinkID{0}, WR_OP::SEND, SlotID{0})); !r) return r;
        if (auto r = wait_cq(cq_, 1); !r) return r;
    }

    // Phase 2: Broadcast Down to Leaves
    if (qp_parent_)
        if (auto r = wait_cq(cq_, 1); !r) return r;

    size_t send_count = 0;
    if (qp_left_) {
        if (auto r = post_send_slice(qp_left_, tensor_slice, pack_WR_ID(StepID{1}, PeerLinkID{1}, WR_OP::SEND, SlotID{0})); !r) return r;
        ++send_count;
    }
    if (qp_right_) {
        if (auto r = post_send_slice(qp_right_, tensor_slice, pack_WR_ID(StepID{1}, PeerLinkID{2}, WR_OP::SEND, SlotID{0})); !r) return r;
        ++send_count;
    }
    if (send_count > 0)
        if (auto r = wait_cq(cq_, send_count); !r) return r;

    return {};
}

} // namespace adder::allreduce

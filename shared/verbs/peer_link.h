#pragma once

#include <cstdint>
#include <cstdlib>
#include <expected>
#include <string>
#include <string_view>
#include <infiniband/verbs.h>

#include <shared/verbs/context.h>
#include <shared/verbs/protection_domain.h>
#include <shared/verbs/completion_queue.h>
#include <shared/verbs/queue_pair.h>
#include <shared/verbs/state_transitions.h>

namespace adder::verbs {

/// \brief Composite point-to-point RDMA connection link.
///
/// Encapsulates a QueuePair instantiated within a rank's shared ProtectionDomain
/// and CompletionQueue, maintaining local and remote endpoint parameters, state transitions,
/// and fast-path inline work request submission.
class PeerLink {
public:
    PeerLink() = default;
    ~PeerLink() = default;

    // Move-only semantics (QueuePair is move-only)
    PeerLink(const PeerLink&) = delete;
    PeerLink& operator=(const PeerLink&) = delete;
    PeerLink(PeerLink&&) noexcept = default;
    PeerLink& operator=(PeerLink&&) noexcept = default;

    // =========================================================================
    // Factory: PeerLink Instantiation on Shared Context/PD/CQ
    // Goal: Allocate a QueuePair bound to the shared ProtectionDomain and CQ,
    // query physical port attributes (LID), resolve RoCEv2 GID from the port's
    // GID table, and seed a random local PSN.
    // =========================================================================
    //
    // Q: Why does PeerLink borrow a shared ProtectionDomain instead of owning one?
    // A: In distributed collectives (Ring, Tree, Mesh), a rank communicates with
    //    multiple peers over different QPs while operating on a single registered
    //    tensor MemoryRegion. MemoryRegions are strictly bound to a single ProtectionDomain.
    //    Therefore, all PeerLinks on a rank MUST share that same ProtectionDomain.
    //
    // TODO [D2.1.1]: Implement create()
    //   1. Query port attributes via ctx.query_port(ib_port) to capture port->lid.
    //   2. Query RoCEv2 GID via ctx.query_gid(ib_port, gid_index) to capture local GID.
    //   3. Call verbs::QueuePair::create(pd, cq, cq, cfg) to instantiate qp_.
    //   4. Package and store local endpoint parameters.
    [[nodiscard]] static inline std::expected<PeerLink, std::string> create(
        [[maybe_unused]] const Context& ctx,
        [[maybe_unused]] const ProtectionDomain& pd,
        [[maybe_unused]] const CompletionQueue& cq,
        [[maybe_unused]] uint8_t ib_port = 1,
        [[maybe_unused]] int gid_index = 1,
        [[maybe_unused]] const QpConfig& cfg = {}
    ) {
        PeerLink link;
        link.ib_port_ = ib_port;
        link.gid_index_ = gid_index;

        // Implementation left for user in Zed per [D2.1.1]
        return link;
    }

    // =========================================================================
    // Connection: Monadic State Machine Progression (RESET -> INIT -> RTR -> RTS)
    // Goal: Transition the underlying QueuePair through the RC state machine using
    // the exchanged remote endpoint parameters.
    // =========================================================================
    //
    // Q: Can we chain the state transitions using std::expected::and_then?
    // A: Yes! Mirrors the proven pattern from D1 (pingpong.cc Step 7):
    //    transition_rc_to_init -> transition_rc_to_rtr -> transition_rc_to_rts.
    //
    // TODO [D2.1.2 / D2.1.3]: Implement connect_rc()
    //   1. Delegate to qp_state::transition_rc_to_init(qp_.get(), ib_port_).
    //   2. Delegate to qp_state::transition_rc_to_rtr(qp_.get(), remote, ib_port_, gid_index_, path_mtu).
    //   3. Delegate to qp_state::transition_rc_to_rts(qp_.get(), local_endpoint_.psn).
    //   4. Store remote endpoint upon successful transition.
    [[nodiscard]] inline std::expected<void, std::string> connect_rc(
        [[maybe_unused]] const RemoteEndpoint& remote,
        [[maybe_unused]] enum ibv_mtu path_mtu = IBV_MTU_1024
    ) {
        // Implementation left for user in Zed per [D2.1.2 / D2.1.3]
        return {};
    }

    // =========================================================================
    // Hot-Path Data Plane Forwarding (Zero-Overhead Inline Verbs)
    // =========================================================================
    [[nodiscard]] inline int post_send(struct ibv_send_wr* wr, struct ibv_send_wr** bad_wr) noexcept {
        return qp_.post_send(wr, bad_wr);
    }

    [[nodiscard]] inline int post_recv(struct ibv_recv_wr* wr, struct ibv_recv_wr** bad_wr) noexcept {
        return qp_.post_recv(wr, bad_wr);
    }

    // Accessors
    [[nodiscard]] const RemoteEndpoint& local_endpoint() const noexcept { return local_endpoint_; }
    [[nodiscard]] const RemoteEndpoint& remote_endpoint() const noexcept { return remote_endpoint_; }
    [[nodiscard]] uint32_t qp_num() const noexcept { return qp_.qp_num(); }
    [[nodiscard]] struct ibv_qp* get() const noexcept { return qp_.get(); }
    [[nodiscard]] explicit operator bool() const noexcept { return static_cast<bool>(qp_); }

private:
    QueuePair qp_{};
    uint8_t ib_port_{1};
    int gid_index_{1};
    RemoteEndpoint local_endpoint_{};
    RemoteEndpoint remote_endpoint_{};
};

} // namespace adder::verbs

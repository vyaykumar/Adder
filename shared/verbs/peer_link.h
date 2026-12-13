#pragma once

#include <cstdint>
#include <cstdlib>
#include <expected>
#include <string>
#include <string_view>
#include <infiniband/verbs.h>
#include <cerrno>
#include <format>
#include <sys/random.h>
#include <system_error>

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
    PeerLink() = delete;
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
        [[nodiscard]] static inline std::expected<PeerLink, std::string> create(
            const Context& ctx,
            const ProtectionDomain& pd,
            const CompletionQueue& cq,
            uint8_t ib_port = 1,
            int gid_index = 1,
            const QpConfig& cfg = {}
    ) {
        auto port_attr_ex = ctx.query_port(ib_port);
        if (!port_attr_ex) {
            return std::unexpected(
                std::format("[PeerLink::create] Failed to retrieve port attributes for port {}: {}",
                    ib_port,
                    port_attr_ex.error()
                )
            );
        }
        const auto& port_attr = *port_attr_ex;
        const auto lid = port_attr.lid;

        auto psn_ex = qp_state::generate_psn();
        if (!psn_ex) return std::unexpected(std::move(psn_ex).error());
        const auto psn = *psn_ex;

        auto gid_ex = ctx.query_gid(ib_port, gid_index);
        if (!gid_ex) {
            return std::unexpected(
                std::format("[PeerLink::create] Failed to query gid at port {} and gid index {}: {}",
                    ib_port,
                    gid_index,
                    gid_ex.error()
                )
            );
        }
        const auto gid = *gid_ex;

        auto queue_pair_ex = QueuePair::create(pd, cq, cq, cfg);
        if (!queue_pair_ex) return std::unexpected(queue_pair_ex.error());
        QueuePair qp = std::move(*queue_pair_ex);

        auto qpn = qp.qp_num();

        RemoteEndpoint local {
            .qpn = qpn,
            .lid = lid,
            .psn = psn,
            .gid = gid,
            // vaddr and rkey unused for SEDN/RECV
        };

        return PeerLink (std::move(qp), ib_port, gid_index, local);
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

    [[nodiscard]] inline std::expected<void, std::string> connect_rc(
        const RemoteEndpoint& remote,
        const enum ibv_mtu path_mtu = IBV_MTU_1024
    ) {
            auto r = qp_state::transition_rc_to_init(qp_.get(), ib_port_)
                .and_then([&]{ return qp_state::transition_rc_to_rtr(qp_.get(), remote, ib_port_, gid_index_, path_mtu); })
                .and_then([&]{ return qp_state::transition_rc_to_rts(qp_.get(), local_endpoint_.psn); });
            if (!r) return std::unexpected(std::move(r).error());
            remote_endpoint_ = remote;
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
    QueuePair qp_;
    uint8_t ib_port_{1};
    int gid_index_{1};
    RemoteEndpoint local_endpoint_{};
    RemoteEndpoint remote_endpoint_{};

    PeerLink (QueuePair qp, uint8_t ib_port, int gid_index, RemoteEndpoint local) :
        qp_ (std::move(qp)), ib_port_(ib_port), gid_index_ (gid_index), local_endpoint_(local) {}

};

} // namespace adder::verbs

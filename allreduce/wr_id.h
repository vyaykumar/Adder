#pragma once
#include <cstdint>
#include <utility>


namespace adder::allreduce {

    enum class WR_OP : uint8_t {
        SEND = 0,
        RECV = 1
    };

    template <typename Tag, typename T>
    struct StrongID {
        T value;

        constexpr bool operator==(const StrongID&) const = default;
    };

    struct StepTag {};
    using StepID = StrongID <StepTag, uint32_t>;

    struct PeerLinkTag {};
    using PeerLinkID = StrongID <PeerLinkTag, uint16_t>;

    struct SlotTag {};
    using SlotID = StrongID <SlotTag, uint8_t>;

    struct unpacked_WR_ID {
        StepID step;
        PeerLinkID peer_link;
        WR_OP op_type;
        SlotID slot;

        constexpr bool operator==(const unpacked_WR_ID &) const = default;
    };

    constexpr uint64_t pack_WR_ID (const StepID step, const PeerLinkID link, const WR_OP op_type, const SlotID slot) noexcept {
        return static_cast<uint64_t>(step.value) << 32 |
               static_cast<uint64_t>(link.value) << 16 |
               static_cast<uint64_t>(std::to_underlying(op_type)) << 8 |
               static_cast<uint64_t>(slot.value);
    }

    constexpr unpacked_WR_ID unpack_WR_ID (const uint64_t wr_id) noexcept {
        return {
            .step = StepID {static_cast<uint32_t> ((wr_id >> 32) & 0xFFFF'FFFF )},
            .peer_link = PeerLinkID {static_cast<uint16_t> ((wr_id >> 16) & 0xFFFF)},
            .op_type = static_cast<WR_OP>((wr_id >> 8) & 0xFF),
            .slot = SlotID {static_cast<uint8_t> (wr_id & 0xFF)}
        };
    }

    static_assert(
      unpack_WR_ID (
          pack_WR_ID (StepID {0x12345678u}, PeerLinkID {0xABCDu}, WR_OP::RECV, SlotID{})
      )
      ==
      unpacked_WR_ID {StepID {0x12345678u}, PeerLinkID {0xABCDu}, WR_OP::RECV, SlotID{}},
      "WR_ID pack/unpack round-trip mismatch"
    );
}
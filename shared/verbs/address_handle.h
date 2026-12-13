#pragma once

#include <cerrno>
#include <expected>
#include <format>
#include <infiniband/verbs.h>
#include <shared/verbs/protection_domain.h>
#include <string>
#include <system_error>

namespace adder::verbs {

    class AddressHandle {
    public:
        [[nodiscard]] static std::expected<AddressHandle, std::string> create(
            const ProtectionDomain& pd, struct ibv_ah_attr& attr)
        {
            if (!pd) return std::unexpected("[AddressHandle::create] ProtectionDomain is null");
            struct ibv_ah* ah = ibv_create_ah(pd.get(), &attr);
            if (!ah) {
                int err = errno;
                return std::unexpected(std::format("[AddressHandle::create] Failed: {} ({})",
                    std::generic_category().message(err), err));
            }
            return AddressHandle(ah);
        }

        ~AddressHandle() { if (ah_) ibv_destroy_ah(ah_); }

        AddressHandle(const AddressHandle&) = delete;
        AddressHandle& operator=(const AddressHandle&) = delete;

        AddressHandle(AddressHandle&& o) noexcept : ah_(o.ah_) { o.ah_ = nullptr; }
        AddressHandle& operator=(AddressHandle&& o) noexcept {
            if (this != &o) { if (ah_) ibv_destroy_ah(ah_); ah_ = o.ah_; o.ah_ = nullptr; }
            return *this;
        }

        [[nodiscard]] struct ibv_ah* get() const noexcept { return ah_; }
        [[nodiscard]] explicit operator bool() const noexcept { return ah_ != nullptr; }

    private:
        explicit AddressHandle(struct ibv_ah* ah) : ah_(ah) {}
        struct ibv_ah* ah_{nullptr};
    };
}
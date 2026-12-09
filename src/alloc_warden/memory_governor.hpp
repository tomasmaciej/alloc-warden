#pragma once

#include <cstdint>
#include <memory>
#include <optional>

namespace alloc_warden {

using Bytes = std::uint64_t;

struct MemorySnapshot {
    Bytes budget;
    Bytes reserved;
    Bytes available;
};

// Tracks estimated allocations, not physical memory or OS limits.
class MemoryGovernor final {
    struct State;

   public:
    class Reservation final {
       public:
        Reservation(const Reservation&) = delete;
        Reservation& operator=(const Reservation&) = delete;
        Reservation(Reservation&& other) noexcept;
        Reservation& operator=(Reservation&& other) noexcept;
        ~Reservation();

        [[nodiscard]] Bytes bytes() const noexcept;
        // Only decreases a reservation. Returns false if new_size exceeds its current size.
        [[nodiscard]] bool shrink(Bytes new_size) noexcept;
        void reset() noexcept;

       private:
        friend class MemoryGovernor;
        Reservation(std::shared_ptr<State> state, Bytes bytes) noexcept;
        std::shared_ptr<State> state_;
        Bytes bytes_ = 0;
    };

    explicit MemoryGovernor(Bytes budget);
    MemoryGovernor(const MemoryGovernor&) = delete;
    MemoryGovernor& operator=(const MemoryGovernor&) = delete;

    [[nodiscard]] std::optional<Reservation> try_reserve(Bytes bytes);
    [[nodiscard]] MemorySnapshot snapshot() const;
    // Rejects a limit below current reservations; never revokes live reservations.
    [[nodiscard]] bool set_budget(Bytes budget);

   private:
    std::shared_ptr<State> state_;
};

}  // namespace alloc_warden

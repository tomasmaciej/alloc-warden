#include "alloc_warden/memory_governor.hpp"

#include <mutex>
#include <utility>

namespace alloc_warden {

struct MemoryGovernor::State {
    explicit State(Bytes limit) : budget(limit) {}
    std::mutex mutex;
    Bytes budget;
    Bytes reserved = 0;
};

MemoryGovernor::MemoryGovernor(Bytes budget) : state_(std::make_shared<State>(budget)) {}

std::optional<MemoryGovernor::Reservation> MemoryGovernor::try_reserve(Bytes bytes) {
    std::lock_guard lock(state_->mutex);
    if (bytes > state_->budget - state_->reserved) {
        return std::nullopt;
    }
    state_->reserved += bytes;
    return Reservation(state_, bytes);
}

MemorySnapshot MemoryGovernor::snapshot() const {
    std::lock_guard lock(state_->mutex);
    return {state_->budget, state_->reserved, state_->budget - state_->reserved};
}

bool MemoryGovernor::set_budget(Bytes budget) {
    std::lock_guard lock(state_->mutex);
    if (budget < state_->reserved) {
        return false;
    }
    state_->budget = budget;
    return true;
}

MemoryGovernor::Reservation::Reservation(std::shared_ptr<State> state, Bytes bytes) noexcept
    : state_(std::move(state)), bytes_(bytes) {}

MemoryGovernor::Reservation::Reservation(Reservation&& other) noexcept
    : state_(std::move(other.state_)), bytes_(std::exchange(other.bytes_, 0)) {}

MemoryGovernor::Reservation& MemoryGovernor::Reservation::operator=(Reservation&& other) noexcept {
    if (this != &other) {
        reset();
        state_ = std::move(other.state_);
        bytes_ = std::exchange(other.bytes_, 0);
    }
    return *this;
}

MemoryGovernor::Reservation::~Reservation() {
    reset();
}

Bytes MemoryGovernor::Reservation::bytes() const noexcept {
    return bytes_;
}

bool MemoryGovernor::Reservation::shrink(Bytes new_size) noexcept {
    if (new_size > bytes_) {
        return false;
    }
    if (state_) {
        std::lock_guard lock(state_->mutex);
        state_->reserved -= bytes_ - new_size;
    }
    bytes_ = new_size;
    return true;
}

void MemoryGovernor::Reservation::reset() noexcept {
    // Keep State alive until after unlocking, even if the governor is gone.
    if (state_) {
        {
            std::lock_guard lock(state_->mutex);
            state_->reserved -= bytes_;
        }
        state_.reset();
    }
    bytes_ = 0;
}

}  // namespace alloc_warden

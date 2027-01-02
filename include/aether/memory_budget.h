#ifndef AETHER_MEMORY_BUDGET_H
#define AETHER_MEMORY_BUDGET_H

#include "aether/common.h"

#include <atomic>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>

namespace aether {

inline constexpr size_t kDefaultArrayBufferExternalBudget =
    2ULL * 1024ULL * 1024ULL * 1024ULL;

/**
 * Shared accounting state owned by an IsolateHeap.
 *
 * The state deliberately outlives the heap when a MemoryCharge is kept by host
 * code.  It contains no raw pointer back to the isolate, so releasing such a
 * charge after isolate teardown remains valid.
 */
struct MemoryBudgetState {
    explicit MemoryBudgetState(
        size_t total_limit = kDefaultHeapBudget,
        size_t array_buffer_limit = kDefaultArrayBufferExternalBudget) noexcept
        : total_limit_(total_limit),
          has_total_limit_(total_limit != 0),
          array_buffer_limit_(array_buffer_limit) {}

    bool TryCharge(size_t bytes, bool array_buffer) noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        if (array_buffer) {
            if (bytes > std::numeric_limits<size_t>::max() - array_buffer_bytes_) {
                return false;
            }
            if (array_buffer_limit_ != 0 &&
                array_buffer_bytes_ + bytes > array_buffer_limit_) {
                return false;
            }
        }
        const size_t limit = total_limit_.load(std::memory_order_relaxed);
        const bool has_limit = has_total_limit_.load(std::memory_order_relaxed);
        size_t cur = charged_bytes_.load(std::memory_order_relaxed);
        for (;;) {
            if (bytes > std::numeric_limits<size_t>::max() - cur) return false;
            if (has_limit && cur + bytes > limit) return false;
            if (charged_bytes_.compare_exchange_weak(cur, cur + bytes,
                                                     std::memory_order_relaxed,
                                                     std::memory_order_relaxed)) {
                break;
            }
        }
        if (array_buffer) array_buffer_bytes_ += bytes;
        return true;
    }

    bool TryReserveManaged(size_t bytes) noexcept {
        if (!has_total_limit_.load(std::memory_order_relaxed)) {
            charged_bytes_.fetch_add(bytes, std::memory_order_relaxed);
            managed_bytes_.fetch_add(bytes, std::memory_order_relaxed);
            return true;
        }
        const size_t limit = total_limit_.load(std::memory_order_relaxed);
        size_t cur = charged_bytes_.load(std::memory_order_relaxed);
        for (;;) {
            if (bytes > std::numeric_limits<size_t>::max() - cur) return false;
            if (cur + bytes > limit) return false;
            if (charged_bytes_.compare_exchange_weak(cur, cur + bytes,
                                                     std::memory_order_relaxed,
                                                     std::memory_order_relaxed)) {
                break;
            }
        }
        managed_bytes_.fetch_add(bytes, std::memory_order_relaxed);
        return true;
    }

    void ReleaseCharge(size_t bytes, bool array_buffer) noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        size_t cur = charged_bytes_.load(std::memory_order_relaxed);
        while (!charged_bytes_.compare_exchange_weak(cur, bytes > cur ? 0 : cur - bytes,
                                                     std::memory_order_relaxed,
                                                     std::memory_order_relaxed)) {}
        if (array_buffer) {
            array_buffer_bytes_ = bytes > array_buffer_bytes_
                ? 0 : array_buffer_bytes_ - bytes;
        }
    }

    void ReleaseManaged(size_t bytes) noexcept {
        size_t mcur = managed_bytes_.load(std::memory_order_relaxed);
        while (!managed_bytes_.compare_exchange_weak(mcur, bytes > mcur ? 0 : mcur - bytes,
                                                     std::memory_order_relaxed,
                                                     std::memory_order_relaxed)) {}
        size_t ccur = charged_bytes_.load(std::memory_order_relaxed);
        while (!charged_bytes_.compare_exchange_weak(ccur, bytes > ccur ? 0 : ccur - bytes,
                                                     std::memory_order_relaxed,
                                                     std::memory_order_relaxed)) {}
    }

    void SetTotalLimit(size_t limit, bool has_limit = true) noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        total_limit_.store(limit, std::memory_order_relaxed);
        has_total_limit_.store(has_limit, std::memory_order_release);
    }

    void ClearTotalLimit() noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        total_limit_.store(0, std::memory_order_relaxed);
        has_total_limit_.store(false, std::memory_order_release);
    }

    bool HasTotalLimit() const noexcept {
        return has_total_limit_.load(std::memory_order_acquire);
    }

    size_t TotalLimit() const noexcept {
        return has_total_limit_.load(std::memory_order_acquire)
            ? total_limit_.load(std::memory_order_relaxed) : 0;
    }

    size_t ChargedBytes() const noexcept {
        return charged_bytes_.load(std::memory_order_relaxed);
    }

    size_t ManagedBytes() const noexcept {
        return managed_bytes_.load(std::memory_order_relaxed);
    }

    size_t ArrayBufferBytes() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return array_buffer_bytes_;
    }

private:
    mutable std::mutex mutex_;
    std::atomic<size_t> total_limit_;
    std::atomic<bool> has_total_limit_{true};
    size_t array_buffer_limit_;
    std::atomic<size_t> charged_bytes_{0};
    std::atomic<size_t> managed_bytes_{0};
    size_t array_buffer_bytes_{0};
};

// Implemented by heap.cpp to avoid making this header depend on heap.h.
std::shared_ptr<MemoryBudgetState> CurrentMemoryBudgetState() noexcept;

/**
 * Move-only external/resource charge.
 *
 * A charge never invokes GC.  Resize either completes atomically or throws
 * std::length_error, allowing callers to collect/retry at a safe boundary.
 * When no isolate is current, a private state is used; aggregate per-isolate
 * accounting begins once the charge is created while an isolate is active.
 */
class MemoryCharge {
private:
    struct Holding {
        Holding(std::shared_ptr<MemoryBudgetState> state, bool array_buffer)
            : state(std::move(state)), array_buffer(array_buffer) {}

        ~Holding() {
            if (state && bytes != 0) state->ReleaseCharge(bytes, array_buffer);
        }

        std::shared_ptr<MemoryBudgetState> state;
        size_t bytes{0};
        bool array_buffer{false};
    };

public:
    explicit MemoryCharge(size_t bytes = 0, bool array_buffer = false) {
        auto state = CurrentMemoryBudgetState();
        if (!state) state = std::make_shared<MemoryBudgetState>();
        holding_ = std::make_unique<Holding>(std::move(state), array_buffer);
        if (bytes != 0 && !holding_->state->TryCharge(bytes, array_buffer)) {
            holding_.reset();
            throw std::length_error("Aether memory budget exceeded");
        }
        holding_->bytes = bytes;
    }

    MemoryCharge(const MemoryCharge&) = delete;
    MemoryCharge& operator=(const MemoryCharge&) = delete;
    MemoryCharge(MemoryCharge&&) noexcept = default;
    MemoryCharge& operator=(MemoryCharge&&) noexcept = default;

    void Resize(size_t bytes) {
        if (!holding_) {
            auto state = CurrentMemoryBudgetState();
            if (!state) state = std::make_shared<MemoryBudgetState>();
            holding_ = std::make_unique<Holding>(std::move(state), false);
        }

        const size_t old_bytes = holding_->bytes;
        if (bytes > old_bytes) {
            const size_t delta = bytes - old_bytes;
            if (!holding_->state->TryCharge(delta, holding_->array_buffer)) {
                throw std::length_error("Aether memory budget exceeded");
            }
        } else if (old_bytes > bytes) {
            holding_->state->ReleaseCharge(old_bytes - bytes, holding_->array_buffer);
        }
        holding_->bytes = bytes;
    }

    size_t Bytes() const noexcept {
        return holding_ ? holding_->bytes : 0;
    }

    ~MemoryCharge() = default;

private:
    std::unique_ptr<Holding> holding_;
};

} // namespace aether

#endif // AETHER_MEMORY_BUDGET_H

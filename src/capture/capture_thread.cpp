#include "capture/capture_thread.hpp"

#include <algorithm>
#include <exception>

namespace snapback {

std::int64_t CaptureThread::steady_now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void CaptureThread::record_failure(const char* reason) noexcept {
    // Clear running_ before setting failed_, so health() never reports both. Publish the reason
    // under failure_mutex_ first, so a failed() reader never sees an empty explanation.
    running_.store(false, std::memory_order_release);
    try {
        std::lock_guard lock(failure_mutex_);
        failure_reason_ = reason;
    } catch (...) {
        // The boolean still reports failure if allocating the diagnostic text fails.
    }
    failed_.store(true, std::memory_order_release);
}

void CaptureThread::start(InputHook* hook) {
    // Guard first: exchange returns the previous value, so a second start() without an
    // intervening stop() bails out here. Without it, the assignment to hook_thread_ below
    // would overwrite a joinable std::thread, which calls std::terminate.
    if (running_.exchange(true, std::memory_order_acq_rel)) return;
    // A hook can return on its own. Its thread is finished but remains joinable until
    // somebody joins it; reclaim that thread before assigning a new one on restart.
    if (hook_thread_.joinable()) {
        hook_thread_.join();
        // The old thread clears running_ as it exits, which can undo the exchange above.
        running_.store(true, std::memory_order_release);
    }

    stop_requested_.store(false, std::memory_order_release);
    // Health reports drops for the current capture run, not the lifetime of the process.
    // Reset only after accepting a real restart so an ignored duplicate start cannot erase
    // evidence of backpressure while the existing hook is still running.
    dropped_.store(0, std::memory_order_relaxed);
    failed_.store(false, std::memory_order_release);
    has_event_.store(false, std::memory_order_release);
    input_observed_.store(false, std::memory_order_release);
    last_event_ms_.store(0, std::memory_order_relaxed);
    {
        std::lock_guard lock(failure_mutex_);
        failure_reason_.clear();
    }
    hook_ = hook ? hook : &InputHook::instance();
    hook_thread_ = std::thread([this] {
        try {
            hook_->run([this](CaptureEvent ev) noexcept {
                // This runs inside the OS low-level hook callback; a C++ exception unwinding
                // through that boundary is undefined behavior, so swallow everything.
                try {
                    const bool direct_input =
                        ev.event_type == EventType::KeyPress ||
                        ev.event_type == EventType::KeyRelease ||
                        ev.event_type == EventType::MouseMove ||
                        ev.event_type == EventType::MouseClick ||
                        ev.event_type == EventType::MouseScroll;
                    // The engine is not draining fast enough; count the drop for health
                    // reporting.
                    if (!buffer_.push(std::move(ev))) {
                        dropped_.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        last_event_ms_.store(steady_now_ms(), std::memory_order_relaxed);
                        has_event_.store(true, std::memory_order_release);
                        if (direct_input) {
                            input_observed_.store(true, std::memory_order_release);
                        }
                        if (wake_signal_) wake_signal_->notify();
                    }
                } catch (...) {
                    dropped_.fetch_add(1, std::memory_order_relaxed);
                }
            }, stop_requested_);
            if (!stop_requested_.load(std::memory_order_acquire)) {
                record_failure("input hook stopped unexpectedly");
            }
        } catch (const std::exception&) {
            record_failure("input hook threw an exception");
        } catch (...) {
            record_failure("input hook threw an unknown exception");
        }
        running_.store(false, std::memory_order_release);
        if (wake_signal_) wake_signal_->notify();
    });
}

void CaptureThread::stop() noexcept {
    // Stop the same hook start() ran, not the singleton — otherwise an injected fake would
    // never be told to return and the join below would hang forever.
    stop_requested_.store(true, std::memory_order_release);
    if (hook_) hook_->stop();
    if (hook_thread_.joinable()) hook_thread_.join();
    hook_ = nullptr;
    // Cleared last, after the thread is definitely gone, so a concurrent start() can't
    // slip past the guard and race the assignment to hook_thread_.
    running_.store(false, std::memory_order_release);
}

std::optional<std::string> CaptureThread::failure_reason() const {
    if (!failed()) return std::nullopt;
    std::lock_guard lock(failure_mutex_);
    return failure_reason_;
}

std::optional<std::int64_t> CaptureThread::last_event_age_ms() const {
    if (!has_event_.load(std::memory_order_acquire)) return std::nullopt;
    return std::max<std::int64_t>(0, steady_now_ms() -
                                         last_event_ms_.load(std::memory_order_relaxed));
}

}  // namespace snapback

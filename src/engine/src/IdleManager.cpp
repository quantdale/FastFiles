#include "IdleManager.h"

namespace ffengine {

namespace {
#ifdef FF_IDLE_MANAGER_TESTING
// The monitor cadence is compressed for the deterministic unit test; the
// production binary keeps the 15-second check interval.
constexpr std::chrono::milliseconds kCheckInterval{10};
#else
constexpr std::chrono::milliseconds kCheckInterval{15000};
#endif
}

IdleManager::~IdleManager() {
    Stop();
}

void IdleManager::Start(std::chrono::milliseconds idleTimeout,
                         std::function<void()> onIdleTimeout,
                         std::function<void()> onIdleDrop,
                         std::function<void()> onReconnectNeeded) {
    std::lock_guard<std::mutex> lock(mutex_);
    idleTimeout_ = idleTimeout;
    onIdleTimeout_ = std::move(onIdleTimeout);
    onIdleDrop_ = std::move(onIdleDrop);
    onReconnectNeeded_ = std::move(onReconnectNeeded);
    lastActivity_ = std::chrono::steady_clock::now();
    droppedForIdle_ = false;
    dropInFlight_ = false;
    maintenanceInFlight_ = false;
    reconnectPending_ = false;
    running_ = true;
    thread_ = std::thread(&IdleManager::MonitorLoop, this);
}

void IdleManager::Stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_) {
            return;
        }
        running_ = false;
    }
    cv_.notify_all();
    if (thread_.joinable()) {
        thread_.join();
    }
}

void IdleManager::NotifyActivity() {
    bool shouldReconnect = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        lastActivity_ = std::chrono::steady_clock::now();
        ++activityGeneration_;
        if (droppedForIdle_) {
            if (dropInFlight_) {
                // The drop is landing right now: reconnecting before it lands
                // would be undone by the drop. Record the reconnect and let
                // MonitorLoop publish it once the drop has returned (D1).
                reconnectPending_ = true;
            } else {
                droppedForIdle_ = false;
                shouldReconnect = true;
            }
        }
    }
    if (shouldReconnect && onReconnectNeeded_) {
        onReconnectNeeded_();
    }
}

void IdleManager::SetUiConnected(const bool connected) {
    bool shouldReconnect = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        uiConnected_ = connected;
        lastActivity_ = std::chrono::steady_clock::now();
        if (connected) {
            ++activityGeneration_;
            if (droppedForIdle_) {
                if (dropInFlight_) {
                    reconnectPending_ = true;
                } else {
                    droppedForIdle_ = false;
                    shouldReconnect = true;
                }
            }
        }
    }
    if (shouldReconnect && onReconnectNeeded_) {
        onReconnectNeeded_();
    }
}

void IdleManager::NotifyActiveClients(const size_t activeClientCount) {
    SetUiConnected(activeClientCount > 0);
}

void IdleManager::MonitorLoop() {
    std::unique_lock<std::mutex> lock(mutex_);
    while (running_) {
        cv_.wait_for(lock, kCheckInterval, [this] { return !running_; });
        if (!running_) {
            break;
        }

        const auto idleFor = std::chrono::steady_clock::now() - lastActivity_;
        // Never drop the privileged connection while any UI window is
        // actively connected; only enter idle maintenance/drop once no UI
        // clients remain and the full idle timeout has elapsed.
        if (!uiConnected_ && !droppedForIdle_ && !maintenanceInFlight_ && idleFor >= idleTimeout_) {
            maintenanceInFlight_ = true;
            // D1: epoch of this idle decision. Activity (or a UI connecting)
            // during the unlocked maintenance callback invalidates the drop
            // for this epoch without falsely triggering a reconnect before
            // onIdleDrop_ has ever run.
            const unsigned long long epoch = activityGeneration_;
            lock.unlock();
            if (onIdleTimeout_) {
                onIdleTimeout_();
            }
            lock.lock();
            maintenanceInFlight_ = false;
            if (running_ && !uiConnected_ && activityGeneration_ == epoch && !droppedForIdle_) {
                // Maintenance finished without activity and Stop() was not called.
                // Run the drop outside the mutex, keeping dropInFlight_ set under
                // it so activity arriving during the drop defers its reconnect.
                droppedForIdle_ = true;
                dropInFlight_ = true;
                lock.unlock();
                if (onIdleDrop_) {
                    onIdleDrop_();
                }
                lock.lock();
                dropInFlight_ = false;
                if (running_ && reconnectPending_) {
                    reconnectPending_ = false;
                    droppedForIdle_ = false;
                    lock.unlock();
                    if (onReconnectNeeded_) {
                        onReconnectNeeded_();
                    }
                    lock.lock();
                }
            }
        }
    }
}

} // namespace ffengine

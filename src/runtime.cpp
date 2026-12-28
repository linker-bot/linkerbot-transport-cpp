#include <linkerbot/transport/runtime.hpp>

#include <condition_variable>
#include <map>
#include <mutex>
#include <optional>
#include <thread>
#include <tuple>
#include <utility>

namespace linkerbot::transport {
    namespace {
        bool same_scheduling(const SessionOptions &a, const SessionOptions &b) {
            return std::tie(a.tx_capacity, a.separate_policy_capacity, a.fifo_capacity,
                            a.latest_capacity, a.fifo_unit, a.endpoint_fifo, a.aging_quantum,
                            a.send_period, a.max_consecutive_send_errors, a.domain_round_robin,
                            a.max_route_keys, a.max_pending_rx, a.max_batch_frames) ==
                   std::tie(b.tx_capacity, b.separate_policy_capacity, b.fifo_capacity,
                            b.latest_capacity, b.fifo_unit, b.endpoint_fifo, b.aging_quantum,
                            b.send_period, b.max_consecutive_send_errors, b.domain_round_robin,
                            b.max_route_keys, b.max_pending_rx, b.max_batch_frames);
        }

        struct RecoveryAttempt {
            const std::thread::id kOwner = std::this_thread::get_id();
            std::mutex mutex;
            std::condition_variable changed;
            std::optional<Deadline> completed_at;
            uint64_t generation = 0;
            std::exception_ptr error;
        };
        struct Channel {
            can::CANBusLease lease;
            std::shared_ptr<Session> session;
            ChannelSpec spec;
            mutable std::mutex mutex;
            size_t devices = 0;
            bool closing = false;
            bool closed = false;
            std::exception_ptr close_error;
            std::shared_ptr<RecoveryAttempt> recovery;

            Channel(can::CANBusLease connection, std::shared_ptr<Session> parent,
                    ChannelSpec specification)
                : lease(std::move(connection)), session(std::move(parent)),
                  spec(std::move(specification)) {}

            void acquire() {
                std::lock_guard<std::mutex> lock(mutex);
                if (closing || closed || (recovery && !recovery->completed_at)) {
                    throw can::FaultedError("channel release is incomplete or already closed");
                }
                ++devices;
            }
            void release() {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (devices > 1) {
                        --devices;
                        return;
                    }
                    closing = true;
                }
                try {
                    session->close();
                    lease.close();
                } catch (...) {
                    std::lock_guard<std::mutex> lock(mutex);
                    close_error = std::current_exception();
                    throw;
                }
                std::lock_guard<std::mutex> lock(mutex);
                devices = 0;
                closed = true;
                closing = false;
                close_error = {};
            }
        };

        struct LogicalLease {
            std::shared_ptr<Channel> channel;
            bool active = false;
            explicit LogicalLease(std::shared_ptr<Channel> owner)
                : channel(std::move(owner)), active(true) {
                channel->acquire();
            }
            ~LogicalLease() {
                if (active) {
                    try {
                        release();
                    } catch (...) {
                        // The physical lease destructor retains failed cleanup ownership.
                        std::lock_guard<std::mutex> lock(channel->mutex);
                        channel->close_error = std::current_exception();
                    }
                }
            }
            void release() {
                if (active) {
                    channel->release();
                    active = false;
                }
            }
        };
    } // namespace

    struct TransportRuntime::Impl {
        struct Entry {
            std::weak_ptr<Channel> channel;
            std::condition_variable changed;
            bool opening = false;
            std::thread::id initializer;
            uint64_t attempt = 0;
        };
        struct WaitEdge {
            Entry *entry;
            std::thread::id initializer;
            uint64_t attempt;
        };
        can::SharedCANBusPool pool;
        mutable std::mutex mutex;
        std::map<can::CANBusKey, std::shared_ptr<Entry>> channels;
        decltype(channels)::iterator next_cleanup = channels.end();
        std::map<std::thread::id, WaitEdge> waiters;

        // At most one key is added per open. Inspect two slots to catch up
        // with abandoned keys without sweeping every live channel each time.
        void prune_channels() {
            for (int n = 0; n < 2 && !channels.empty(); ++n) {
                if (next_cleanup == channels.end()) {
                    next_cleanup = channels.begin();
                }
                const auto current = next_cleanup++;
                const auto &entry = current->second;
                // Waiters keep a strong reference while their WaitEdge is live.
                if (!entry ||
                    (entry.use_count() == 1 && !entry->opening && entry->channel.expired())) {
                    channels.erase(current);
                }
            }
        }

        std::shared_ptr<Channel> find(const can::CANBusKey &key) const {
            std::lock_guard<std::mutex> lock(mutex);
            const auto it = channels.find(key);
            if (it == channels.end() || !it->second) {
                return {};
            }
            return it->second->channel.lock();
        }
    };
    TransportRuntime::TransportRuntime()
        : impl_([] {
              static const auto core = std::make_shared<Impl>();
              return core;
          }()) {}
    std::shared_ptr<DeviceSession> TransportRuntime::open_device(ChannelSpec channel,
                                                                 DeviceSpec device,
                                                                 Session::Factory factory) {
        if (channel.configuration_fingerprint.empty() || !factory || device.identity.empty() ||
            device.scheduling.send_period.count() < 0 ||
            (device.channel_reset != ChannelResetPolicy::kAllowCoordinatedReset &&
             device.channel_reset != ChannelResetPolicy::kRequireDetach)) {
            throw can::ValidationError("channel fingerprint and factory must be explicit");
        }
        std::shared_ptr<Channel> context;
        std::shared_ptr<Impl::Entry> entry;
        {
            std::unique_lock<std::mutex> lock(impl_->mutex);
            impl_->prune_channels();
            auto &slot = impl_->channels[channel.key];
            if (!slot) {
                slot = std::make_shared<Impl::Entry>();
            }
            entry = slot;
            while (entry->opening) {
                const auto caller = std::this_thread::get_id();
                auto owner = entry->initializer;
                for (;;) {
                    if (owner == caller) {
                        throw can::ValidationError("cyclic channel initialization");
                    }
                    const auto waiting = impl_->waiters.find(owner);
                    if (waiting == impl_->waiters.end()) {
                        break;
                    }
                    const auto &edge = waiting->second;
                    if (!edge.entry->opening || edge.entry->attempt != edge.attempt ||
                        edge.entry->initializer != edge.initializer) {
                        break;
                    }
                    owner = edge.initializer;
                }
                if (!impl_->waiters
                         .emplace(caller,
                                  Impl::WaitEdge{entry.get(), entry->initializer, entry->attempt})
                         .second) {
                    throw can::ValidationError("reentrant initialization of the same channel");
                }
                struct ClearWait {
                    Impl *core;
                    std::thread::id thread;
                    ~ClearWait() {
                        core->waiters.erase(thread);
                    }
                } waiting{impl_.get(), caller};
                entry->changed.wait(lock);
            }
            context = entry->channel.lock();
            if (!context) {
                entry->opening = true;
                entry->initializer = std::this_thread::get_id();
                ++entry->attempt;
            }
        }
        if (!context) {
            try {
                auto lease = impl_->pool.acquire(channel.key, std::move(factory));
                auto session = Session::share(lease.shared_bus());
                session->configure(channel.scheduling);
                context = std::make_shared<Channel>(std::move(lease), session, channel);
                std::lock_guard<std::mutex> lock(impl_->mutex);
                entry->channel = context;
                entry->opening = false;
                entry->changed.notify_all();
            } catch (...) {
                std::lock_guard<std::mutex> lock(impl_->mutex);
                entry->opening = false;
                entry->changed.notify_all();
                throw;
            }
        }
        if (context->spec.configuration_fingerprint != channel.configuration_fingerprint ||
            !same_scheduling(context->spec.scheduling, channel.scheduling)) {
            throw can::ValidationError("shared channel configurations differ");
        }
        auto lease = std::make_shared<LogicalLease>(context);
        std::function<void()> release = [lease] { lease->release(); };
        auto handle = context->session->attach_device(
            std::move(device.identity), std::move(device.scheduling), device.channel_reset);
        handle->set_channel_release(std::move(release));
        return handle;
    }
    size_t TransportRuntime::active_devices(const can::CANBusKey &key) const {
        const auto context = impl_->find(key);
        if (!context) {
            return 0;
        }
        std::lock_guard<std::mutex> lock(context->mutex);
        return context->devices;
    }
    std::shared_ptr<DeviceSession>
    TransportRuntime::rebind_device(const can::CANBusKey &key,
                                    const std::shared_ptr<DeviceSession> &previous,
                                    DeviceSpec device, Deadline deadline) {
        const auto context = impl_->find(key);
        if (!context || !previous || previous->closed() ||
            previous->health().channel_instance != context->session->health().channel_instance) {
            throw can::ValidationError("rebind requires an active handle on this channel");
        }
        if (device.identity.empty() || device.scheduling.send_period.count() < 0 ||
            (device.channel_reset != ChannelResetPolicy::kAllowCoordinatedReset &&
             device.channel_reset != ChannelResetPolicy::kRequireDetach)) {
            throw can::ValidationError("invalid replacement device profile");
        }
        // Pin the connection before releasing the previous device's logical lease.
        auto lease = std::make_shared<LogicalLease>(context);
        std::function<void()> release = [lease] { lease->release(); };
        previous->close_until(deadline);
        auto handle = context->session->attach_device(
            std::move(device.identity), std::move(device.scheduling), device.channel_reset);
        handle->set_channel_release(std::move(release));
        return handle;
    }
    SessionHealth TransportRuntime::channel_health(const can::CANBusKey &key) const {
        const auto context = impl_->find(key);
        if (!context) {
            throw can::ClosedError("channel has no active owner");
        }
        return context->session->health();
    }
    can::TransportHealth
    TransportRuntime::channel_transport_health(const can::CANBusKey &key) const {
        const auto context = impl_->find(key);
        if (!context) {
            throw can::ClosedError("channel has no active owner");
        }
        return context->session->transport_health();
    }
    uint64_t TransportRuntime::recover_channel(const can::CANBusKey &key,
                                               uint64_t observed_generation) {
        return recover_channel_until(key, observed_generation, Deadline::max());
    }
    uint64_t TransportRuntime::recover_channel_until(const can::CANBusKey &key,
                                                     uint64_t observed_generation,
                                                     Deadline deadline) {
        const auto context = impl_->find(key);
        if (!context) {
            throw can::ClosedError("channel has no active owner");
        }
        std::shared_ptr<RecoveryAttempt> attempt;
        bool owner = false;
        {
            std::lock_guard<std::mutex> lock(context->mutex);
            if (Clock::now() >= deadline) {
                throw can::TimeoutError("channel recovery deadline expired before admission");
            }
            if (context->closing || context->closed) {
                throw can::ValidationError("channel reset requires all devices to permit it");
            }
            attempt = context->recovery;
            if (!attempt || attempt->completed_at) {
                attempt = std::make_shared<RecoveryAttempt>();
                context->recovery = attempt;
                owner = true;
            } else if (attempt->kOwner == std::this_thread::get_id()) {
                throw can::ValidationError("cannot reenter channel recovery from its factory");
            }
        }
        if (owner) {
            std::exception_ptr error;
            uint64_t generation = 0;
            try {
                generation = context->session->recover_until(observed_generation, deadline);
            } catch (...) {
                error = std::current_exception();
            }
            std::lock_guard<std::mutex> lock(context->mutex);
            std::lock_guard<std::mutex> result_lock(attempt->mutex);
            attempt->generation = generation;
            attempt->error = std::move(error);
            attempt->completed_at = Clock::now();
            attempt->changed.notify_all();
        }
        std::unique_lock<std::mutex> lock(attempt->mutex);
        const auto finished = [&] { return attempt->completed_at.has_value(); };
        if (deadline == Deadline::max()) {
            attempt->changed.wait(lock, finished);
        } else if (!attempt->changed.wait_until(lock, deadline, finished) ||
                   attempt->completed_at.value_or(deadline) >= deadline) {
            // A synchronous driver may have completed the reset after this
            // caller's deadline. Keep that generation for other callers.
            throw can::TimeoutError("channel recovery did not finish before the deadline");
        }
        if (attempt->error) {
            std::rethrow_exception(attempt->error);
        }
        return attempt->generation;
    }
} // namespace linkerbot::transport

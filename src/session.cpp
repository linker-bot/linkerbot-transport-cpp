#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <linkerbot/can/dispatcher.hpp>
#include <linkerbot/can/errors.hpp>
#include <linkerbot/can/frame.hpp>
#include <linkerbot/can/managed_bus.hpp>
#include <linkerbot/can/pool.hpp>
#include <linkerbot/transport/session.hpp>
#include <list>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>
#include <type_traits>
#include <utility>

namespace linkerbot::transport {
    struct DeviceSession::State {
        std::shared_ptr<Session> session;
        std::string endpoint;
        uint64_t generation = 0;
        uint64_t channel_instance = 0;
        mutable std::mutex gate;
        std::mutex closer;
        std::condition_variable close_changed;
        bool close_active = false;
        bool closing = false;
        std::atomic<bool> closed{true};
        using Inboxes = std::list<std::shared_ptr<RouteInbox>>;
        Inboxes inboxes;
        std::condition_variable work_changed;
        std::map<std::thread::id, size_t> operations;
        std::shared_ptr<ChangeSignal> signal;
        std::shared_ptr<ChangeSignal> device_signal;
        DeviceOptions options;
        ChannelResetPolicy reset_policy = ChannelResetPolicy::kAllowCoordinatedReset;
        std::atomic<bool> faulted{false};
        std::atomic<uint32_t> consecutive_send_errors{0};
        std::atomic<uint64_t> completion_revision{0};
        Deadline next_eligible{};
        std::function<void()> channel_release;

        // Caller holds gate. A writer fault can race registration, so recheck
        // after the inbox is visible to the writer's route invalidation.
        void remember_inbox(const std::shared_ptr<RouteInbox> &inbox, Inboxes &retired) {
            if (inbox->health().generation != generation) {
                inbox->close();
                throw can::ClosedError("device generation is stale");
            }
            if (faulted.load()) {
                inbox->close();
                throw can::FaultedError("device send policy is faulted");
            }
            // A captured object's destructor may re-enter this device. Retire
            // closed inboxes without dropping their last reference under gate.
            for (auto it = inboxes.begin(); it != inboxes.end();) {
                auto old = it++;
                if ((*old)->health().closed) {
                    retired.splice(retired.end(), inboxes, old);
                }
            }
            inboxes.push_back(inbox);
        }
    };

    struct DeviceOperation::State {
        std::shared_ptr<DeviceSession> device;
        std::thread::id thread;
        bool active = false;
        ~State() {
            if (active) {
                auto &registration = *device->state_;
                std::lock_guard<std::mutex> lock(registration.gate);
                auto &count = registration.operations.at(thread);
                if (--count == 0) {
                    registration.operations.erase(thread);
                }
                registration.work_changed.notify_all();
                registration.signal->notify();
            }
        }
    };
    AdmissionDomain::AdmissionDomain(AdmissionLimits limits) : limits_(limits) {
        if (limits.fifo_capacity == 0 || limits.latest_capacity == 0 ||
            (limits.fifo_unit != CapacityUnit::kBatches &&
             limits.fifo_unit != CapacityUnit::kFrames)) {
            throw can::ValidationError("invalid admission domain limits");
        }
    }
    namespace {
        uint64_t next_channel_instance() {
            static std::atomic<uint64_t> next{0};
            return ++next;
        }
        auto current_writer() -> const void *& {
            static thread_local const void *writer = nullptr;
            return writer;
        }
        auto session_cleanup_depth() -> unsigned & {
            static thread_local unsigned depth = 0;
            return depth;
        }
        class SessionCleanupScope {
          public:
            SessionCleanupScope() {
                ++session_cleanup_depth();
            }
            ~SessionCleanupScope() {
                --session_cleanup_depth();
            }
            SessionCleanupScope(const SessionCleanupScope &) = delete;
            SessionCleanupScope &operator=(const SessionCleanupScope &) = delete;
        };
        struct RegistryEntry;
        void release_registry_lifetime(RegistryEntry *entry, uint64_t generation) noexcept;
        struct RegistryLifetime {
            RegistryLifetime() = default;
            ~RegistryLifetime();
            RegistryLifetime(const RegistryLifetime &) = delete;
            RegistryLifetime &operator=(const RegistryLifetime &) = delete;
            RegistryEntry *entry = nullptr;
            uint64_t generation = 0;
        };
    } // namespace
    struct ChangeSignal::State {
        mutable std::mutex mutex;
        mutable std::condition_variable cv;
        uint64_t revision = 0;
    };
    ChangeSignal::ChangeSignal() : state_(std::make_unique<State>()) {}
    ChangeSignal::~ChangeSignal() = default;
    uint64_t ChangeSignal::revision() const {
        std::lock_guard<std::mutex> lock(state_->mutex);
        return state_->revision;
    }
    bool ChangeSignal::wait_until(uint64_t observed, Deadline deadline) const {
        std::unique_lock<std::mutex> lock(state_->mutex);
        const auto changed = [&] { return state_->revision != observed; };
        if (deadline == Deadline::max()) {
            state_->cv.wait(lock, changed);
            return true;
        }
        return state_->cv.wait_until(lock, deadline, changed);
    }
    void ChangeSignal::notify() noexcept {
        std::lock_guard<std::mutex> lock(state_->mutex);
        ++state_->revision;
        state_->cv.notify_all();
    }
    struct ReceiveCounters {
        std::atomic<size_t> pending{0};
        std::atomic<size_t> high_water{0};
        std::atomic<uint64_t> dropped{0};
        void enqueue() {
            const auto depth = pending.fetch_add(1) + 1;
            auto high = high_water.load();
            while (high < depth && !high_water.compare_exchange_weak(high, depth)) {
            }
        }
    };
    struct RouteInbox::State {
        mutable std::mutex mutex;
        std::condition_variable cv;
        std::deque<RoutedMessage> queue;
        RouteHealth health;
        size_t capacity = 512;
        const void *owner = nullptr;
        const void *device = nullptr;
        std::exception_ptr terminal_reason;
        std::shared_ptr<ReceiveCounters> counters;
        bool masked = false;
        std::vector<RouteRule> observed_rules;
        std::function<void(const can::Message &)> on_receive;
        std::shared_ptr<ChangeSignal> signal;
        std::shared_ptr<ChangeSignal> device_signal;
        std::shared_ptr<ChangeSignal> consumer_signal;
        void close_locked(std::exception_ptr reason = {}) {
            if (health.closed) {
                return;
            }
            terminal_reason = std::move(reason);
            health.closed = true;
            health.dropped_on_close += queue.size();
            counters->pending.fetch_sub(queue.size());
            counters->dropped.fetch_add(queue.size());
            queue.clear();
            cv.notify_all();
            signal->notify();
            if (device_signal) {
                device_signal->notify();
            }
            if (consumer_signal) {
                consumer_signal->notify();
            }
        }
    };
    RouteInbox::RouteInbox(std::shared_ptr<State> state) : state_(std::move(state)) {}
    RouteInbox::~RouteInbox() {
        // The receiver may still own State while holding the session lock.
        // Keep destruction of interlock captures on the retiring caller.
        std::function<void(const can::Message &)> retired;
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->close_locked();
        state_->on_receive.swap(retired);
    }
    void RouteInbox::close() noexcept {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->close_locked();
    }
    RouteHealth RouteInbox::health() const {
        std::lock_guard<std::mutex> lock(state_->mutex);
        auto h = state_->health;
        h.pending = state_->queue.size();
        return h;
    }
    std::shared_ptr<ChangeSignal> RouteInbox::notification() const {
        return state_->signal;
    }
    void RouteInbox::set_device_notification(std::shared_ptr<ChangeSignal> signal) {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->device == nullptr) {
            throw can::ValidationError("a device inbox is required");
        }
        if (signal && state_->health.closed) {
            throw can::ClosedError("route is closed");
        }
        state_->consumer_signal.swap(signal);
        if (!state_->queue.empty()) {
            // The original enqueue may already have selected the old consumer.
            auto &active =
                state_->consumer_signal ? state_->consumer_signal : state_->device_signal;
            if (active) {
                active->notify();
            }
        }
    }
    std::optional<RoutedMessage> RouteInbox::try_receive() {
        return receive_until(Deadline::min());
    }
    std::optional<RoutedMessage> RouteInbox::receive_until(Deadline deadline) {
        std::unique_lock<std::mutex> lock(state_->mutex);
        // Do not drop the lock for an expired timed wait on an empty probe.
        if (deadline != Deadline::min()) {
            state_->cv.wait_until(lock, deadline,
                                  [&] { return state_->health.closed || !state_->queue.empty(); });
        }
        if (state_->health.closed) {
            if (state_->terminal_reason) {
                std::rethrow_exception(state_->terminal_reason);
            }
            throw can::ClosedError("route generation is closed");
        }
        if (state_->queue.empty()) {
            return std::nullopt;
        }
        auto message = std::move(state_->queue.front());
        state_->queue.pop_front();
        state_->counters->pending.fetch_sub(1);
        return message;
    }

    struct SendReceipt::State {
        mutable std::mutex mutex;
        std::condition_variable cv;
        SendResult result;
        std::atomic<size_t> progress{0};
        std::atomic<size_t> dispatch_progress{0};
        std::shared_ptr<ChangeSignal> signal;
    };
    SendReceipt::SendReceipt(std::shared_ptr<State> state) : state_(std::move(state)) {}
    SendResult SendReceipt::result() const {
        if (!state_) {
            throw can::ValidationError("empty send receipt");
        }
        std::lock_guard<std::mutex> lock(state_->mutex);
        auto result = state_->result;
        if (result.outcome == SendOutcome::pending) {
            // Read the published completion first: its preceding write count
            // must be visible even if another frame completes during the poll.
            result.dispatch_completed_frames =
                state_->dispatch_progress.load(std::memory_order_acquire);
            result.sent_frames = state_->progress.load(std::memory_order_relaxed);
        }
        return result;
    }
    std::shared_ptr<ChangeSignal> SendReceipt::notification() const {
        if (!state_) {
            throw can::ValidationError("empty send receipt");
        }
        return state_->signal;
    }
    bool SendReceipt::completed() const {
        return result().outcome != SendOutcome::pending;
    }
    SendResult SendReceipt::wait_until(Deadline deadline) const {
        const auto result = wait_result_until(deadline);
        if (result.error) {
            std::rethrow_exception(result.error);
        }
        return result;
    }
    SendResult SendReceipt::wait_result_until(Deadline deadline) const {
        if (!state_) {
            throw can::ValidationError("empty send receipt");
        }
        std::unique_lock<std::mutex> lock(state_->mutex);
        const auto finished = [&] { return state_->result.outcome != SendOutcome::pending; };
        // Older libstdc++ implementations convert steady-clock deadlines to
        // system time. Converting max() can overflow and prevent the writer
        // from acquiring this mutex to publish completion.
        if (deadline == Deadline::max()) {
            state_->cv.wait(lock, finished);
        } else if (!state_->cv.wait_until(lock, deadline, finished)) {
            throw can::TimeoutError(
                "send receipt wait expired; a claimed backend write may still complete");
        }
        return state_->result;
    }
    void SendReceipt::wait() const {
        (void)wait_until(Deadline::max());
    }

    struct Session::Impl {
        // Declared first so it is destroyed last, after writer, subscriptions,
        // leases and owned buses have crossed their cleanup barriers.
        RegistryLifetime registry_lifetime;
        Impl *cleanup_next = nullptr;
        void close();
        struct EndpointTurn {
            uint64_t last_served = 0;
            size_t active = 0;
            uint64_t fifo_scan = 0;
        };
        struct Job {
            std::shared_ptr<void> owner;
            // Stable through retirement under the session mutex. Device turns
            // last until close; ordinary FIFO turns last only while active.
            EndpointTurn *turn = nullptr;
            MessageBatch batch;
            SendOptions options;
            CancellationSource abort;
            std::shared_ptr<SendReceipt::State> receipt;
            Deadline complete_at{};
            std::shared_ptr<Job> retired_next;

            [[nodiscard]] Deadline queue_expiry() const noexcept {
                return options.deadline_policy == DeadlinePolicy::kDispatchStart ? Deadline::max()
                                                                                 : options.deadline;
            }
        };
        // A per-request domain may alias an object owning another device, so its
        // last release may re-enter this session. Hold terminal jobs until the
        // outermost device/session call drops all its locks. Use the jobs' own
        // links: cancellation and teardown must not allocate to defer destruction.
        struct RetiredJobs {
            inline static thread_local RetiredJobs *outer = nullptr;
            std::shared_ptr<Job> head;

            RetiredJobs() noexcept {
                if (outer == nullptr) {
                    outer = this;
                }
            }
            ~RetiredJobs() {
                if (outer == this) {
                    outer = nullptr;
                    while (head) {
                        auto job = std::move(head);
                        head = std::move(job->retired_next);
                    }
                }
            }
            static void hold(const std::shared_ptr<Job> &job) noexcept {
                job->retired_next = std::move(outer->head);
                outer->head = job;
            }
        };
        std::shared_ptr<can::ManagedCANBus> bus;
        std::unique_ptr<can::CANDispatcher> owned_dispatcher;
        can::CANDispatcher *borrowed = nullptr;
        bool owns_bus = false;
        std::vector<std::shared_ptr<can::CANBusLease>> leases;
        can::SubscriptionId subscription = 0;
        mutable std::mutex mutex;
        std::timed_mutex lifecycle;
        std::condition_variable cv;
        std::map<RouteKey, std::weak_ptr<RouteInbox::State>> routes;
        std::map<RouteRule, std::weak_ptr<RouteInbox::State>> patterns;
        std::vector<std::weak_ptr<RouteInbox::State>> observers;
        std::shared_ptr<ReceiveCounters> receive_counters = std::make_shared<ReceiveCounters>();
        uint64_t compatibility_sequence = 0;
        std::map<std::string, std::weak_ptr<DeviceSession::State>> devices;

        // Caller holds mutex. Receive routes are not necessarily transmit IDs.
        void validate_standard_tx_ids(const std::vector<uint32_t> &ids,
                                      const DeviceSession::State *owner) const {
            for (const auto id : ids) {
                if (id > 0x7ff) {
                    throw can::ValidationError("standard CAN transmit ID out of range");
                }
                for (const auto &entry : devices) {
                    const auto peer = entry.second.lock();
                    if (peer && peer.get() != owner &&
                        std::binary_search(peer->options.standard_tx_ids.begin(),
                                           peer->options.standard_tx_ids.end(), id)) {
                        std::ostringstream message;
                        message << "standard CAN transmit ID 0x" << std::hex << id
                                << " already in use";
                        throw can::ValidationError(message.str());
                    }
                }
            }
        }

        void check_recovery_allowed() const {
            for (const auto &entry : devices) {
                const auto peer = entry.second.lock();
                if (peer && peer->reset_policy == ChannelResetPolicy::kRequireDetach) {
                    throw can::ValidationError("channel reset requires all devices to permit it");
                }
            }
        }

        uint64_t next_device = 0;
        bool device_mode = false;
        std::deque<std::shared_ptr<Job>> jobs;
        // Removal may leave an early wakeup; admission never delays one.
        Deadline next_queue_check = Deadline::max();
        std::shared_ptr<Job> claimed;
        std::vector<std::shared_ptr<Job>> cooling;
        std::thread writer;
        bool stopping = false;
        bool recovering = false;
        bool terminal_failure = false;
        bool routing_started = false;
        size_t tx_capacity = 2000;
        SessionOptions options;
        std::set<std::string> stopped_endpoints;
        uint64_t event_order = 0;
        uint64_t lifecycle_revision = 0;
        uint64_t service_order = 0;
        uint64_t fifo_scan = 0;
        std::map<std::string, EndpointTurn> endpoint_turns;
        struct DomainTurn {
            std::weak_ptr<const AdmissionDomain> domain;
            uint64_t order = 0;
        };
        // Admission counts compare domain objects, including aliased shared_ptrs.
        // Per-request domains have no device close hook to retire their history.
        std::map<const AdmissionDomain *, DomainTurn> last_domain;
        uint64_t sequence = 0;
        std::shared_ptr<ChangeSignal> signal = std::make_shared<ChangeSignal>();
        std::function<RouteKey(const can::Message &)> route_key_of;
        SessionHealth health;
        uint64_t instance = next_channel_instance();

        bool domain_in_use(const AdmissionDomain *domain) const {
            const auto uses = [domain](const auto &job) {
                return job && job->options.admission_domain.get() == domain;
            };
            if (uses(claimed) || std::any_of(cooling.begin(), cooling.end(), uses) ||
                std::any_of(jobs.begin(), jobs.end(), uses)) {
                return true;
            }
            return std::any_of(devices.begin(), devices.end(), [domain](const auto &entry) {
                auto peer = entry.second.lock();
                return peer && peer->options.admission_domain.get() == domain;
            });
        }
        void register_domain(const std::shared_ptr<const AdmissionDomain> &domain) {
            const auto found = last_domain.find(domain.get());
            if (found != last_domain.end() && (!domain || !found->second.domain.expired())) {
                return;
            }
            // Only sweep when introducing a domain. Preserve the default (null)
            // turn and discard expired history before reusing an object address.
            for (auto it = last_domain.begin(); it != last_domain.end();) {
                // A borrowed domain's weak_ptr can be empty throughout its
                // lifetime, including during dispatch and the final cooldown.
                if ((it->first != nullptr) && it->second.domain.expired() &&
                    !domain_in_use(it->first)) {
                    it = last_domain.erase(it);
                } else {
                    ++it;
                }
            }
            last_domain.emplace(domain.get(), DomainTurn{domain});
        }

        static bool overlaps(const RouteRule &a, const RouteRule &b) {
            return a.extended == b.extended && ((a.value ^ b.value) & a.mask & b.mask) == 0;
        }
        size_t route_count(const RouteInbox::State *exclude = nullptr) {
            size_t count = 0;
            // Retire stale keys during the existing scan. Otherwise repeatedly
            // changing filters would permanently grow the RX lookup tables.
            const auto add = [&](auto &entries) {
                for (auto it = entries.begin(); it != entries.end();) {
                    auto route = it->second.lock();
                    if (route && route.get() == exclude) {
                        ++it;
                        continue;
                    }
                    if (route) {
                        std::lock_guard<std::mutex> lock(route->mutex);
                        if (!route->health.closed) {
                            ++count;
                            ++it;
                            continue;
                        }
                    }
                    it = entries.erase(it);
                }
            };
            add(routes);
            add(patterns);
            for (const auto &entry : observers) {
                if (auto route = entry.lock(); route && route.get() != exclude) {
                    std::lock_guard<std::mutex> lock(route->mutex);
                    if (!route->health.closed) {
                        count += route->observed_rules.size();
                    }
                }
            }
            return count;
        }

        void finish(const std::shared_ptr<Job> &job, SendOutcome outcome,
                    std::exception_ptr error = {}, size_t sent = 0, bool uncertain = false) {
            std::lock_guard<std::mutex> lock(job->receipt->mutex);
            auto &r = job->receipt->result;
            if (r.outcome != SendOutcome::pending) {
                return;
            }
            RetiredJobs::hold(job);
            if (!job->owner && job->turn != nullptr && --job->turn->active == 0) {
                endpoint_turns.erase(job->options.endpoint);
            }
            r.outcome = outcome;
            r.error = std::move(error);
            r.sent_frames = sent;
            auto *device = static_cast<DeviceSession::State *>(job->owner.get());
            r.dispatch_completed_frames =
                device != nullptr && device->options.send_period.count() != 0 &&
                        outcome != SendOutcome::dispatched
                    ? job->receipt->dispatch_progress.load(std::memory_order_relaxed)
                    : sent;
            r.current_frame_uncertain = uncertain;
            r.completed_at = Clock::now();
            switch (outcome) {
            case SendOutcome::dispatched:
                ++health.dispatched;
                break;
            case SendOutcome::superseded:
                ++health.superseded;
                break;
            case SendOutcome::cancelled:
                ++health.cancelled;
                break;
            case SendOutcome::expired:
                ++health.expired;
                break;
            case SendOutcome::failed:
                ++health.failed;
                break;
            case SendOutcome::pending:
                break;
            }
            if (device != nullptr) {
                device->completion_revision.fetch_add(1, std::memory_order_release);
            }
            job->receipt->cv.notify_all();
            signal->notify();
            if (job->options.completion_signal) {
                job->options.completion_signal->notify();
            } else if ((device != nullptr) && device->device_signal) {
                device->device_signal->notify();
            }
        }
        void finish_unsent(const std::shared_ptr<Job> &job, bool cancelled) {
            std::exception_ptr reason;
            try {
                reason = cancelled
                             ? std::make_exception_ptr(CancelledError("queued send cancelled"))
                             : std::make_exception_ptr(
                                   can::TimeoutError("queued send expired before backend I/O"));
            } catch (...) {
                // Even diagnostic allocation failure must not strand a
                // dequeued receipt or interrupt compaction of terminal jobs.
                reason = std::current_exception();
            }
            finish(job, cancelled ? SendOutcome::cancelled : SendOutcome::expired,
                   std::move(reason));
        }
        void schedule_queue_check(const Job &job, Deadline now) {
            next_queue_check = std::min(next_queue_check, job.queue_expiry());
            // External cancellation tokens do not notify the writer.
            if (job.options.cancellation.can_be_cancelled()) {
                next_queue_check = std::min(next_queue_check, now + std::chrono::milliseconds(2));
            }
        }
        void retire_due_jobs(Deadline now) {
            next_queue_check = Deadline::max();
            const auto end = std::remove_if(jobs.begin(), jobs.end(), [&](const auto &job) {
                const bool cancelled = job->options.cancellation.cancelled();
                if (cancelled || job->queue_expiry() <= now) {
                    // Retirement needs neither a FIFO turn nor permission to write.
                    finish_unsent(job, cancelled);
                    return true;
                }
                schedule_queue_check(*job, now);
                return false;
            });
            if (end != jobs.end()) {
                jobs.erase(end, jobs.end());
                cv.notify_all();
            }
        }
        size_t fifo_cost(const Job &job) const {
            return options.fifo_unit == CapacityUnit::kFrames ? job.batch.frames.size() : 1;
        }
        std::pair<size_t, size_t> pending_units() const {
            size_t fifo = 0;
            size_t latest = 0;
            for (const auto &job : jobs) {
                if (job->options.policy == SendPolicy::latest) {
                    ++latest;
                } else {
                    fifo += fifo_cost(*job);
                }
            }
            return {fifo, latest};
        }
        Deadline oldest_accepted(const std::string *endpoint = nullptr,
                                 const AdmissionDomain *domain = nullptr) const {
            const auto matches = [&](const auto &job) {
                return (endpoint == nullptr || job->options.endpoint == *endpoint) &&
                       (domain == nullptr || job->options.admission_domain.get() == domain);
            };
            auto oldest = claimed && matches(claimed) ? claimed->receipt->result.accepted_at
                                                      : Deadline::max();
            for (const auto &job : jobs) {
                if (matches(job)) {
                    oldest = std::min(oldest, job->receipt->result.accepted_at);
                }
            }
            for (const auto &job : cooling) {
                if (matches(job)) {
                    oldest = std::min(oldest, job->receipt->result.accepted_at);
                }
            }
            return oldest;
        }
        Deadline complete_cooling(bool all = false) {
            auto wake = Deadline::max();
            for (auto it = cooling.begin(); it != cooling.end();) {
                auto &job = *it;
                const auto now = Clock::now();
                if (all || now >= job->complete_at || job->abort.token().cancelled() ||
                    job->options.cancellation.cancelled()) {
                    finish(job, SendOutcome::dispatched, {}, job->batch.frames.size());
                    it = cooling.erase(it);
                    cv.notify_all();
                } else {
                    wake = std::min(wake, job->complete_at);
                    // External tokens do not signal cv.
                    if (job->options.cancellation.can_be_cancelled()) {
                        wake = std::min(wake, now + std::chrono::milliseconds(2));
                    }
                    ++it;
                }
            }
            return wake;
        }
        void close_inboxes_locked(const std::exception_ptr &reason, const void *device = nullptr) {
            const auto close = [&](const auto &entry) {
                if (auto route = entry.lock(); route && (!device || route->device == device)) {
                    std::lock_guard<std::mutex> lock(route->mutex);
                    // Legacy Session routes report ClosedError on invalidation.
                    route->close_locked(route->device ? reason : std::exception_ptr{});
                }
            };
            for (const auto &entry : routes) {
                close(entry.second);
            }
            for (const auto &entry : patterns) {
                close(entry.second);
            }
            for (const auto &entry : observers) {
                close(entry);
            }
            if (device == nullptr) {
                routes.clear();
                patterns.clear();
                observers.clear();
                // Recovery can cancel TX and then time out before resetting
                // the bus. Keep sequence numbers monotonic for surviving RX routes.
                compatibility_sequence = 0;
            }
        }
        void invalidate_sends_locked(const std::exception_ptr &reason) {
            ++lifecycle_revision;
            complete_cooling(true);
            for (auto &job : jobs) {
                job->abort.cancel();
                finish(job, SendOutcome::cancelled, reason);
            }
            jobs.clear();
            if (claimed) {
                claimed->abort.cancel();
            }
            cv.notify_all();
            signal->notify();
        }
        void invalidate_locked(const std::exception_ptr &reason) {
            close_inboxes_locked(reason);
            invalidate_sends_locked(reason);
        }
        void refresh() {
            uint64_t observed_revision = 0;
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (stopping || recovering || terminal_failure) {
                    return;
                }
                observed_revision = lifecycle_revision;
            }
            // Backend diagnostics are copied outside the Session lock. A recover
            // or fault may invalidate that snapshot before it can be applied,
            // including a failed reopen which retains the same generation.
            const auto h = bus ? bus->get_health() : borrowed->get_health();
            RetiredJobs retired;
            std::lock_guard<std::mutex> lock(mutex);
            if (stopping || recovering || terminal_failure ||
                observed_revision != lifecycle_revision) {
                return;
            }
            if (h.generation != health.generation || (!h.connected() && health.open)) {
                invalidate_locked(
                    std::make_exception_ptr(can::ClosedError("physical generation ended")));
                health.generation = h.generation;
            }
            health.open = h.connected();
            if (!h.last_error.empty()) {
                health.last_error = h.last_error;
            }
        }
        void receive(const can::Message &message) noexcept {
            try {
                refresh();
                std::lock_guard<std::mutex> lock(mutex);
                if (stopping || !health.open) {
                    ++health.stale_rx_frames;
                    return;
                }
                try {
                    can::validate_arbitration_id(message.id, message.is_extended);
                    can::validate_frame_flags(message.is_fd, message.is_brs);
                    can::validate_payload_length(message.dlc, message.is_fd
                                                                  ? can::LinkKind::kCanFd
                                                                  : can::LinkKind::kClassic);
                } catch (const std::exception &error) {
                    ++health.invalid_frames;
                    health.last_error = error.what();
                    return;
                }
                ++health.rx_frames;
                health.rx_bytes += message.dlc;
                RouteKey key{message.id, message.is_extended};
                try {
                    if (route_key_of) {
                        key = route_key_of(message);
                    }
                    can::validate_arbitration_id(key.id, key.extended);
                } catch (...) {
                    ++health.route_key_errors;
                    signal->notify();
                    return;
                }
                const auto it = routes.find(key);
                auto route = it == routes.end() ? nullptr : it->second.lock();
                if (route) {
                    bool closed = false;
                    {
                        std::lock_guard<std::mutex> route_lock(route->mutex);
                        closed = route->health.closed;
                    }
                    if (closed) {
                        route.reset();
                    }
                }
                if (!route) {
                    for (const auto &entry : patterns) {
                        if (entry.first.extended == message.is_extended &&
                            (message.id & entry.first.mask) == entry.first.value) {
                            auto candidate = entry.second.lock();
                            if (candidate) {
                                std::lock_guard<std::mutex> route_lock(candidate->mutex);
                                if (!candidate->health.closed) {
                                    route = std::move(candidate);
                                    key = {entry.first.value, entry.first.extended};
                                    break;
                                }
                            }
                        }
                    }
                }
                bool matched = false;
                uint64_t compat_sequence = 0;
                uint64_t order = 0;
                std::shared_ptr<ChangeSignal> consumer;
                bool notify_device = false;
                const auto received = Clock::now();
                // Interlocks and writer claims are serialized by mutex. Run these
                // before even the primary inbox can publish the matching frame.
                const auto matches = [&](const auto &rule) {
                    return rule.extended == message.is_extended &&
                           (message.id & rule.mask) == rule.value;
                };
                for (const auto &entry : observers) {
                    if (auto observer = entry.lock();
                        observer && std::any_of(observer->observed_rules.begin(),
                                                observer->observed_rules.end(), matches)) {
                        std::lock_guard<std::mutex> route_lock(observer->mutex);
                        if (!observer->health.closed && observer->on_receive) {
                            try {
                                observer->on_receive(message);
                            } catch (...) {
                                // Do not leave a claim window before the handler
                                // below reacquires mutex and closes all routes.
                                health.open = false;
                                terminal_failure = true;
                                throw;
                            }
                        }
                    }
                }
                const auto offer = [&](const std::shared_ptr<RouteInbox::State> &target,
                                       RouteKey logical_key, bool observer) {
                    std::lock_guard<std::mutex> route_lock(target->mutex);
                    if (target->health.closed || target->health.generation != health.generation) {
                        return;
                    }
                    if (!matched) {
                        compat_sequence = ++compatibility_sequence;
                        order = ++event_order;
                        matched = true;
                    }
                    if (!observer) {
                        consumer = target->consumer_signal;
                        notify_device = !consumer;
                    }
                    if (target->queue.size() >= target->capacity ||
                        (!observer && options.max_pending_rx != 0 &&
                         receive_counters->pending.load() >= options.max_pending_rx)) {
                        ++target->health.overflow;
                        ++health.overflows;
                        if (!observer) {
                            notify_device = true;
                        } else if (target->consumer_signal) {
                            target->consumer_signal->notify();
                        }
                        target->cv.notify_all();
                        return;
                    }
                    target->queue.push_back({message, health.generation, ++sequence, received,
                                             logical_key, order, compat_sequence, instance});
                    target->counters->enqueue();
                    if (!observer) {
                        ++health.routed_rx_frames;
                    }
                    ++target->health.delivered;
                    target->health.high_water =
                        std::max(target->health.high_water, target->queue.size());
                    target->cv.notify_one();
                    if (observer && target->consumer_signal) {
                        target->consumer_signal->notify();
                    }
                };
                // A route owner may act immediately after receiving this frame.
                // Publish it to observers first so their state cannot lag behind.
                for (const auto &entry : observers) {
                    if (auto observer = entry.lock()) {
                        for (const auto &rule : observer->observed_rules) {
                            if (matches(rule)) {
                                offer(observer, {rule.value, rule.extended}, true);
                                break;
                            }
                        }
                    }
                }
                if (route) {
                    offer(route, key, false);
                }
                // All routes and observers share a signal. Wake their readers
                // once per packet after all inboxes have been updated.
                if (matched) {
                    signal->notify();
                    if (notify_device && route->device_signal) {
                        route->device_signal->notify();
                    }
                    if (consumer) {
                        consumer->notify();
                    }
                } else {
                    ++health.route_misses;
                }
            } catch (const std::exception &error) {
                RetiredJobs retired;
                std::lock_guard<std::mutex> lock(mutex);
                health.last_error = error.what();
                health.open = false;
                terminal_failure = true;
                invalidate_locked(std::current_exception());
            } catch (...) {
                RetiredJobs retired;
                std::lock_guard<std::mutex> lock(mutex);
                health.last_error = "non-standard route failure";
                health.open = false;
                terminal_failure = true;
                invalidate_locked(std::current_exception());
            }
        }
        void run() noexcept {
            current_writer() = this;
            struct ClearWriter {
                ~ClearWriter() {
                    current_writer() = nullptr;
                }
            } clear_writer;
            try {
                for (;;) {
                    refresh();
                    RetiredJobs retired;
                    std::shared_ptr<Job> job;
                    {
                        std::unique_lock<std::mutex> lock(mutex);
                        const auto cooling_wake = complete_cooling();
                        if (retired.head) {
                            continue; // release cooled jobs before another blocking wait
                        }
                        if (jobs.empty() && cooling.empty()) {
                            cv.wait_for(lock, std::chrono::milliseconds(2),
                                        [&] { return stopping || !jobs.empty(); });
                        }
                        if (stopping && jobs.empty()) {
                            break;
                        }
                        if (jobs.empty()) {
                            if (!cooling.empty()) {
                                cv.wait_until(lock, cooling_wake);
                            }
                            continue;
                        }
                        // Priority includes bounded aging; equal ranks retain FIFO.
                        const auto now = Clock::now();
                        if (now >= next_queue_check) {
                            retire_due_jobs(now);
                            if (retired.head) {
                                continue; // release captures before any blocking wait or write
                            }
                        }
                        auto rank = [this, now](const std::shared_ptr<Job> &j) {
                            return static_cast<long long>(j->options.priority) +
                                   std::chrono::duration_cast<std::chrono::milliseconds>(
                                       now - j->receipt->result.accepted_at)
                                           .count() /
                                       options.aging_quantum.count();
                        };
                        auto best = jobs.end();
                        // Honor earlier peer cooldowns without delaying the
                        // periodic backend health refresh for queued work.
                        auto wake = std::min(
                            {next_queue_check, cooling_wake, now + std::chrono::milliseconds(2)});
                        ++fifo_scan;
                        for (auto it = jobs.begin(); it != jobs.end(); ++it) {
                            auto *device = static_cast<DeviceSession::State *>((*it)->owner.get());
                            if ((options.endpoint_fifo || device != nullptr) &&
                                (*it)->options.policy == SendPolicy::fifo) {
                                // Only the first FIFO entry per endpoint may
                                // compete, even when that entry is cooling.
                                auto &seen = (*it)->turn->fifo_scan;
                                if (seen == fifo_scan) {
                                    continue;
                                }
                                seen = fifo_scan;
                            }
                            if (device != nullptr && device->next_eligible > now &&
                                (*it)->options.deadline > now) {
                                wake = std::min(wake, device->next_eligible);
                                wake = std::min(wake, (*it)->options.deadline);
                                continue;
                            }
                            if (best == jobs.end()) {
                                best = it;
                                continue;
                            }
                            if (options.domain_round_robin &&
                                (*it)->options.admission_domain !=
                                    (*best)->options.admission_domain) {
                                if (last_domain.at((*it)->options.admission_domain.get()).order <
                                    last_domain.at((*best)->options.admission_domain.get()).order) {
                                    best = it;
                                }
                                continue;
                            }
                            const bool earlier =
                                (*it)->options.deadline < (*best)->options.deadline;
                            const bool fairer =
                                options.endpoint_fifo &&
                                (*it)->options.deadline == (*best)->options.deadline &&
                                (*it)->turn->last_served < (*best)->turn->last_served;
                            if (rank(*it) > rank(*best) ||
                                (options.endpoint_fifo && rank(*it) == rank(*best) &&
                                 (earlier || fairer))) {
                                best = it;
                            }
                        }
                        if (best == jobs.end()) {
                            cv.wait_until(lock, wake);
                            continue;
                        }
                        job = *best;
                        jobs.erase(best);
                        bool cancelled =
                            job->options.cancellation.cancelled() || job->abort.token().cancelled();
                        if (!cancelled && job->options.cancel_before_claim) {
                            try {
                                cancelled = job->options.cancel_before_claim();
                            } catch (...) {
                                finish(job, SendOutcome::failed, std::current_exception());
                                continue;
                            }
                        }
                        if (cancelled || job->queue_expiry() <= Clock::now()) {
                            finish_unsent(job, cancelled);
                            continue;
                        }
                        if (!health.open) {
                            finish(
                                job, SendOutcome::failed,
                                std::make_exception_ptr(can::ClosedError("session is not open")));
                            continue;
                        }
                        claimed = job;
                        if (auto *owner = static_cast<DeviceSession::State *>(job->owner.get());
                            owner != nullptr && owner->options.send_period.count() != 0) {
                            cooling.reserve(cooling.size() + 1);
                        }
                        ++service_order;
                        if (job->turn != nullptr) {
                            job->turn->last_served = service_order;
                        }
                        if (options.domain_round_robin) {
                            last_domain.at(job->options.admission_domain.get()).order =
                                service_order;
                        }
                        std::lock_guard<std::mutex> receipt_lock(job->receipt->mutex);
                        job->receipt->result.claimed_at = Clock::now();
                        job->receipt->result.claimed_order = ++event_order;
                        signal->notify();
                    }
                    size_t sent = 0;
                    bool uncertain = false;
                    auto outcome = SendOutcome::dispatched;
                    std::exception_ptr error;
                    auto *device = static_cast<DeviceSession::State *>(job->owner.get());
                    can::LocalBatchPacing local;
                    local.dispatch_progress = &job->receipt->dispatch_progress;
                    auto period = options.send_period;
                    if (device != nullptr && device->options.send_period.count() != 0) {
                        period = device->options.send_period;
                        local.enabled = true;
                        local.defer_final_cooldown = true;
                        local.attempt_started = Clock::now();
                        local.cooldown_until = &job->complete_at;
                    }
                    try {
                        const bool dispatch_start =
                            job->options.deadline_policy == DeadlinePolicy::kDispatchStart;
                        if (dispatch_start && Clock::now() >= job->options.deadline) {
                            throw can::TimeoutError("send expired at dispatch entry");
                        }
                        const auto backend_deadline =
                            dispatch_start ? Deadline::max() : job->options.deadline;
                        auto cancelled = [&] {
                            return job->abort.token().cancelled() ||
                                   job->options.cancellation.cancelled();
                        };
                        // This primitive holds the same physical boundary used by
                        // legacy synchronous and queued sends across all pacing.
                        if (bus) {
                            bus->send_batch_until(
                                job->batch.frames, backend_deadline, job->batch.gap,
                                job->batch.initial_delay, cancelled, sent, uncertain,
                                job->options.deadline_policy == DeadlinePolicy::kStartOnly, period,
                                &job->receipt->progress, local);
                        } else {
                            borrowed->send_batch_until(
                                job->batch.frames, backend_deadline, job->batch.gap,
                                job->batch.initial_delay, cancelled, sent, uncertain,
                                job->options.deadline_policy == DeadlinePolicy::kStartOnly, period,
                                &job->receipt->progress, local);
                        }
                        // A normal return means the backend accepted every frame.
                        // A cancel seen only now lost the race, and reporting it
                        // would deny a transmission known to have reached the bus.
                        // Cancellation that arrives while frames remain surfaces
                        // from send_batch_until with the accepted count instead.
                    } catch (const CancelledError &) {
                        outcome = SendOutcome::cancelled;
                        error = std::current_exception();
                    } catch (const can::TimeoutError &) {
                        outcome = SendOutcome::expired;
                        error = std::current_exception();
                    } catch (...) {
                        outcome = SendOutcome::failed;
                        error = std::current_exception();
                    }
                    // Extract diagnostics after leaving the backend catch, and
                    // before publishing the same exception to receipt consumers.
                    // No writer may inspect its payload after finish() wakes a
                    // consumer which can immediately rethrow and release it.
                    std::string diagnostic;
                    if (error) {
                        try {
                            try {
                                std::rethrow_exception(error);
                            } catch (const std::exception &failure) {
                                diagnostic = failure.what();
                            } catch (...) {
                                diagnostic = "non-standard send failure";
                            }
                        } catch (...) {
                            // Diagnostic allocation is best-effort. Do not replace
                            // the actual send outcome or partial-acceptance counts.
                            diagnostic.clear();
                        }
                    }
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        health.tx_frames += sent;
                        for (size_t i = 0; i < sent; ++i) {
                            health.tx_bytes += job->batch.frames[i].dlc;
                        }
                        if (error) {
                            health.last_error = std::move(diagnostic);
                        }
                        if (outcome == SendOutcome::dispatched || sent != 0u) {
                            // A known successful frame ends the prior failure
                            // streak even if a later frame in this batch fails.
                            health.consecutive_send_errors = 0;
                        }
                        if (outcome == SendOutcome::failed ||
                            (outcome == SendOutcome::expired && uncertain)) {
                            // A TimeoutError from inside a driver write is a
                            // backend failure; queue/pacing expiry is not.
                            ++health.consecutive_send_errors;
                        }
                        if (device != nullptr) {
                            if (sent != 0u || outcome == SendOutcome::dispatched) {
                                device->consecutive_send_errors.store(0);
                            }
                            if (uncertain) {
                                ++device->consecutive_send_errors;
                            }
                        }
                        // Receipt and inbox readers do not hold the Session mutex. Close
                        // every affected inbox before publishing even the first failure.
                        std::exception_ptr device_failure;
                        if (device != nullptr && device->options.max_consecutive_send_errors != 0 &&
                            device->consecutive_send_errors.load() >=
                                device->options.max_consecutive_send_errors) {
                            device->faulted.store(true);
                            device_failure = std::make_exception_ptr(
                                can::FaultedError("consecutive device send failures"));
                            close_inboxes_locked(device_failure, device);
                        }
                        std::exception_ptr session_failure;
                        if (options.max_consecutive_send_errors != 0 &&
                            health.consecutive_send_errors >= options.max_consecutive_send_errors) {
                            health.open = false;
                            terminal_failure = true;
                            session_failure = std::make_exception_ptr(
                                can::FaultedError("consecutive Session send failures"));
                            close_inboxes_locked(session_failure);
                        }
                        // The accepted prefix sets the next device write time even
                        // when cancellation or expiry interrupts a longer batch.
                        if (local.enabled && sent != 0u) {
                            device->next_eligible = job->complete_at;
                        }
                        if (outcome == SendOutcome::dispatched && local.enabled &&
                            job->complete_at > Clock::now() && !stopping && health.open &&
                            stopped_endpoints.count(job->options.endpoint) == 0u) {
                            cooling.push_back(job);
                            signal->notify();
                        } else {
                            finish(job, outcome, std::move(error), sent, uncertain);
                        }
                        claimed.reset();
                        if (device_failure) {
                            for (auto it = jobs.begin(); it != jobs.end();) {
                                if ((*it)->owner.get() == device) {
                                    finish(*it, SendOutcome::failed, device_failure);
                                    it = jobs.erase(it);
                                } else {
                                    ++it;
                                }
                            }
                        }
                        if (session_failure) {
                            invalidate_sends_locked(session_failure);
                        } else {
                            cv.notify_all();
                        }
                    }
                }
            } catch (...) {
                RetiredJobs retired;
                std::lock_guard<std::mutex> lock(mutex);
                health.open = false;
                health.last_error = "send worker failed";
                terminal_failure = true;
                invalidate_locked(std::current_exception());
                if (claimed) {
                    finish(claimed, SendOutcome::failed, std::current_exception(), 0, true);
                    claimed.reset();
                }
            }
        }
    };

    namespace {
        struct RegistryEntry {
            std::weak_ptr<Session> session;
            std::condition_variable changed;
            bool initializing = false;
            std::thread::id initializer;
            uint64_t initialization_attempt = 0;
            bool active = false;
            uint64_t generation = 0;
        };
        // Registry entries are intentionally retained for the process lifetime.  Wait
        // edges and Session lifetimes hold node pointers, which stay stable across
        // insertions into std::map but would be invalidated by erasing a node.
        using SessionRegistry = std::map<const void *, RegistryEntry>;
        // A thread can initialize several independent backends recursively, but can
        // wait for at most one other initializer at a time. Guard this wait-for graph
        // with registry_mutex and reject an edge that would close a cycle.
        struct RegistryWaitEdge {
            RegistryEntry *entry;
            std::thread::id initializer;
            uint64_t initialization_attempt;
        };
        struct RegistryState {
            std::mutex mutex;
            SessionRegistry bus_sessions;
            SessionRegistry borrowed_sessions;
            std::map<std::thread::id, RegistryWaitEdge> waits;
        };
        auto registry_state() -> RegistryState & {
            // Static Session owners can be destroyed after function-local statics.
            // Keep the registry reachable until process teardown so every stored
            // RegistryEntry pointer and its mutex remain valid during their release.
            // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
            static auto *const state = new RegistryState;
            return *state;
        }
        auto registry_mutex() -> std::mutex & {
            return registry_state().mutex;
        }
        auto bus_sessions() -> SessionRegistry & {
            return registry_state().bus_sessions;
        }
        auto borrowed_sessions() -> SessionRegistry & {
            return registry_state().borrowed_sessions;
        }
        auto registry_waits() -> std::map<std::thread::id, RegistryWaitEdge> & {
            return registry_state().waits;
        }

        bool wait_would_cycle(std::thread::id waiter, const RegistryEntry &initializing_entry) {
            auto current = initializing_entry.initializer;
            for (size_t steps = 0; steps <= registry_waits().size(); ++steps) {
                if (current == waiter) {
                    return true;
                }
                const auto next = registry_waits().find(current);
                if (next == registry_waits().end()) {
                    return false;
                }
                const auto &edge = next->second;
                // Publication or abandonment satisfies this dependency before the
                // notified waiter necessarily reacquires registry_mutex.  A new
                // attempt, even by the same thread, is a different dependency.
                if (!edge.entry->initializing || edge.entry->initializer != edge.initializer ||
                    edge.entry->initialization_attempt != edge.initialization_attempt) {
                    return false;
                }
                current = edge.initializer;
            }
            // The existing graph should always be acyclic. Refuse to extend it if a
            // stale or corrupted cycle is ever observed rather than waiting forever.
            return true;
        }

        class RegistryWait {
          public:
            RegistryWait(std::thread::id waiter, RegistryEntry *entry, std::thread::id initializer,
                         uint64_t initialization_attempt)
                : waiter_(waiter) {
                const auto inserted = registry_waits()
                                          .emplace(waiter, RegistryWaitEdge{entry, initializer,
                                                                            initialization_attempt})
                                          .second;
                if (!inserted) {
                    throw can::ValidationError(
                        "Session initializer already waits for another backend");
                }
            }
            ~RegistryWait() {
                registry_waits().erase(waiter_);
            }
            RegistryWait(const RegistryWait &) = delete;
            RegistryWait &operator=(const RegistryWait &) = delete;

          private:
            std::thread::id waiter_;
        };

        struct RegistryReservation {
            RegistryEntry *entry = nullptr;
            std::shared_ptr<Session> previous;
        };

        RegistryReservation reserve_session(SessionRegistry &registry, const void *key) {
            // Backend close/destruction is application-controlled code. Re-entering a
            // Session registry from it can wait for the very tombstone whose cleanup
            // is executing on this thread, or form a cross-key cleanup cycle.
            if (session_cleanup_depth() != 0) {
                throw can::ValidationError(
                    "Session registry cannot be entered during Session cleanup");
            }
            std::unique_lock<std::mutex> lock(registry_mutex());
            auto &entry = registry[key];
            for (;;) {
                if (auto previous = entry.session.lock()) {
                    return {&entry, std::move(previous)};
                }
                if (entry.active) {
                    // Final release from a Session callback is cleaned on an external
                    // worker. Waiting here from that same callback/writer would make
                    // cleanup wait for the caller that is waiting for cleanup.
                    if ((current_writer() != nullptr) ||
                        can::CANDispatcher::is_any_receive_thread()) {
                        throw can::ValidationError(
                            "Session backend cleanup is still active on this callback thread");
                    }
                    // Every active-lifetime transition notifies this per-entry CV
                    // while holding registry_mutex.  Consume the event rather than
                    // waiting for a particular sampled value: another caller may
                    // already have published the next active generation before this
                    // waiter reacquires registry_mutex.
                    entry.changed.wait(lock);
                    continue;
                }
                if (!entry.initializing) {
                    entry.initializing = true;
                    entry.initializer = std::this_thread::get_id();
                    ++entry.initialization_attempt;
                    if (entry.initialization_attempt == 0) {
                        ++entry.initialization_attempt;
                    }
                    return {&entry, {}};
                }
                if (entry.initializer == std::this_thread::get_id()) {
                    throw can::ValidationError(
                        "recursive Session initialization for the same backend");
                }
                const auto waiter = std::this_thread::get_id();
                const auto initializer = entry.initializer;
                const auto initialization_attempt = entry.initialization_attempt;
                if (wait_would_cycle(waiter, entry)) {
                    throw can::ValidationError("cyclic Session backend initialization");
                }
                RegistryWait waiting(waiter, &entry, initializer, initialization_attempt);
                // A completed attempt is the event this wait consumes.  If a new
                // attempt overtakes us before mutex reacquisition, leave this scope to
                // remove the old wait-for edge, then bind to the new initializer on
                // the next loop iteration.  Spurious wakes are safe for the same
                // reason.
                entry.changed.wait(lock);
            }
        }

        void publish_session(RegistryReservation &reservation,
                             const std::shared_ptr<Session> &session, RegistryLifetime &lifetime) {
            std::lock_guard<std::mutex> lock(registry_mutex());
            ++reservation.entry->generation;
            if (reservation.entry->generation == 0) {
                ++reservation.entry->generation;
            }
            lifetime.entry = reservation.entry;
            lifetime.generation = reservation.entry->generation;
            reservation.entry->session = session;
            reservation.entry->active = true;
            reservation.entry->initializing = false;
            reservation.entry->initializer = {};
            reservation.entry->changed.notify_all();
        }

        void abandon_session(RegistryReservation &reservation) {
            std::lock_guard<std::mutex> lock(registry_mutex());
            reservation.entry->initializing = false;
            reservation.entry->initializer = {};
            reservation.entry->changed.notify_all();
        }

        void release_registry_lifetime(RegistryEntry *entry, uint64_t generation) noexcept {
            if (entry == nullptr) {
                return;
            }
            const std::lock_guard<std::mutex> lock(registry_mutex());
            if (!entry->active || entry->generation != generation) {
                return;
            }
            entry->session.reset();
            entry->active = false;
            entry->changed.notify_all();
        }

        RegistryLifetime::~RegistryLifetime() {
            release_registry_lifetime(entry, generation);
        }
    } // namespace
    // No detached worker and no allocation on final callback release. The queue
    // owns Impl until close has crossed the subscription and writer barriers.
    class Session::Cleanup {
      public:
        Cleanup() : worker_([this] { run(); }) {}
        ~Cleanup() {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                stopping_ = true;
                cv_.notify_all();
            }
            worker_.join();
        }
        static Cleanup &instance() {
            static Cleanup cleanup;
            return cleanup;
        }
        void enqueue(Impl *impl) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (tail_ != nullptr) {
                tail_->cleanup_next = impl;
            } else {
                head_ = impl;
            }
            tail_ = impl;
            cv_.notify_all();
        }
        void drain() {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [&] { return (head_ == nullptr) && !active_; });
        }

      private:
        void run() {
            for (;;) {
                std::unique_ptr<Impl> impl;
                {
                    std::unique_lock<std::mutex> lock(mutex_);
                    cv_.wait(lock, [&] { return stopping_ || (head_ != nullptr); });
                    if (head_ == nullptr) {
                        return;
                    }
                    impl.reset(head_);
                    head_ = head_->cleanup_next;
                    impl->cleanup_next = nullptr;
                    if (head_ == nullptr) {
                        tail_ = nullptr;
                    }
                    active_ = true;
                }
                {
                    SessionCleanupScope cleanup_scope;
                    try {
                        impl->close();
                    } catch (...) { // NOLINT(bugprone-empty-catch)
                        // Destroy retained ownership after leaving the handler,
                        // with the cleanup marker still active. This preserves
                        // the backend destructor's exception context.
                    }
                    impl.reset();
                }
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    active_ = false;
                    cv_.notify_all();
                }
            }
        }
        std::mutex mutex_;
        std::condition_variable cv_;
        Impl *head_ = nullptr;
        Impl *tail_ = nullptr;
        bool active_ = false;
        bool stopping_ = false;
        std::thread worker_;
    };
    void Session::drain_deferred_cleanup() {
        if ((current_writer() != nullptr) || can::CANDispatcher::is_any_receive_thread()) {
            throw can::ValidationError("session cleanup drain requires an external caller");
        }
        Cleanup::instance().drain();
    }
    Session::Session(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {
        // Construct the cleanup executor while failures can still unwind safely,
        // before this Session starts its writer or can be released by a callback.
        (void)Cleanup::instance();
    }
    void Session::start() {
        auto &p = *impl_;
        p.refresh();
        if (!p.health.open) {
            throw can::ClosedError("session backend is not open");
        }
        p.subscription = p.bus
                             ? p.bus->subscribe([&p](const can::Message &m) { p.receive(m); })
                             : p.borrowed->subscribe([&p](const can::Message &m) { p.receive(m); });
        try {
            p.writer = std::thread([&p] { p.run(); });
        } catch (...) {
            if (p.bus) {
                p.bus->unsubscribe(p.subscription);
            } else {
                p.borrowed->unsubscribe(p.subscription);
            }
            throw;
        }
    }
    std::shared_ptr<Session> Session::create(Factory factory, size_t capacity) {
        if (capacity == 0u) {
            throw can::ValidationError("send capacity must be positive");
        }
        auto p = std::make_unique<Impl>();
        p->bus = std::make_shared<can::ManagedCANBus>(std::move(factory));
        p->owns_bus = true;
        p->tx_capacity = capacity;
        p->options.tx_capacity = capacity;
        p->bus->start();
        auto result = std::shared_ptr<Session>(new Session(std::move(p)));
        result->start();
        return result;
    }
    std::shared_ptr<Session> Session::own(std::unique_ptr<can::CANTransport> transport) {
        // Keep the transport object alive until the session is destroyed, matching
        // the legacy owned-dispatcher constructors. A one-shot transport has no
        // factory with which to recreate its physical connection.
        auto p = std::make_unique<Impl>();
        p->owned_dispatcher = std::make_unique<can::CANDispatcher>(std::move(transport));
        p->borrowed = p->owned_dispatcher.get();
        auto result = std::shared_ptr<Session>(new Session(std::move(p)));
        result->start();
        return result;
    }
    std::shared_ptr<Session> Session::share(std::shared_ptr<can::ManagedCANBus> bus) {
        if (!bus) {
            throw can::ValidationError("session bus must not be null");
        }
        auto reservation = reserve_session(bus_sessions(), bus.get());
        if (reservation.previous) {
            std::lock_guard operation(reservation.previous->impl_->lifecycle);
            std::lock_guard<std::mutex> state(reservation.previous->impl_->mutex);
            if (reservation.previous->impl_->stopping) {
                throw can::ClosedError("physical session is already closed");
            }
            return reservation.previous;
        }
        try {
            auto p = std::make_unique<Impl>();
            p->bus = std::move(bus);
            // Factories and driver startup are application code. Never execute
            // them while holding the process-wide registry mutex.
            p->bus->start();
            auto result = std::shared_ptr<Session>(new Session(std::move(p)));
            result->start();
            publish_session(reservation, result, result->impl_->registry_lifetime);
            return result;
        } catch (...) {
            abandon_session(reservation);
            throw;
        }
    }
    std::shared_ptr<Session> Session::lease(can::CANBusLease lease) {
        auto holder = std::make_shared<can::CANBusLease>(std::move(lease));
        auto bus = holder->shared_bus();
        auto reservation = reserve_session(bus_sessions(), bus.get());
        if (reservation.previous) {
            std::lock_guard operation(reservation.previous->impl_->lifecycle);
            std::lock_guard<std::mutex> state(reservation.previous->impl_->mutex);
            if (reservation.previous->impl_->stopping) {
                throw can::ClosedError("physical session is already closed");
            }
            // A prior share(bus) may have no pool ownership at all. Retain every
            // supplied lease until explicit close or final Session destruction.
            reservation.previous->impl_->leases.push_back(std::move(holder));
            return reservation.previous;
        }
        try {
            auto p = std::make_unique<Impl>();
            p->bus = std::move(bus);
            p->leases.push_back(std::move(holder));
            auto result = std::shared_ptr<Session>(new Session(std::move(p)));
            result->start();
            publish_session(reservation, result, result->impl_->registry_lifetime);
            return result;
        } catch (...) {
            abandon_session(reservation);
            throw;
        }
    }
    std::shared_ptr<Session> Session::borrow(can::CANDispatcher &dispatcher) {
        auto reservation = reserve_session(borrowed_sessions(), &dispatcher);
        if (reservation.previous) {
            std::lock_guard<std::mutex> state(reservation.previous->impl_->mutex);
            if (reservation.previous->impl_->stopping) {
                throw can::ClosedError("borrowed session is already closed");
            }
            return reservation.previous;
        }
        try {
            auto p = std::make_unique<Impl>();
            p->borrowed = &dispatcher;
            auto result = std::shared_ptr<Session>(new Session(std::move(p)));
            result->start();
            publish_session(reservation, result, result->impl_->registry_lifetime);
            return result;
        } catch (...) {
            abandon_session(reservation);
            throw;
        }
    }
    Session::~Session() {
        SessionCleanupScope cleanup_scope;
        if ((current_writer() != nullptr) || can::CANDispatcher::is_any_receive_thread()) {
            Cleanup::instance().enqueue(impl_.release());
            return;
        }
        try {
            impl_->close();
        } catch (...) { // NOLINT(bugprone-empty-catch)
            // The reset below runs after this handler exits, preserving the
            // original exception context of backend destruction.
        }
        // Keep the marker active through member destruction too: a lease or owned
        // backend destructor may retry a virtual close after close() failed.
        impl_.reset();
    }
    std::shared_ptr<RouteInbox> Session::subscribe_routes(const std::vector<RouteKey> &keys,
                                                          size_t capacity) {
        return subscribe_routes_impl(keys, capacity, nullptr);
    }
    std::shared_ptr<RouteInbox> Session::subscribe_routes_impl(const std::vector<RouteKey> &keys,
                                                               size_t capacity,
                                                               const void *device) {
        if (capacity == 0u) {
            throw can::ValidationError("route capacity must be positive");
        }
        auto state = std::make_shared<RouteInbox::State>();
        state->capacity = capacity;
        state->owner = impl_.get();
        state->device = device;
        state->counters = impl_->receive_counters;
        state->signal = impl_->signal;
        if (device != nullptr) {
            state->device_signal = static_cast<const DeviceSession::State *>(device)->device_signal;
        }
        state->health.capacity = capacity;
        auto inbox = std::shared_ptr<RouteInbox>(new RouteInbox(state));
        update_routes(inbox, keys);
        return inbox;
    }
    std::shared_ptr<RouteInbox>
    Session::subscribe_rules_impl(const std::vector<RouteRule> &rules, size_t capacity,
                                  const void *device, bool observation,
                                  std::function<void(const can::Message &)> &&on_receive) {
        if (capacity == 0 || rules.empty()) {
            throw can::ValidationError("masked routes require positive capacity and rules");
        }
        std::set<RouteRule> unique;
        for (const auto &rule : rules) {
            const auto maximum = rule.extended ? can::kExtendedIdMask : can::kStandardIdMask;
            if ((rule.mask & ~maximum) != 0 || (rule.value & ~rule.mask) != 0) {
                throw can::ValidationError("invalid route mask or value");
            }
            for (const auto &other : unique) {
                if (Impl::overlaps(rule, other)) {
                    throw can::ValidationError("overlapping rules within a route group");
                }
            }
            unique.insert(rule);
        }
        auto state = std::make_shared<RouteInbox::State>();
        state->capacity = capacity;
        state->owner = impl_.get();
        state->device = device;
        state->masked = true;
        state->signal = impl_->signal;
        if ((device != nullptr) && !observation) {
            state->device_signal = static_cast<const DeviceSession::State *>(device)->device_signal;
        }
        state->counters =
            observation ? std::make_shared<ReceiveCounters>() : impl_->receive_counters;
        state->health.capacity = capacity;
        if (observation) {
            state->observed_rules = rules;
        }
        auto inbox = std::shared_ptr<RouteInbox>(new RouteInbox(state));
        auto &p = *impl_;
        p.refresh();
        std::lock_guard<std::mutex> lock(p.mutex);
        if (!p.health.open || p.stopping) {
            throw can::ClosedError("session is closed");
        }
        if (p.route_key_of) {
            throw can::ValidationError("masked routes cannot use a global route extractor");
        }
        const auto occupied = p.route_count();
        if (p.options.max_route_keys != 0 &&
            (occupied > p.options.max_route_keys ||
             unique.size() > p.options.max_route_keys - occupied)) {
            ++p.health.route_registration_rejections;
            throw can::QueueFullError("route registry is full");
        }
        if (observation) {
            p.observers.erase(std::remove_if(p.observers.begin(), p.observers.end(),
                                             [](const auto &entry) {
                                                 const auto route = entry.lock();
                                                 if (!route) {
                                                     return true;
                                                 }
                                                 std::lock_guard<std::mutex> lock(route->mutex);
                                                 return route->health.closed;
                                             }),
                              p.observers.end());
            p.observers.push_back(state);
            // Until registration succeeds the caller retains the hook, so
            // rejected captures are destroyed only after releasing its gate.
            state->on_receive = std::move(on_receive);
            state->health.generation = p.health.generation;
            p.routing_started = true;
            return inbox;
        }
        for (const auto &rule : unique) {
            for (const auto &entry : p.routes) {
                const auto &key = entry.first;
                const RouteRule exact{key.id,
                                      key.extended ? can::kExtendedIdMask : can::kStandardIdMask,
                                      key.extended};
                if (Impl::overlaps(rule, exact)) {
                    if (auto existing = entry.second.lock()) {
                        std::lock_guard<std::mutex> route_lock(existing->mutex);
                        if (!existing->health.closed) {
                            throw can::ValidationError(
                                "masked route overlaps an exact registration");
                        }
                    }
                }
            }
            for (const auto &entry : p.patterns) {
                if (Impl::overlaps(rule, entry.first)) {
                    if (auto existing = entry.second.lock()) {
                        std::lock_guard<std::mutex> route_lock(existing->mutex);
                        if (!existing->health.closed) {
                            throw can::ValidationError("masked route already owned");
                        }
                    }
                }
            }
        }
        std::vector<RouteRule> inserted;
        inserted.reserve(unique.size());
        try {
            for (const auto &rule : unique) {
                const auto result = p.patterns.emplace(rule, state);
                if (result.second) {
                    inserted.push_back(rule);
                }
            }
        } catch (...) {
            for (const auto &rule : inserted) {
                p.patterns.erase(rule);
            }
            throw;
        }
        for (const auto &rule : unique) {
            p.patterns.at(rule) = state;
        }
        state->health.generation = p.health.generation;
        p.routing_started = true;
        return inbox;
    }
    void Session::set_route_key_extractor(std::function<RouteKey(const can::Message &)> extractor) {
        auto &p = *impl_;
        std::lock_guard<std::mutex> lock(p.mutex);
        if (p.stopping || !p.health.open) {
            throw can::ClosedError("session is closed");
        }
        if (p.routing_started || p.health.accepted != 0u) {
            throw can::ValidationError("route extractor must be configured before Session use");
        }
        p.route_key_of = std::move(extractor);
    }
    std::shared_ptr<ChangeSignal> Session::notification() const {
        return impl_->signal;
    }
    void Session::update_routes(const std::shared_ptr<RouteInbox> &inbox,
                                const std::vector<RouteKey> &keys) {
        if (!inbox || inbox->state_->owner != impl_.get() || keys.empty() ||
            inbox->state_->masked) {
            throw can::ValidationError("route group must belong to this session and contain keys");
        }
        std::set<RouteKey> unique;
        for (const auto &key : keys) {
            can::validate_arbitration_id(key.id, key.extended);
            if (!unique.insert(key).second) {
                throw can::ValidationError("duplicate key in route group");
            }
        }
        auto &p = *impl_;
        p.refresh();
        std::lock_guard<std::mutex> lock(p.mutex);
        if (p.stopping || !p.health.open) {
            throw can::ClosedError("session is closed");
        }
        std::lock_guard<std::mutex> inbox_lock(inbox->state_->mutex);
        if (inbox->state_->health.closed) {
            throw can::ClosedError("route is closed");
        }
        const auto occupied = p.route_count(inbox->state_.get());
        if (p.options.max_route_keys != 0 &&
            (occupied > p.options.max_route_keys ||
             unique.size() > p.options.max_route_keys - occupied)) {
            ++p.health.route_registration_rejections;
            throw can::QueueFullError("route registry is full");
        }
        for (const auto &key : unique) {
            const RouteRule exact{
                key.id, key.extended ? can::kExtendedIdMask : can::kStandardIdMask, key.extended};
            for (const auto &entry : p.patterns) {
                if (Impl::overlaps(exact, entry.first)) {
                    if (auto route = entry.second.lock()) {
                        std::lock_guard<std::mutex> route_lock(route->mutex);
                        if (!route->health.closed) {
                            throw can::ValidationError("CAN route overlaps a masked registration");
                        }
                    }
                }
            }
        }
        for (const auto &key : unique) {
            auto it = p.routes.find(key);
            if (it == p.routes.end()) {
                continue;
            }
            if (auto current = it->second.lock(); current && current != inbox->state_) {
                std::lock_guard<std::mutex> existing_lock(current->mutex);
                if (!current->health.closed) {
                    throw can::ValidationError("CAN route already registered");
                }
            }
        }
        // Allocate all entries before removing old keys; rollback new nodes on OOM.
        std::vector<RouteKey> inserted;
        inserted.reserve(unique.size()); // rollback bookkeeping must not allocate after insertion
        try {
            for (const auto &key : unique) {
                auto [it, added] = p.routes.emplace(key, inbox->state_);
                if (added) {
                    inserted.push_back(key);
                }
            }
        } catch (...) {
            for (const auto &key : inserted) {
                p.routes.erase(key);
            }
            throw;
        }
        for (const auto &key : unique) {
            p.routes[key] = inbox->state_;
        }
        for (auto it = p.routes.begin(); it != p.routes.end();) {
            if (it->second.lock() == inbox->state_ && (unique.count(it->first) == 0u)) {
                it = p.routes.erase(it);
            } else {
                ++it;
            }
        }
        inbox->state_->health.generation = p.health.generation;
        p.routing_started = true;
    }
    SendReceipt Session::submit(MessageBatch batch, SendOptions options) {
        auto receipt = submit_impl(std::move(batch), std::move(options), false);
        if (!receipt.has_value()) {
            throw can::InternalError("ordinary submission returned no receipt");
        }
        return receipt.value();
    }
    std::optional<SendReceipt> Session::replace_latest_if_pending(MessageBatch batch,
                                                                  SendOptions options) {
        if (options.policy != SendPolicy::latest) {
            throw can::ValidationError("conditional replacement requires latest policy");
        }
        return submit_impl(std::move(batch), std::move(options), true);
    }
    std::optional<SendReceipt> Session::submit_impl(MessageBatch batch, SendOptions &&options,
                                                    bool replace_only,
                                                    std::shared_ptr<void> owner) {
        if (options.policy != SendPolicy::fifo && options.policy != SendPolicy::latest) {
            throw can::ValidationError("invalid send policy");
        }
        if (options.deadline_policy != DeadlinePolicy::kExecution &&
            options.deadline_policy != DeadlinePolicy::kStartOnly &&
            options.deadline_policy != DeadlinePolicy::kDispatchStart) {
            throw can::ValidationError("invalid deadline policy");
        }
        if (batch.frames.empty()) {
            throw can::ValidationError("empty send batch");
        }
        if (batch.gap.count() < 0 || batch.initial_delay.count() < 0) {
            throw can::ValidationError("batch pacing must not be negative");
        }
        for (const auto &m : batch.frames) {
            // TX retains the legacy untagged-on-FD-link compatibility rule.
            (void)can::resolve_tx_flags(can::LinkKind::kCanFd, m);
        }
        if (options.max_pending_age && options.max_pending_age->count() <= 0) {
            throw can::ValidationError("pending age must be positive");
        }
        if (options.pending_age_scope == PendingAgeScope::kDefault) {
            options.pending_age_scope = PendingAgeScope::kSession;
        }
        if (options.pending_age_scope != PendingAgeScope::kSession &&
            options.pending_age_scope != PendingAgeScope::kEndpoint &&
            options.pending_age_scope != PendingAgeScope::kAdmissionDomain) {
            throw can::ValidationError("invalid pending age scope");
        }
        if (options.pending_age_scope == PendingAgeScope::kAdmissionDomain &&
            !options.admission_domain) {
            throw can::ValidationError("domain pending age requires an admission domain");
        }
        if (options.policy == SendPolicy::latest &&
            (options.endpoint.empty() || options.family.empty())) {
            throw can::ValidationError("latest requires explicit endpoint and family");
        }
        auto job = std::make_shared<Impl::Job>();
        job->owner = std::move(owner);
        job->batch = std::move(batch);
        job->receipt = std::make_shared<SendReceipt::State>();
        auto &p = *impl_;
        p.refresh();
        Impl::RetiredJobs retired;
        std::lock_guard<std::mutex> lock(p.mutex);
        if (p.stopping || !p.health.open) {
            throw can::ClosedError("session is closed");
        }
        job->receipt->signal = p.signal;
        if (p.device_mode && !job->owner) {
            throw can::ValidationError("use DeviceSession for managed device submission");
        }
        if (p.options.max_batch_frames != 0 &&
            job->batch.frames.size() > p.options.max_batch_frames) {
            throw can::ValidationError("batch exceeds the configured frame limit");
        }
        if (auto *device = static_cast<DeviceSession::State *>(job->owner.get());
            device != nullptr && device->faulted.load()) {
            throw can::FaultedError("device send policy is faulted");
        }
        if (p.stopped_endpoints.count(options.endpoint) != 0u) {
            throw can::ClosedError("endpoint admission is stopped");
        }
        const auto expected_generation = options.expected_generation;
        if (expected_generation.has_value() && expected_generation.value() != p.health.generation) {
            throw can::ClosedError("submission generation is stale");
        }
        options.cancellation.throw_if_cancelled();
        if (Clock::now() >= options.deadline) {
            throw can::TimeoutError("send deadline expired");
        }
        const auto now = Clock::now();
        const auto max_pending_age = options.max_pending_age;
        const auto oldest =
            max_pending_age
                ? p.oldest_accepted(options.pending_age_scope == PendingAgeScope::kEndpoint
                                        ? &options.endpoint
                                        : nullptr,
                                    options.pending_age_scope == PendingAgeScope::kAdmissionDomain
                                        ? options.admission_domain.get()
                                        : nullptr)
                : Deadline::max();
        if (max_pending_age.has_value() && oldest != Deadline::max() &&
            std::chrono::duration_cast<std::chrono::microseconds>(now - oldest) >=
                max_pending_age.value()) {
            ++p.health.rejected_stale;
            throw can::TimeoutError("pending work exceeded age budget");
        }
        auto previous = p.jobs.end();
        if (options.policy == SendPolicy::latest) {
            previous = std::find_if(p.jobs.begin(), p.jobs.end(), [&](const auto &old) {
                return old->options.policy == SendPolicy::latest &&
                       old->options.endpoint == options.endpoint &&
                       old->options.family == options.family;
            });
        }
        if (replace_only && previous == p.jobs.end()) {
            return std::nullopt;
        }
        const auto domain = options.admission_domain;
        if (domain) {
            const auto limits = domain->limits();
            size_t fifo = 0;
            size_t latest = 0;
            for (const auto &pending : p.jobs) {
                if (pending->options.admission_domain != domain ||
                    pending == (previous == p.jobs.end() ? nullptr : *previous)) {
                    continue;
                }
                if (pending->options.policy == SendPolicy::latest) {
                    ++latest;
                } else {
                    fifo += limits.fifo_unit == CapacityUnit::kFrames ? pending->batch.frames.size()
                                                                      : 1;
                }
            }
            const auto cost =
                limits.fifo_unit == CapacityUnit::kFrames ? job->batch.frames.size() : 1;
            if ((options.policy == SendPolicy::latest && latest >= limits.latest_capacity) ||
                (options.policy == SendPolicy::fifo &&
                 (fifo > limits.fifo_capacity || cost > limits.fifo_capacity - fifo))) {
                ++p.health.rejected_full;
                throw can::QueueFullError("admission domain is full");
            }
        }
        bool full = previous == p.jobs.end() && p.jobs.size() >= p.tx_capacity;
        if (p.options.separate_policy_capacity) {
            const auto units = p.pending_units();
            if (options.policy == SendPolicy::latest) {
                full = previous == p.jobs.end() && units.second >= p.options.latest_capacity;
            } else {
                full = p.fifo_cost(*job) > p.options.fifo_capacity - units.first;
            }
        }
        if (full) {
            ++p.health.rejected_full;
            throw can::QueueFullError("session send queue is full");
        }
        auto &result = job->receipt->result;
        result.generation = p.health.generation;
        result.channel_instance = p.instance;
        result.accepted_at = Clock::now();
        result.total_frames = job->batch.frames.size();
        // Allocate before changing an old receipt: failed admission must not
        // supersede accepted work. deque insertion may invalidate iterators.
        auto old = previous == p.jobs.end() ? nullptr : *previous;
        if (p.options.domain_round_robin) {
            p.register_domain(options.admission_domain);
        }
        auto replacement_error =
            old ? std::make_exception_ptr(CancelledError("pending latest send superseded"))
                : std::exception_ptr{};
        // Keep callback captures in the caller until admission succeeds. A
        // rejected job can own the last operation lease, whose destructor
        // reacquires the device gate held by DeviceSession::submit_impl.
        static_assert(std::is_nothrow_move_assignable_v<SendOptions>);
        p.jobs.push_back(job);
        if (job->owner || p.options.endpoint_fifo) {
            try {
                job->turn = &p.endpoint_turns.try_emplace(options.endpoint).first->second;
            } catch (...) {
                p.jobs.pop_back();
                throw;
            }
            if (!job->owner) {
                ++job->turn->active;
            }
        }
        job->options = std::move(options);
        p.schedule_queue_check(*job, result.accepted_at);
        if (old) {
            p.finish(old, SendOutcome::superseded, std::move(replacement_error));
            p.jobs.erase(std::find(p.jobs.begin(), p.jobs.end(), old));
        }
        ++p.health.accepted;
        p.health.queue_high_water = std::max(p.health.queue_high_water, p.jobs.size());
        p.cv.notify_one();
        return SendReceipt(job->receipt);
    }
    void Session::send(MessageBatch batch, SendOptions options) {
        const auto deadline = options.deadline;
        auto receipt = submit(std::move(batch), std::move(options));
        (void)receipt.wait_until(deadline);
    }
    std::shared_ptr<DeviceSession> Session::attach_device(std::string identity) {
        return attach_device(std::move(identity), DeviceOptions{});
    }
    std::shared_ptr<DeviceSession> Session::attach_device(std::string identity,
                                                          DeviceOptions options) {
        return attach_device(std::move(identity), std::move(options),
                             ChannelResetPolicy::kAllowCoordinatedReset);
    }
    std::shared_ptr<DeviceSession> Session::attach_device(std::string identity,
                                                          DeviceOptions options,
                                                          ChannelResetPolicy reset_policy) {
        if (identity.empty()) {
            throw can::ValidationError("device identity must not be empty");
        }
        if (options.send_period.count() < 0) {
            throw can::ValidationError("negative device send period");
        }
        auto state = std::make_shared<DeviceSession::State>();
        state->session = shared_from_this();
        state->signal = impl_->signal;
        auto &ids = options.standard_tx_ids;
        std::sort(ids.begin(), ids.end());
        ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
        state->options = std::move(options);
        state->reset_policy = reset_policy;
        auto device = std::shared_ptr<DeviceSession>(new DeviceSession(state));
        std::shared_ptr<const AdmissionDomain> replaced_domain;
        impl_->refresh();
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->stopping || !impl_->health.open) {
            throw can::ClosedError("session is closed");
        }
        if (state->options.send_period.count() != 0 && impl_->options.send_period.count() != 0) {
            throw can::ValidationError("device and legacy dispatcher periods cannot be combined");
        }
        if (!impl_->device_mode && (impl_->health.accepted != 0 || impl_->routing_started)) {
            throw can::ValidationError("attach devices before legacy Session use");
        }
        if (const auto found = impl_->devices.find(identity);
            found != impl_->devices.end() && !found->second.expired()) {
            throw can::ValidationError("device identity is still registered");
        }
        impl_->validate_standard_tx_ids(state->options.standard_tx_ids, nullptr);
        if (state->options.share_admission_domain) {
            auto &domain = state->options.admission_domain;
            if (!domain) {
                throw can::ValidationError("shared admission requires explicit limits");
            }
            for (const auto &entry : impl_->devices) {
                const auto peer = entry.second.lock();
                if (!peer || !peer->options.share_admission_domain) {
                    continue;
                }
                const auto &shared = peer->options.admission_domain;
                const auto current = shared->limits();
                const auto desired = domain->limits();
                if (current.fifo_capacity != desired.fifo_capacity ||
                    current.latest_capacity != desired.latest_capacity ||
                    current.fifo_unit != desired.fifo_unit) {
                    throw can::ValidationError("shared admission limits differ on this channel");
                }
                // An aliasing owner can release another device on this session.
                replaced_domain = std::move(domain);
                domain = shared;
                break;
            }
        }
        state->generation = impl_->health.generation;
        state->channel_instance = impl_->instance;
        state->endpoint = "device/" + std::to_string(++impl_->next_device);
        impl_->devices[std::move(identity)] = state;
        state->closed.store(false);
        impl_->device_mode = true;
        return device;
    }

    DeviceSession::DeviceSession(std::shared_ptr<State> state) : state_(std::move(state)) {}
    DeviceSession::~DeviceSession() {
        try {
            close_until(Deadline::max());
        } catch (...) {
            // A claimed Job retains State until backend I/O has left the writer.
            std::lock_guard<std::mutex> gate(state_->gate);
            state_->closing = true;
        }
    }
    std::optional<SendReceipt> DeviceSession::submit_impl(MessageBatch batch, SendOptions options,
                                                          bool replace_only, bool owned) {
        // A fixed device domain or an admission error may release the supplied
        // domain without creating a terminal job.
        const auto requested_domain = options.admission_domain;
        Session::Impl::RetiredJobs retired;
        std::lock_guard<std::mutex> lock(state_->gate);
        if ((!owned && state_->closing) || state_->closed) {
            throw can::ClosedError("device admission is closed");
        }
        options.endpoint = state_->endpoint;
        options.expected_generation = state_->generation;
        if (options.pending_age_scope == PendingAgeScope::kDefault) {
            options.pending_age_scope = PendingAgeScope::kEndpoint;
        }
        if (state_->options.admission_domain) {
            options.admission_domain = state_->options.admission_domain;
        }
        return state_->session->submit_impl(std::move(batch), std::move(options), replace_only,
                                            state_);
    }
    SendReceipt DeviceSession::submit(MessageBatch batch, SendOptions options) {
        auto receipt = submit_impl(std::move(batch), std::move(options), false);
        if (!receipt.has_value()) {
            throw can::InternalError("device submission returned no receipt");
        }
        return receipt.value();
    }
    std::optional<SendReceipt> DeviceSession::replace_latest_if_pending(MessageBatch batch,
                                                                        SendOptions options) {
        if (options.policy != SendPolicy::latest) {
            throw can::ValidationError("conditional replacement requires latest policy");
        }
        return submit_impl(std::move(batch), std::move(options), true);
    }
    size_t DeviceSession::cancel_pending(const std::vector<SendReceipt> &receipts) {
        std::set<const SendReceipt::State *> selected;
        for (const auto &receipt : receipts) {
            if (receipt.state_) {
                selected.insert(receipt.state_.get());
            }
        }
        if (selected.empty()) {
            return 0;
        }
        const auto error = std::make_exception_ptr(CancelledError("pending device send cancelled"));
        Session::Impl::RetiredJobs retired;
        std::lock_guard<std::mutex> gate(state_->gate);
        if (!state_->session) {
            return 0;
        }
        auto &p = *state_->session->impl_;
        std::lock_guard<std::mutex> lock(p.mutex);
        // The writer removes a job under this same mutex before publishing its claim.
        size_t count = 0;
        const auto first = std::remove_if(p.jobs.begin(), p.jobs.end(), [&](const auto &job) {
            if (job->owner.get() != state_.get() || selected.count(job->receipt.get()) == 0) {
                return false;
            }
            p.finish(job, SendOutcome::cancelled, error);
            ++count;
            return true;
        });
        if (count != 0) {
            p.jobs.erase(first, p.jobs.end());
            p.cv.notify_all();
        }
        return count;
    }
    std::shared_ptr<RouteInbox> DeviceSession::subscribe_routes(const std::vector<RouteKey> &keys,
                                                                size_t capacity) {
        Session::Impl::RetiredJobs retired;
        State::Inboxes retired_inboxes;
        std::lock_guard<std::mutex> lock(state_->gate);
        if (state_->closing || state_->closed) {
            throw can::ClosedError("device admission is closed");
        }
        if (state_->faulted.load()) {
            throw can::FaultedError("device send policy is faulted");
        }
        auto inbox = state_->session->subscribe_routes_impl(keys, capacity, state_.get());
        state_->remember_inbox(inbox, retired_inboxes);
        return inbox;
    }
    std::shared_ptr<RouteInbox> DeviceSession::subscribe_rules(const std::vector<RouteRule> &rules,
                                                               size_t capacity) {
        Session::Impl::RetiredJobs retired;
        State::Inboxes retired_inboxes;
        std::lock_guard<std::mutex> gate(state_->gate);
        if (state_->closed || state_->closing) {
            throw can::ClosedError("device admission is closed");
        }
        if (state_->faulted.load()) {
            throw can::FaultedError("device send policy is faulted");
        }
        auto inbox = state_->session->subscribe_rules_impl(rules, capacity, state_.get());
        state_->remember_inbox(inbox, retired_inboxes);
        return inbox;
    }
    std::shared_ptr<Session> DeviceSession::channel_session() const {
        std::lock_guard<std::mutex> gate(state_->gate);
        if (state_->closed || !state_->session) {
            throw can::ClosedError("device is closed");
        }
        return state_->session;
    }

    const std::string &DeviceSession::endpoint_name() const noexcept {
        return state_->endpoint;
    }

    bool DeviceSession::owns_primary_inbox(const RouteInbox &inbox) const {
        std::lock_guard<std::mutex> gate(state_->gate);
        const auto &route = *inbox.state_;
        std::lock_guard<std::mutex> lock(route.mutex);
        return !state_->closing && !state_->closed && !route.health.closed &&
               route.device == state_.get() && route.observed_rules.empty();
    }
    std::shared_ptr<RouteInbox> DeviceSession::observe_rules(const std::vector<RouteRule> &rules,
                                                             size_t capacity) {
        return observe_rules(rules, capacity, {});
    }
    std::shared_ptr<RouteInbox>
    DeviceSession::observe_rules(const std::vector<RouteRule> &rules, size_t capacity,
                                 std::function<void(const can::Message &)> on_receive) {
        Session::Impl::RetiredJobs retired;
        State::Inboxes retired_inboxes;
        std::shared_ptr<RouteInbox> inbox;
        std::lock_guard<std::mutex> gate(state_->gate);
        if (state_->closed || state_->closing) {
            throw can::ClosedError("device admission is closed");
        }
        if (state_->faulted.load()) {
            throw can::FaultedError("device send policy is faulted");
        }
        inbox = state_->session->subscribe_rules_impl(rules, capacity, state_.get(), true,
                                                      std::move(on_receive));
        state_->remember_inbox(inbox, retired_inboxes);
        return inbox;
    }
    void DeviceSession::require_channel(std::vector<uint32_t> ids, ChannelResetPolicy policy) {
        std::lock_guard<std::mutex> gate(state_->gate);
        if (state_->closing || state_->closed || !state_->session) {
            throw can::ClosedError("device is closed");
        }
        auto &session = *state_->session->impl_;
        std::lock_guard<std::mutex> lock(session.mutex);
        if (!session.health.open || session.stopping ||
            session.health.generation != state_->generation) {
            throw can::ClosedError("device generation is stale");
        }
        session.validate_standard_tx_ids(ids, state_.get());
        const auto &current = state_->options.standard_tx_ids;
        ids.insert(ids.end(), current.begin(), current.end());
        std::sort(ids.begin(), ids.end());
        ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
        state_->options.standard_tx_ids = std::move(ids);
        if (policy == ChannelResetPolicy::kRequireDetach) {
            state_->reset_policy = policy;
        }
    }

    void DeviceSession::check_recovery_allowed() const {
        std::lock_guard<std::mutex> gate(state_->gate);
        if (state_->closed || !state_->session) {
            throw can::ClosedError("device is closed");
        }
        state_->session->check_recovery_allowed();
    }

    void DeviceSession::close_until(Deadline deadline) {
        if (current_writer() != nullptr || can::CANDispatcher::is_any_receive_thread()) {
            throw can::ValidationError("device close requires an external caller");
        }
        {
            std::lock_guard<std::mutex> gate(state_->gate);
            if (state_->operations.count(std::this_thread::get_id()) != 0) {
                throw can::ValidationError("cannot close from an owned device operation");
            }
        }
        std::unique_lock<std::mutex> closer(state_->closer);
        const auto available = [&] { return !state_->close_active; };
        if (deadline == Deadline::max()) {
            state_->close_changed.wait(closer, available);
        } else if (!state_->close_changed.wait_until(closer, deadline, available)) {
            throw can::TimeoutError("another device close is still running");
        }
        state_->close_active = true;
        closer.unlock();
        State::Inboxes retired_inboxes;
        std::shared_ptr<const AdmissionDomain> domain;
        struct ReleaseClose {
            State *state;
            ~ReleaseClose() {
                std::lock_guard<std::mutex> lock(state->closer);
                state->close_active = false;
                state->close_changed.notify_all();
            }
        } release{state_.get()};
        std::shared_ptr<Session> session;
        {
            std::unique_lock<std::mutex> gate(state_->gate);
            if (state_->closed) {
                return;
            }
            state_->closing = true;
            state_->signal->notify();
            const auto finished = [&] { return state_->operations.empty(); };
            if (deadline == Deadline::max()) {
                state_->work_changed.wait(gate, finished);
            } else if (!state_->work_changed.wait_until(gate, deadline, finished)) {
                throw can::TimeoutError("owned device operations did not finish");
            }
            session = state_->session;
        }
        // No device gate is held across driver drain or route destruction.
        session->stop_endpoint(state_->endpoint, deadline);
        {
            std::lock_guard<std::mutex> gate(state_->gate);
            retired_inboxes.swap(state_->inboxes);
        }
        for (const auto &inbox : retired_inboxes) {
            inbox->close();
        }
        if (state_->channel_release) {
            state_->channel_release();
        }
        // Retire only a fully drained device. Failed closes keep their registration
        // and scheduling state for retry. Drop the domain reference outside both locks.
        std::lock_guard<std::mutex> gate(state_->gate);
        {
            auto &p = *session->impl_;
            std::lock_guard<std::mutex> lock(p.mutex);
            p.stopped_endpoints.erase(state_->endpoint);
            p.endpoint_turns.erase(state_->endpoint);
            domain = std::move(state_->options.admission_domain);
            for (auto it = p.devices.begin(); it != p.devices.end();) {
                if (auto peer = it->second.lock(); !peer || peer == state_) {
                    it = p.devices.erase(it);
                } else {
                    ++it;
                }
            }
            if (domain && p.options.domain_round_robin && !p.domain_in_use(domain.get())) {
                p.last_domain.erase(domain.get());
            }
            state_->closed = true;
        }
        state_->session.reset();
        state_->channel_release = {};
    }
    void DeviceSession::set_channel_release(std::function<void()> release) {
        std::lock_guard<std::mutex> gate(state_->gate);
        state_->channel_release = std::move(release);
    }
    bool DeviceSession::closed() const {
        std::lock_guard<std::mutex> lock(state_->gate);
        return state_->closed;
    }
    uint64_t DeviceSession::generation() const {
        return state_->generation;
    }
    DeviceHealth DeviceSession::health() const {
        std::lock_guard<std::mutex> gate(state_->gate);
        std::unique_lock<std::mutex> native;
        if (state_->session) {
            native = std::unique_lock<std::mutex>(state_->session->impl_->mutex);
        }
        DeviceHealth result;
        result.closed = state_->closed.load();
        result.accepting = !state_->closing && !result.closed;
        result.generation = state_->generation;
        result.channel_instance = state_->channel_instance;
        result.faulted = state_->faulted.load();
        result.accepting = result.accepting && !result.faulted;
        if (state_->session && (!state_->session->impl_->health.open ||
                                state_->session->impl_->health.generation != state_->generation)) {
            result.accepting = false;
        }
        result.consecutive_send_errors = state_->consecutive_send_errors.load();
        if (state_->session) {
            const auto &p = *state_->session->impl_;
            for (const auto &job : p.jobs) {
                if (job->owner.get() == state_.get()) {
                    if (job->options.policy == SendPolicy::fifo) {
                        result.pending_fifo += job->batch.frames.size();
                    } else {
                        ++result.pending_latest;
                    }
                }
            }
            const auto account = [&](const auto &job) {
                if (job && job->owner.get() == state_.get()) {
                    ++result.in_flight;
                    result.in_flight_frames += job->batch.frames.size();
                }
            };
            account(p.claimed);
            for (const auto &job : p.cooling) {
                account(job);
            }
            const auto oldest = p.oldest_accepted(&state_->endpoint);
            if (oldest != Deadline::max()) {
                result.oldest_pending = oldest;
            }
        }
        for (const auto &entry : state_->operations) {
            result.owned_operations += entry.second;
        }
        return result;
    }
    uint64_t DeviceSession::completion_revision() const noexcept {
        return state_->completion_revision.load(std::memory_order_acquire);
    }
    std::shared_ptr<ChangeSignal> DeviceSession::notification() const {
        return state_->signal;
    }
    void DeviceSession::set_device_notification(std::shared_ptr<ChangeSignal> signal) {
        std::lock_guard<std::mutex> gate(state_->gate);
        if (state_->closed || state_->closing) {
            throw can::ClosedError("device admission is closed");
        }
        if (!signal || signal == state_->signal || state_->device_signal ||
            !state_->inboxes.empty()) {
            throw can::ValidationError("bind a distinct device signal once before subscribing");
        }
        // The gate serializes subscription; the Session mutex serializes finish().
        std::lock_guard<std::mutex> lock(state_->session->impl_->mutex);
        state_->device_signal = std::move(signal);
    }
    std::shared_ptr<ChangeSignal> DeviceSession::device_notification() const {
        std::lock_guard<std::mutex> gate(state_->gate);
        return state_->device_signal ? state_->device_signal : state_->signal;
    }
    DeviceOperation DeviceSession::begin_operation() {
        Session::Impl::RetiredJobs retired;
        auto operation = std::make_unique<DeviceOperation::State>();
        operation->device = shared_from_this();
        operation->thread = std::this_thread::get_id();
        std::lock_guard<std::mutex> gate(state_->gate);
        if (state_->closing || state_->closed) {
            throw can::ClosedError("device admission is closed");
        }
        if (state_->faulted.load()) {
            throw can::FaultedError("device send policy is faulted");
        }
        const auto channel = state_->session->health();
        if (!channel.open || channel.generation != state_->generation) {
            throw can::ClosedError("device generation is stale");
        }
        ++state_->operations[operation->thread];
        operation->active = true;
        return DeviceOperation(std::move(operation));
    }
    DeviceOperation::DeviceOperation() = default;
    DeviceOperation::DeviceOperation(std::unique_ptr<State> state) : state_(std::move(state)) {}
    DeviceOperation::~DeviceOperation() = default;
    DeviceOperation::DeviceOperation(DeviceOperation &&) noexcept = default;
    DeviceOperation &DeviceOperation::operator=(DeviceOperation &&) noexcept = default;
    SendReceipt DeviceOperation::submit(MessageBatch batch, SendOptions options) {
        if (!state_ || state_->thread != std::this_thread::get_id()) {
            throw can::ValidationError("device operation is empty or belongs to another thread");
        }
        auto receipt =
            state_->device->submit_impl(std::move(batch), std::move(options), false, true);
        if (!receipt.has_value()) {
            throw can::InternalError("owned submission returned no receipt");
        }
        return receipt.value();
    }

    void Session::cancel_endpoint(const std::string &endpoint) {
        auto &p = *impl_;
        Impl::RetiredJobs retired;
        std::lock_guard<std::mutex> lock(p.mutex);
        for (auto it = p.jobs.begin(); it != p.jobs.end();) {
            if ((*it)->options.endpoint == endpoint) {
                (*it)->abort.cancel();
                p.finish(*it, SendOutcome::cancelled,
                         std::make_exception_ptr(CancelledError("endpoint cancelled")));
                it = p.jobs.erase(it);
            } else {
                ++it;
            }
        }
        if (p.claimed && p.claimed->options.endpoint == endpoint) {
            p.claimed->abort.cancel();
        }
        for (const auto &job : p.cooling) {
            if (job->options.endpoint == endpoint) {
                job->abort.cancel();
            }
        }
        p.cv.notify_all();
    }
    void Session::configure(SessionOptions options) {
        if (options.tx_capacity == 0 || options.fifo_capacity == 0 ||
            options.latest_capacity == 0 || options.aging_quantum.count() <= 0 ||
            options.send_period.count() < 0 ||
            (options.fifo_unit != CapacityUnit::kBatches &&
             options.fifo_unit != CapacityUnit::kFrames)) {
            throw can::ValidationError("invalid Session scheduling options");
        }
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->stopping || impl_->health.accepted != 0 || impl_->device_mode) {
            throw can::ValidationError(
                "configure requires a session with no accepted sends or devices");
        }
        impl_->options = options;
        impl_->tx_capacity = options.tx_capacity;
    }
    SessionOptions Session::options() const {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        return impl_->options;
    }
    size_t Session::stop_endpoint(const std::string &endpoint, Deadline deadline) {
        if (current_writer() != nullptr || can::CANDispatcher::is_any_receive_thread()) {
            throw can::ValidationError("endpoint drain requires an external caller");
        }
        auto &p = *impl_;
        Impl::RetiredJobs retired;
        std::unique_lock<std::mutex> lock(p.mutex);
        p.stopped_endpoints.insert(endpoint);
        size_t count = 0;
        for (auto it = p.jobs.begin(); it != p.jobs.end();) {
            if ((*it)->options.endpoint == endpoint) {
                p.finish(*it, SendOutcome::cancelled,
                         std::make_exception_ptr(can::ClosedError("endpoint stopped")));
                it = p.jobs.erase(it);
                ++count;
            } else {
                ++it;
            }
        }
        p.cv.notify_all();
        for (const auto &job : p.cooling) {
            if (job->options.endpoint == endpoint) {
                job->abort.cancel();
            }
        }
        p.complete_cooling();
        const auto drained = [&] {
            return (!p.claimed || p.claimed->options.endpoint != endpoint) &&
                   std::none_of(p.cooling.begin(), p.cooling.end(),
                                [&](const auto &job) { return job->options.endpoint == endpoint; });
        };
        if (deadline == Deadline::max()) {
            p.cv.wait(lock, drained);
        } else if (!p.cv.wait_until(lock, deadline, drained)) {
            throw can::TimeoutError("endpoint claimed send did not drain");
        }
        return count;
    }
    void Session::resume_endpoint(const std::string &endpoint) {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->stopping || !impl_->health.open) {
            throw can::ClosedError("session closed");
        }
        if ((impl_->claimed && impl_->claimed->options.endpoint == endpoint) ||
            std::any_of(impl_->cooling.begin(), impl_->cooling.end(),
                        [&](const auto &job) { return job->options.endpoint == endpoint; })) {
            throw can::ValidationError("endpoint still has a claimed send");
        }
        impl_->stopped_endpoints.erase(endpoint);
    }
    SessionHealth Session::health() const {
        impl_->refresh();
        std::lock_guard<std::mutex> lock(impl_->mutex);
        auto h = impl_->health;
        h.channel_instance = impl_->instance;
        h.route_count = impl_->route_count();
        h.pending_rx = impl_->receive_counters->pending.load();
        h.max_pending_rx = impl_->receive_counters->high_water.load();
        h.dropped_rx_on_close = impl_->receive_counters->dropped.load();
        h.pending_tx = impl_->jobs.size() + impl_->cooling.size() + (impl_->claimed ? 1 : 0);
        const auto units = impl_->pending_units();
        h.pending_fifo = units.first;
        h.pending_latest = units.second;
        h.in_flight = bool(impl_->claimed) || !impl_->cooling.empty();
        h.in_flight_frames = impl_->claimed ? impl_->claimed->batch.frames.size() : 0;
        for (const auto &job : impl_->cooling) {
            h.in_flight_frames += job->batch.frames.size();
        }
        const auto oldest = impl_->oldest_accepted();
        if (oldest != Deadline::max()) {
            h.oldest_pending_age =
                std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - oldest);
        }
        return h;
    }
    can::TransportHealth Session::transport_health() const {
        auto h = impl_->bus ? impl_->bus->get_health() : impl_->borrowed->get_health();
        const auto session = health();
        if (!session.open && h.connected()) {
            h.state = can::TransportState::kClosed;
        }
        h.pending_tx += session.pending_tx;
        return h;
    }
    void Session::close() {
        SessionCleanupScope cleanup_scope;
        impl_->close();
    }
    void Session::Impl::close() {
        auto &p = *this;
        RetiredJobs retired;
        if ((current_writer() != nullptr) || can::CANDispatcher::is_any_receive_thread()) {
            throw can::ValidationError("session lifecycle requires an external caller");
        }
        std::lock_guard lifecycle_lock(p.lifecycle);
        {
            std::lock_guard<std::mutex> lock(p.mutex);
            p.stopping = true;
            p.health.open = false;
            p.invalidate_locked(std::make_exception_ptr(can::ClosedError("session closed")));
        }
        if (p.subscription != 0u) {
            if (p.bus) {
                p.bus->unsubscribe(p.subscription);
            } else {
                p.borrowed->unsubscribe(p.subscription);
            }
            p.subscription = 0;
        }
        if (p.writer.joinable()) {
            p.writer.join();
        }
        if (p.owns_bus) {
            p.bus->stop(); // explicit failure remains retryable
        }
        if (p.owned_dispatcher) {
            p.owned_dispatcher->stop();
        }
        std::exception_ptr release_error;
        for (auto &lease : p.leases) {
            try {
                lease->close();
            } catch (...) {
                if (!release_error) {
                    release_error = std::current_exception();
                }
            }
        }
        if (release_error) {
            std::rethrow_exception(release_error); // failed lease remains retryable
        }
        p.leases.clear();
    }
    void Session::check_recovery_allowed() const {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->check_recovery_allowed();
    }

    uint64_t Session::recover(uint64_t observed_generation) {
        return recover_until(observed_generation, Deadline::max());
    }

    uint64_t Session::recover_until(uint64_t observed_generation, Deadline deadline) {
        auto &p = *impl_;
        Impl::RetiredJobs retired;
        if ((current_writer() != nullptr) || can::CANDispatcher::is_any_receive_thread()) {
            throw can::ValidationError("session lifecycle requires an external caller");
        }
        if (!p.bus) {
            throw can::ValidationError(
                "physical recovery requires a transport factory or managed bus");
        }
        std::unique_lock lifecycle(p.lifecycle, std::defer_lock);
        if (deadline == Deadline::max()) {
            lifecycle.lock();
        } else if (!lifecycle.try_lock_until(deadline)) {
            throw can::TimeoutError("session recovery timed out waiting for lifecycle admission");
        }
        {
            std::unique_lock<std::mutex> lock(p.mutex);
            if (Clock::now() >= deadline) {
                throw can::TimeoutError("session recovery deadline expired before admission");
            }
            if (p.stopping) {
                throw can::ClosedError("closed session cannot recover");
            }
            if (p.terminal_failure) {
                throw can::FaultedError("Session internal failure; close and recreate the session");
            }
            p.check_recovery_allowed();
            if (p.health.generation != observed_generation && p.health.open) {
                return p.health.generation;
            }
            const bool was_open = p.health.open;
            const auto invalidated = std::make_exception_ptr(
                can::ClosedError("physical recover invalidated generation"));
            p.recovering = true;
            p.health.open = false;
            p.invalidate_sends_locked(invalidated);
            const auto drained = [&] { return !p.claimed; };
            if (deadline == Deadline::max()) {
                p.cv.wait(lock, drained);
            } else if (!p.cv.wait_until(lock, deadline, drained) || Clock::now() >= deadline) {
                // No reset ran. Keep routes and generation usable; cancelled
                // receipts stay settled and can never be replayed.
                p.recovering = false;
                p.health.open = was_open && !p.terminal_failure;
                throw can::TimeoutError("session recovery timed out draining the claimed send");
            }
            if (p.terminal_failure) {
                p.recovering = false;
                throw can::FaultedError(
                    "Session internal failure during recovery; close and recreate the session");
            }
            p.close_inboxes_locked(invalidated);
        }
        try {
            p.bus->recover();
            const auto health = p.bus->get_health();
            std::lock_guard<std::mutex> lock(p.mutex);
            p.health.generation = health.generation;
            p.health.open = health.connected();
            p.recovering = false;
            ++p.health.recoveries;
            return p.health.generation;
        } catch (...) {
            std::lock_guard<std::mutex> lock(p.mutex);
            p.recovering = false;
            p.health.open = false;
            throw;
        }
    }
} // namespace linkerbot::transport

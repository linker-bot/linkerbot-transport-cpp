// No Python callbacks or objects on this thread. DeviceSession remains the sole
// path to the physical writer, including its shared FIFO and admission limits.
#pragma once

#include <linkerbot/transport/runtime.hpp>
#include <linkerbot/transport/stream_profile.hpp>

#include <utility>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <vector>

namespace linkerbot::transport::axis {
    namespace tr = linkerbot::transport;
    using namespace std::chrono_literals;
    using Time = tr::Deadline;
    using Duration = tr::Clock::duration;
    using Ticket = tr::SendReceipt;
    using Frame = can::Message;
    // Public enumerators match the established bindings.
    // NOLINTNEXTLINE(readability-identifier-naming)
    enum class Poll { regular, sample, credited, held, watchdog };
    using Request = std::tuple<int, double, double, Frame, Poll, bool>;
    using Values = std::vector<std::vector<double>>;
    using Input = std::vector<std::pair<int, Frame>>;
    using Event = std::tuple<uint64_t, size_t, int, std::optional<Ticket>, std::string>;

    struct MotionBlocked : std::runtime_error {
        using std::runtime_error::runtime_error;
    };

    // One arm owns seven consecutive CAN ids. The low three bits therefore
    // uniquely identify all its axes, including those on a left arm.
    using FaultEpochs = std::array<uint64_t, 8>;
    // Only streams that require a stable drive mode pin these stamps. The
    // low byte is the current mode; higher bits count changes (including ABA).
    using ModeSnapshot = std::shared_ptr<const std::array<uint64_t, 8>>;
    struct Interlock {
        // Only the RX pre-publication and TX pre-claim hooks touch these
        // counters, both under the same Session lock. Neither takes Arm locks.
        FaultEpochs received{};
        std::array<std::atomic<uint64_t>, 8> modes{};
        unsigned faulted = 0;
        std::condition_variable wake;
    };
    // Value-only wire policy; the receive observer can outlive the scheduler.
    // Neither decode nor the hold selector may call application code or block.
    struct Feedback {
        int id;
        std::optional<bool> fault;
        bool position;
        std::optional<uint8_t> mode{};
    };
    struct Protocol {
        uint32_t mask;
        bool extended;
        bool credits;
        Feedback (*decode)(const Frame &) noexcept;
        bool (*holds)(int) noexcept;
        size_t position_bytes;
    };
    inline Duration period(double seconds) {
        if (!std::isfinite(seconds) || seconds < 1e-9 || seconds > 1e8) {
            throw can::ValidationError("Invalid arm cycle interval");
        }
        return std::chrono::round<Duration>(std::chrono::duration<double>(seconds));
    }
    inline Time stamp(double value) {
        return Time(std::chrono::round<Duration>(std::chrono::duration<double>(value)));
    }
    inline bool busy(const std::optional<Ticket> &receipt) {
        return receipt && !receipt->completed();
    }
    inline Time sent_at(const std::optional<Ticket> &receipt) {
        if (!receipt || !receipt->completed()) {
            return {};
        }
        auto result = receipt->result();
        if (result.outcome != tr::SendOutcome::dispatched) {
            return {};
        }
        if (!result.completed_at) {
            throw std::bad_optional_access();
        }
        return *result.completed_at;
    }
    struct Task {
        int id;
        Duration interval;
        Time due;
        can::Message frame;
        Poll kind;
        bool grid;
        std::optional<Ticket> pending;
        bool counted_query = false, unaccounted = false;
        Time waiting_since{};
        Time submitted_from{};
        Time retry_after{};
        [[nodiscard]] Time ready_at() const {
            return std::max(due, retry_after);
        }
    };
    struct Axis {
        std::optional<Ticket> target, heartbeat;
        std::optional<uint64_t> stream_key;
        // FIFO admits more than one direct batch. Keep all unclaimed tickets,
        // not just the latest target used by the feedback/watchdog policy.
        std::vector<Ticket> direct;
        std::optional<can::Message> hold;
        // A prior enable's ticket can still be in flight, but its reference
        // must not displace a new measurement.
        std::vector<std::pair<Ticket, std::optional<Frame>>> wrist_pending;
        uint64_t last_wrist_claim = 0;
        Time last_wrist_send{};
        Time feedback{}, replaced{};
        bool pending_enable = false, enabled = false, allowed_while_paused = false;
        bool seed_on_enable = false;
        bool owned = false, slotted = false, credited = false, inhibited = false;
        bool blocked = false;
        std::optional<uint64_t> brake_epoch;
        bool brake_pending = false;
        size_t replies_owed = 0;
        // Fixed-size counters, sampled on demand outside the polling loop.
        uint64_t missed = 0, busy_ticks = 0, late = 0, no_credit = 0, too_close = 0;
        uint64_t enqueue_failed = 0, expired = 0;
        uint64_t deferred = 0, reply_yields = 0;
        Duration max_wake{}, max_submit{}, max_queue{}, max_write{}, max_rx_gap{};
        Time last_reply{};
    };
    struct Command {
        int id;
        can::Message frame;
        Time due{};
    };
    using Point = std::vector<Command>;
    inline Point prepare(const Input &input) {
        Point result;
        std::set<int> seen;
        for (const auto &[id, frame] : input) {
            if (!seen.insert(id).second) {
                throw can::ValidationError("Duplicate axis in arm point");
            }
            result.push_back({id, frame});
        }
        if (result.empty()) {
            throw can::ValidationError("Empty arm point");
        }
        return result;
    }
    struct Position {
        uint64_t key;
        Point point;
        Time expiry;
        size_t cursor = 0;
        std::vector<Ticket> children;
    };
    // Native-only producer. It must not block, reenter the cycle, or
    // reference a binding object. Only one encoded waypoint is retained.
    using Waypoint = std::pair<Input, std::vector<double>>;
    using PointSource = std::function<Waypoint(size_t)>;
    // Optional timing policy for native paths. Exact paths cannot be
    // resampled and must stop if the additional wait exceeds their budget.
    struct StreamPolicy {
        ModeSnapshot modes;
        Duration max_extra_wait = Duration::max();
        std::function<Input(const std::vector<double> &, const std::vector<double> &)> reencode;
        // Native, nonblocking and self-contained: a queued ticket can outlive
        // both the stream and its owner. Called under the Session lock.
        std::function<bool()> stopped;
    };
    struct Stream {
        uint64_t key;
        std::vector<Point> points;
        Duration interval;
        Time due;
        StreamProfile profile;
        bool slotted;
        size_t index = 0;
        std::vector<Ticket> children;
        size_t offset = 0;
        bool final = true;
        PointSource source;
        size_t total = 0;
        StreamPolicy policy;
    };
    class AxisCycle {
        std::shared_ptr<tr::DeviceSession> session_;
        const std::shared_ptr<tr::ChangeSignal> kEventsReady =
            session_ ? session_->device_notification() : nullptr;
        std::shared_ptr<tr::RouteInbox> observer_;
        const Protocol kProtocol;
        bool faulted_ = false;
        std::mutex mutex_, stop_mutex_;
        const std::shared_ptr<Interlock> kInterlock = std::make_shared<Interlock>();
        FaultEpochs observed_{};
        std::map<uint64_t, std::vector<Task>> tasks_;
        std::map<int, Axis> axes_;
        std::map<int, int64_t> ranks_;
        Duration interval_{};
        Time epoch_{}, last_submit_{}, next_probe_{};
        bool separate_ = false, stopped_ = false, paused_ = false, direct_ = false;
        std::set<int> held_;
        std::optional<std::chrono::microseconds> age_;
        std::optional<Position> active_, waiting_;
        std::optional<Stream> stream_;
        // Leave room for both active and waiting terminal events even if
        // the consumer stalls. Never discard an already published ticket.
        static constexpr size_t kEventLimit = 512;
        std::vector<Event> events_;
        double rest_ = 0;
        std::thread worker_;

        // Integer arithmetic keeps a query and its replacement exactly aligned
        // across arbitrarily many rounds, even for 400 Hz / 7 axes.
        [[nodiscard]] int64_t count() const {
            return static_cast<int64_t>(ranks_.size());
        }
        [[nodiscard]] Time slot(int64_t index) const {
            return epoch_ + interval_ * (index / count()) +
                   interval_ * (2 * (index % count()) + static_cast<int64_t>(separate_)) /
                       (2 * count());
        }
        [[nodiscard]] bool use_grid() const {
            return !ranks_.empty() && interval_ <= 10ms;
        }
        void require_open() const {
            if (stopped_) {
                throw can::ClosedError("Arm cycle is stopped");
            }
            if (faulted_) {
                throw can::FaultedError("Arm cycle feedback observer has stopped");
            }
        }
        [[nodiscard]] std::function<bool()> claim_guard(unsigned mask = 0xff,
                                                        ModeSnapshot modes = {},
                                                        std::function<bool()> stopped = {}) const {
            // Snapshot the epochs consumed by this plan, not the current RX
            // epochs: a fault may already be queued for the observer.
            return [gate = kInterlock, expected = observed_, mask, modes = std::move(modes),
                    stopped = std::move(stopped)] {
                for (size_t i = 0; i < expected.size(); ++i) {
                    if (((mask & (1u << i)) != 0u) &&
                        (expected[i] != gate->received[i] ||
                         (modes && (*modes)[i] != gate->modes[i].load()))) {
                        return true;
                    }
                }
                return stopped && stopped();
            };
        }
        Ticket issue(std::vector<can::Message> frames, Time until, bool motion) {
            tr::SendOptions options;
            // A single credited probe expires with its slot, even if the writer
            // has claimed it but is waiting on the physical send boundary.
            // Motion batches keep their existing dispatch-entry contract.
            options.deadline_policy = kProtocol.credits && !motion
                                          ? tr::DeadlinePolicy::kStartOnly
                                          : tr::DeadlinePolicy::kDispatchStart;
            options.deadline = until;
            if (motion) {
                options.cancel_before_claim =
                    stream_ ? claim_guard(0xff, stream_->policy.modes, stream_->policy.stopped)
                            : claim_guard();
                options.max_pending_age = age_;
                options.pending_age_scope = tr::PendingAgeScope::kEndpoint;
            }
            return session_->submit(tr::MessageBatch{std::move(frames)}, options);
        }
        void revoke(const std::vector<Ticket> &tickets) {
            if (tickets.empty()) {
                return;
            }
            try {
                session_->cancel_pending(tickets);
            } catch (const can::ClosedError &) {
                // The session has already cancelled unclaimed entries.
                return;
            }
        }
        static void collect_pending(std::vector<Ticket> &tickets,
                                    const std::optional<Ticket> &ticket) {
            if (ticket && !ticket->completed()) {
                tickets.push_back(*ticket);
            }
        }
        void event(uint64_t key, std::string state, size_t point = 0, int id = 0,
                   std::optional<Ticket> ticket = std::nullopt) {
            events_.emplace_back(key, point, id, std::move(ticket), std::move(state));
            kEventsReady->notify();
        }
        void require_event_space() const {
            if (events_.size() >= kEventLimit - 2) {
                throw can::ValidationError(
                    "Arm cycle event backlog: drain events before submitting");
            }
        }
        void cancel_locked(bool cancel_queued, const std::string &reason = "cancel",
                           bool slots_only = false, bool include_direct = false) {
            if (stream_) {
                event(stream_->key, reason);
            } else if (active_) {
                event(active_->key, reason);
            }
            if (waiting_) {
                event(waiting_->key, reason);
            }
            active_.reset();
            waiting_.reset();
            stream_.reset();
            last_submit_ = {};
            if (cancel_queued) {
                std::vector<Ticket> tickets;
                for (auto &[id, axis] : axes_) {
                    if (axis.owned && (!slots_only || axis.slotted)) {
                        collect_pending(tickets, axis.target);
                    }
                    if (!slots_only) {
                        collect_pending(tickets, axis.heartbeat);
                    }
                    if (include_direct) {
                        tickets.insert(tickets.end(), axis.direct.begin(), axis.direct.end());
                        axis.direct.clear();
                    }
                }
                revoke(tickets);
            }
        }
        static std::string blocked_reason(int id) {
            return "Position dispatch stopped by disabled or faulted axis " + std::to_string(id);
        }
        void require_motion(int id) const {
            const auto found = axes_.find(id);
            if (found == axes_.end()) {
                return;
            }
            const auto &axis = found->second;
            if (axis.blocked || axis.brake_pending ||
                (axis.brake_epoch && *axis.brake_epoch != observed_[id & 7])) {
                throw MotionBlocked(blocked_reason(id));
            }
        }
        // Read the same replies as the Python state publisher, independently
        // of its GIL and without taking ownership of any additional RX route.
        void observe() {
            auto health = observer_->health();
            if (health.closed || (health.overflow != 0u)) {
                throw can::FaultedError("Arm feedback observer closed or overflowed");
            }
            for (size_t i = 0; i < health.pending; ++i) {
                auto packet = observer_->try_receive();
                if (!packet) {
                    break;
                }
                const auto &msg = packet->message;
                const auto [id, status, position, mode] = kProtocol.decode(msg);
                if (!status && !position) {
                    continue;
                }
                auto &axis = axes_[id];
                const auto received = packet->received_at;
                if (!status) {
                    axis.feedback = received;
                    continue;
                }
                const bool fault = *status;
                if (kProtocol.credits) {
                    if (position) {
                        if (axis.last_reply != Time{}) {
                            axis.max_rx_gap = std::max(axis.max_rx_gap, received - axis.last_reply);
                        }
                        axis.last_reply = received;
                        if (axis.replies_owed != 0u) {
                            --axis.replies_owed;
                        } else {
                            axis.feedback = received;
                        }
                    }
                } else if (kProtocol.holds(id)) {
                    axis.feedback = received;
                    if (fault && !axis.pending_enable) {
                        axis.inhibited = true;
                    }
                }
                // Keep the most recent drive state even between plans. A valid
                // healthy reply reopens ordinary admission, never an old plan.
                axis.blocked = fault;
                if (fault) {
                    ++observed_[id & 7];
                    // finish() can already have published the last axis while
                    // its ticket still waits for the shared physical writer.
                    if (active_ || stream_ || busy(axis.heartbeat) ||
                        std::any_of(axes_.begin(), axes_.end(), [](const auto &entry) {
                            return entry.second.owned && busy(entry.second.target);
                        })) {
                        cancel_locked(true, blocked_reason(id));
                    }
                    revoke(axis.direct);
                    axis.direct.clear();
                }
            }
        }
        void remove_locked(uint64_t owner) {
            auto found = tasks_.find(owner);
            if (found == tasks_.end()) {
                return;
            }
            std::vector<Ticket> tickets;
            for (auto &task : found->second) {
                collect_pending(tickets, task.pending);
                collect_pending(tickets, axes_[task.id].heartbeat);
            }
            tasks_.erase(found);
            revoke(tickets);
        }
        void settle_wrist(Axis &axis) const {
            auto &pending = axis.wrist_pending;
            pending.erase(
                std::remove_if(
                    pending.begin(), pending.end(),
                    [&](const auto &item) {
                        if (!item.first.completed()) {
                            return false;
                        }
                        const auto result = item.first.result();
                        if (result.outcome == tr::SendOutcome::dispatched) {
                            axis.last_wrist_send =
                                std::max(axis.last_wrist_send, *result.completed_at);
                            // A latest send can overtake FIFO. Use the physical writer's
                            // claim order, not admission or receipt publication order.
                            if (item.second && result.claimed_order > axis.last_wrist_claim) {
                                axis.last_wrist_claim = *result.claimed_order;
                                if (!axis.hold) {
                                    axis.hold = item.second;
                                }
                                std::copy_n(item.second->data.begin(), kProtocol.position_bytes,
                                            axis.hold->data.begin());
                                axis.seed_on_enable = false;
                            }
                        } else if (result.sent_frames || result.current_frame_uncertain) {
                            // A partial batch cannot establish a known hold. Only a
                            // fresh measured reference on explicit enable may rearm.
                            axis.inhibited = true;
                        }
                        return true;
                    }),
                pending.end());
        }
        void remember(const Command &command, const Ticket &ticket, bool owned) {
            auto &axis = axes_[command.id];
            axis.target = ticket;
            axis.stream_key = owned && stream_ ? std::make_optional(stream_->key) : std::nullopt;
            axis.owned = owned;
            axis.slotted = owned && (!stream_ || stream_->slotted);
            axis.credited = false;
            if (axis.slotted && !separate_) {
                axis.replaced = command.due;
            }
            // Watchdog holds always have zero reference velocity. Only change the
            // encoded position bits; preserve the configured gains/feedforward.
            if (kProtocol.holds(command.id)) {
                settle_wrist(axis);
                axis.wrist_pending.emplace_back(ticket, command.frame);
            }
        }
        void poll(Task &task, Time now) {
            // A skipped probe keeps its place among *ready* axes, not a
            // backlog of reads. Do not move the grid or relax reply credits.
            if (task.grid && task.kind == Poll::credited && task.waiting_since == Time{}) {
                task.waiting_since = task.due;
            }
            auto &axis = axes_[task.id];
            const auto scheduled = task.ready_at();
            const bool retry = task.retry_after != Time{};
            task.retry_after = {};
            auto skipped = (now - task.due) / task.interval;
            auto due = task.due + task.interval * skipped;
            task.due = due + task.interval;
            axis.max_wake = std::max(axis.max_wake, now - scheduled);
            axis.missed += skipped;
            // One bounded recheck inside this tick, never a catch-up queue.
            // Leave other axes runnable and keep the original deadline/phase.
            const auto defer = [&](Time until) {
                if (retry || !task.grid || task.kind != Poll::credited || !use_grid() ||
                    until >= task.due - task.interval * 2 / 7) {
                    return false;
                }
                task.due = due;
                task.retry_after = until;
                ++axis.deferred;
                return true;
            };
            if (busy(task.pending)) {
                if (defer(now + task.interval / 7)) {
                    return;
                }
                ++axis.busy_ticks;
                return;
            }
            if (task.unaccounted && task.pending) {
                const auto previous = task.pending->result();
                axis.max_submit =
                    std::max(axis.max_submit, previous.accepted_at - task.submitted_from);
                if (previous.claimed_at && previous.completed_at) {
                    axis.max_queue =
                        std::max(axis.max_queue, *previous.claimed_at - previous.accepted_at);
                    axis.max_write =
                        std::max(axis.max_write, *previous.completed_at - *previous.claimed_at);
                }
                if (previous.outcome == tr::SendOutcome::expired) {
                    ++axis.expired;
                }
                // Keep the credit on an uncertain bus write.
                if (task.counted_query && (previous.sent_frames == 0u) &&
                    !previous.current_frame_uncertain && (axis.replies_owed != 0u)) {
                    --axis.replies_owed;
                }
                task.counted_query = false;
                task.unaccounted = false;
            }
            if (task.grid && axis.replaced == due) {
                task.waiting_since = {};
                return;
            }
            // Budget one axis slot for a queued write and one for this
            // query. Skip a late read instead of crowding its next tick.
            if (task.kind == Poll::credited &&
                task.due - tr::Clock::now() <= task.interval * 2 / 7) {
                ++axis.late;
                return;
            }
            const bool fresh = now - axis.feedback < task.interval;
            if (task.kind == Poll::held || task.kind == Poll::watchdog) {
                if (axis.pending_enable) {
                    return;
                }
                settle_wrist(axis);
                auto last = std::max(axis.last_wrist_send, sent_at(axis.heartbeat));
                bool allowed = paused_ ? (held_.count(task.id) != 0u) && axis.allowed_while_paused
                                       : axis.enabled;
                if (allowed && !axis.inhibited && !axis.blocked && !direct_ && axis.hold &&
                    !busy(axis.heartbeat) && axis.wrist_pending.empty()) {
                    const auto ready = last + 200ms;
                    if (last == Time{} || now >= ready) {
                        axis.heartbeat =
                            issue({*axis.hold}, age_ ? now + *age_ : due + task.interval, true);
                        return;
                    }
                    // The previous physical send finishes after its scheduled
                    // tick. Waiting for another whole 5 Hz tick would leave a
                    // nearly 400 ms gap when no faster feedback task runs.
                    if (task.kind == Poll::watchdog || task.interval == 200ms) {
                        task.due = ready;
                        return;
                    }
                }
                if (task.kind == Poll::watchdog ||
                    ((!task.grid || !axis.slotted) && fresh && now - last < task.interval)) {
                    return;
                }
            } else if (task.kind == Poll::sample && !axis.slotted && fresh) {
                return;
            } else if (task.kind == Poll::credited && !axis.slotted && !axis.credited && fresh &&
                       sent_at(axis.target) != Time{} &&
                       axis.target->result().claimed_at.value() <= axis.feedback) {
                axis.credited = true;
                return;
            }
            // Two unresolved Type2 queries on the same axis can build a
            // backlog during shared-bus bursts. Leave one slot for replies.
            // Forget only the completed ticket, not the outstanding credits:
            // late replies must not be mistaken for control feedback. The
            // next tick can always probe again, even if both replies are lost.
            if (task.kind == Poll::credited && axis.replies_owed == 2 &&
                sent_at(task.pending) != Time{}) {
                if (defer(now + task.interval * 2 / 7)) {
                    return;
                }
                ++axis.no_credit;
                task.pending.reset();
                return;
            }
            // Do not crowd out an outstanding Type2 by catching up a late
            // read on the same axis. Tolerate two slots of ordinary jitter.
            if (task.kind == Poll::credited && (axis.replies_owed != 0u) && task.pending) {
                const auto sent = sent_at(task.pending);
                if (sent != Time{} && now - sent < task.interval * 5 / 7) {
                    if (defer(sent + task.interval * 5 / 7)) {
                        return;
                    }
                    ++axis.too_close;
                    return;
                }
            }
            // A backlog of low-priority Type2 frames can starve the last
            // axis even while its requests are transmitted on time. Yield
            // one grid slot only in a burst, never stall on a missing reply.
            if (!retry && task.grid && task.kind == Poll::credited && use_grid() && count() > 1) {
                size_t outstanding = 0;
                for (const auto &[id, other] : axes_) {
                    if (other.last_reply != Time{} && now - other.last_reply < 3 * task.interval) {
                        outstanding += other.replies_owed;
                    }
                }
                if (outstanding >= ranks_.size() && defer(now + task.interval / count())) {
                    // The reply slot belongs to the whole probe grid. Otherwise
                    // another overdue axis fills it in the same worker pass.
                    // One retry bounds this pause even if a reply never comes.
                    next_probe_ = task.retry_after;
                    ++axis.reply_yields;
                    return;
                }
            }
            task.pending = issue({task.frame}, due + task.interval, false);
            task.submitted_from = now;
            task.waiting_since = {};
            task.unaccounted = true;
            // A late grid wake may make several axes runnable together.
            // Recover at most twice the nominal cadence instead of filling
            // the writer FIFO ahead of the outstanding Type2 replies.
            if (task.grid && task.kind == Poll::credited && count() > 1) {
                next_probe_ = tr::Clock::now() + task.interval / (2 * count());
            }
            // One late query can overlap the current Type2 reply. A lost
            // query must not keep future control feedback uncredited forever.
            if (task.kind == Poll::credited && axis.replies_owed < 2) {
                ++axis.replies_owed;
                task.counted_query = true;
            }
        }
        Position schedule(uint64_t key, Point point, Time now) {
            auto start = now;
            bool started = active_ && (active_->cursor != 0u);
            if (started) {
                start = std::max(start, active_->point.back().due + Duration(1));
            }
            auto round = std::max<int64_t>(0, (start - epoch_) / interval_);
            int64_t first = round * count();
            while (slot(first) < start) {
                first += separate_ ? 1 : count();
            }
            if (active_ && !started && now < active_->point.front().due) {
                first = std::max<int64_t>(0, (active_->point.front().due - epoch_) / interval_) *
                        count();
                while (slot(first) < active_->point.front().due) {
                    ++first;
                }
            }
            auto width = count();
            if (separate_) {
                Duration spread = 10ms;
                if (last_submit_ != Time{}) {
                    spread = std::min(spread, now - last_submit_);
                }
                width = std::max<int64_t>(
                    width, static_cast<int64_t>(std::nearbyint(
                               static_cast<double>(spread.count()) * static_cast<double>(count()) /
                               static_cast<double>(interval_.count()))));
            }
            for (auto &command : point) {
                auto rank = ranks_.at(command.id);
                command.due = slot(
                    first + static_cast<int64_t>(std::nearbyint(static_cast<double>(rank * width) /
                                                                static_cast<double>(count()))));
            }
            std::sort(point.begin(), point.end(),
                      [](const auto &a, const auto &b) { return a.due < b.due; });
            auto expires = age_ ? now + *age_ : Time::max();
            if (point.back().due >= expires) {
                throw can::TimeoutError("Position target age budget cannot reach all axis slots");
            }
            last_submit_ = now;
            return {key, std::move(point), expires, 0, {}};
        }
        static bool failed(const Ticket &ticket) {
            return ticket.completed() && ticket.result().outcome != tr::SendOutcome::dispatched;
        }
        void finish(uint64_t key, std::string error = {}) {
            if (!error.empty()) {
                if (active_) {
                    revoke(active_->children);
                }
                if (stream_) {
                    revoke(stream_->children);
                }
            }
            active_ = std::exchange(waiting_, std::nullopt);
            if (stream_ && error.empty()) {
                auto &s = *stream_;
                if (s.source && s.offset + s.index < s.total) {
                    auto [input, angles] = s.source(s.offset + s.index);
                    auto point = prepare(input);
                    for (const auto &command : point) {
                        require_motion(command.id);
                    }
                    s.profile.extend(s.index, {std::move(angles)});
                    s.points.front() = std::move(point);
                    s.offset += s.index;
                    s.index = 0;
                    return;
                }
                if (!s.final || s.index < s.points.size()) {
                    return;
                }
                rest_ = std::chrono::duration<double>(stream_->profile.rest()).count();
            }
            stream_.reset();
            event(key, error.empty() ? "done" : error);
        }
        void position(Time now, Position &plan) {
            auto &item = plan.point[plan.cursor];
            auto deadline = std::min(plan.expiry, item.due + interval_);
            if (now >= deadline) {
                finish(plan.key, "Position target missed its axis slot");
                return;
            }
            if (std::any_of(plan.children.begin(), plan.children.end(), failed)) {
                finish(plan.key, "Position target dispatch failed");
                return;
            }
            auto &axis = axes_[item.id];
            if (axis.slotted && busy(axis.target)) {
                finish(plan.key, "Previous position frame is still pending");
                return;
            }
            auto ticket = issue({item.frame}, deadline, true);
            remember(item, ticket, true);
            plan.children.push_back(ticket);
            if (stream_) {
                stream_->children.push_back(ticket);
            }
            event(plan.key, "axis", stream_ ? stream_->offset + stream_->index - 1 : 0, item.id,
                  ticket);
            if (++plan.cursor == plan.point.size()) {
                finish(plan.key);
            }
        }
        void advance(Time now, Stream &stream) {
            for (const auto &ticket : stream.children) {
                if (failed(ticket)) {
                    const auto result = ticket.result();
                    const bool stopped = result.outcome == tr::SendOutcome::cancelled &&
                                         !result.claimed_order && stream.policy.stopped &&
                                         stream.policy.stopped();
                    finish(stream.key, stopped ? "cancel" : "Previous waypoint was not dispatched");
                    return;
                }
                if (!ticket.completed()) {
                    stream.due = now + 100us;
                    return;
                }
            }
            auto index = stream.index;
            auto allowed = stream.profile.earliest(index, now);
            if (allowed > now) {
                if (allowed - now <= stream.policy.max_extra_wait) {
                    stream.due = allowed;
                    return;
                }
                const auto next = stream.offset + index + 1;
                const auto &encode = stream.policy.reencode;
                if (!encode || next >= stream.total ||
                    !stream.profile.retime_linear(
                        now, stream.source(next).second, [&](const auto &from, const auto &to) {
                            auto adjusted = prepare(encode(from, to));
                            auto &point = stream.points.at(index);
                            if (!std::equal(
                                    adjusted.begin(), adjusted.end(), point.begin(), point.end(),
                                    [](const auto &a, const auto &b) { return a.id == b.id; })) {
                                throw can::ValidationError("Retiming changed the trajectory axes");
                            }
                            point = std::move(adjusted);
                        })) {
                    finish(stream.key, "Missed trajectory braking window");
                    return;
                }
            }
            stream.children.clear();
            stream.profile.admit(index, now);
            ++stream.index;
            stream.due = now + stream.interval;
            auto &point = stream.points[index];
            if (stream.slotted) {
                active_ = schedule(stream.key, std::move(point), now);
                return;
            }
            std::vector<can::Message> frames;
            for (const auto &command : point) {
                frames.push_back(command.frame);
            }
            auto ticket = issue(std::move(frames), age_ ? now + *age_ : Time::max(), true);
            stream.children.push_back(ticket);
            for (const auto &command : point) {
                remember(command, ticket, true);
            }
            event(stream.key, "batch", stream.offset + index, 0, ticket);
            finish(stream.key);
        }
        void run() {
            std::unique_lock lock(mutex_);
            while (!stopped_) {
                try {
                    observe();
                } catch (const std::exception &error) {
                    faulted_ = true;
                    cancel_locked(true, std::string("Arm dispatch stopped: ") + error.what(), false,
                                  true);
                    return;
                }
                auto now = tr::Clock::now();
                auto next = Time::max();
                uint64_t key{};
                if (active_) {
                    next = active_->point[active_->cursor].due;
                    key = active_->key;
                } else if (stream_ && stream_->index < stream_->points.size()) {
                    next = stream_->due;
                    key = stream_->key;
                }
                if (next <= now) {
                    try {
                        require_event_space();
                        if (active_) {
                            position(now, *active_);
                        } else if (stream_) {
                            advance(now, *stream_);
                        }
                    } catch (const std::exception &error) {
                        finish(key, error.what());
                    }
                    continue;
                }
                for (auto &[owner, tasks] : tasks_) {
                    // The device writer is FIFO. Across an axis-grid wrap a
                    // late wake can make J7 and J1 runnable together; sending
                    // J1 first would strand the earlier J7 behind the cooldown.
                    if (kProtocol.credits &&
                        std::count_if(tasks.begin(), tasks.end(),
                                      [now](const Task &t) { return t.ready_at() <= now; }) > 1) {
                        const auto priority = [now](const Task &t) {
                            return t.ready_at() <= now && t.waiting_since != Time{}
                                       ? t.waiting_since
                                       : t.ready_at();
                        };
                        std::sort(tasks.begin(), tasks.end(), [&](const Task &a, const Task &b) {
                            const auto x = priority(a);
                            const auto y = priority(b);
                            return x < y || (x == y && a.id < b.id);
                        });
                    }
                    for (auto &task : tasks) {
                        if (task.grid && task.kind == Poll::credited && next_probe_ > now) {
                            next = std::min(next, std::max(task.ready_at(), next_probe_));
                            continue;
                        }
                        if (task.ready_at() <= now) {
                            try {
                                poll(task, now);
                            } catch (const can::CANError &) {
                                ++axes_[task.id].enqueue_failed;
                                // A busy or expired query is skipped, never retried
                                // in a burst. DeviceSession propagates link faults.
                            }
                        }
                        next = std::min(next, task.ready_at());
                    }
                }
                // Unsolicited feedback and replies to direct commands keep
                // arriving even without a polling plan. Drain the independent
                // observer before its inbox can fill at classic CAN rates.
                kInterlock->wake.wait_until(lock, std::min(next, now + 20ms));
            }
        }

      public:
        AxisCycle(std::shared_ptr<tr::DeviceSession> session, Protocol protocol,
                  const std::vector<uint32_t> &ids)
            : session_(std::move(session)), kProtocol(protocol) {
            if (!session_ || ids.empty() || (protocol.decode == nullptr) ||
                (protocol.holds == nullptr) || protocol.position_bytes > can::kMaxDataLen) {
                throw can::ValidationError("Invalid axis session, protocol or routes");
            }
            std::vector<tr::RouteRule> rules;
            for (auto id : ids) {
                rules.push_back({id, protocol.mask, protocol.extended});
            }
            // Accommodate a full callback queue plus one more burst before
            // the independent idle observer drains. A stalled Python callback
            // must not also overflow the native fault observer.
            observer_ = session_->observe_rules(
                rules, 512, [gate = kInterlock, decode = protocol.decode](const can::Message &msg) {
                    const auto feedback = decode(msg);
                    const auto i = feedback.id & 7;
                    if (feedback.mode) {
                        // RX is serialized by Session. Publish before either
                        // reader can dequeue the packet, not when it catches up.
                        auto &stamp = gate->modes[i];
                        const auto last = stamp.load();
                        if (last == 0 || static_cast<uint8_t>(last) != *feedback.mode) {
                            stamp.store(((last >> 8u) + 1u) << 8u | *feedback.mode);
                        }
                    }
                    const auto fault = feedback.fault;
                    if (!fault) {
                        return;
                    }
                    const auto bit = 1u << i;
                    if (*fault) {
                        ++gate->received[i];
                        // A disabled drive replies to every query. Wake
                        // immediately on transition, not once per idle reply.
                        // Every reply still invalidates the pre-claim epoch.
                        if ((gate->faulted & bit) == 0u) {
                            gate->wake.notify_one();
                        }
                        gate->faulted |= bit;
                    } else {
                        gate->faulted &= ~bit;
                    }
                });
            try {
                worker_ = std::thread([this] { run(); });
            } catch (...) {
                // DeviceSession also holds the observer after construction fails.
                observer_->close();
                throw;
            }
        }
        ~AxisCycle() {
            stop();
        }
        void stop() {
            std::lock_guard stopping(stop_mutex_);
            {
                std::lock_guard lock(mutex_);
                if (stopped_) {
                    return;
                }
                stopped_ = true;
                cancel_locked(true, "cancel", false, true);
                while (!tasks_.empty()) {
                    remove_locked(tasks_.begin()->first);
                }
                kInterlock->wake.notify_all();
            }
            worker_.join();
            observer_->close();
        }
        std::map<int, std::map<std::string, uint64_t>> poll_stats() {
            std::lock_guard lock(mutex_);
            std::map<int, std::map<std::string, uint64_t>> result;
            const auto us = [](Duration d) {
                return static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(d).count());
            };
            for (const auto &[id, a] : axes_) {
                result[id] = {{"missed", a.missed},
                              {"busy", a.busy_ticks},
                              {"late", a.late},
                              {"no_credit", a.no_credit},
                              {"too_close", a.too_close},
                              {"deferred", a.deferred},
                              {"reply_yields", a.reply_yields},
                              {"enqueue_failed", a.enqueue_failed},
                              {"expired", a.expired},
                              {"max_wake_us", us(a.max_wake)},
                              {"max_submit_us", us(a.max_submit)},
                              {"max_queue_us", us(a.max_queue)},
                              {"max_write_us", us(a.max_write)},
                              {"max_rx_gap_us", us(a.max_rx_gap)}};
            }
            return result;
        }
        // Preserve the public grid(epoch, interval, ...) argument order.
        void grid(double epoch, double seconds, // NOLINT(bugprone-easily-swappable-parameters)
                  const std::vector<int> &ids, bool separate) {
            std::lock_guard lock(mutex_);
            if ((stopped_ || faulted_) && ids.empty()) {
                return;
            }
            require_open();
            auto interval = period(seconds);
            if (active_ || (stream_ && stream_->slotted)) {
                cancel_locked(true);
            }
            interval_ = interval;
            epoch_ = stamp(epoch);
            next_probe_ = {};
            separate_ = separate;
            ranks_.clear();
            for (int id : ids) {
                ranks_.emplace(id, ranks_.size());
            }
            last_submit_ = {};
        }
        void replace(uint64_t owner, const std::vector<Request> &input) {
            std::lock_guard lock(mutex_);
            if ((stopped_ || faulted_) && input.empty()) {
                return;
            }
            require_open();
            std::vector<Task> tasks;
            for (const auto &[id, seconds, due, frame, kind, grid] : input) {
                auto interval = period(seconds);
                auto start = grid ? epoch_ + interval_ * ranks_.at(id) / count() : stamp(due);
                axes_[id].last_reply = {};
                tasks.push_back({id, interval, start, frame, kind, grid, {}});
            }
            remove_locked(owner);
            if (!tasks.empty()) {
                tasks_.emplace(owner, std::move(tasks));
            }
            kInterlock->wake.notify_one();
        }
        void watchdog(int id, bool enabling, bool enabled, bool held,
                      const std::optional<Frame> &frame) {
            std::lock_guard lock(mutex_);
            auto &axis = axes_[id];
            settle_wrist(axis);
            if (!axis.pending_enable && enabling) {
                axis.seed_on_enable = true;
                for (auto &pending : axis.wrist_pending) {
                    pending.second.reset();
                }
            }
            const bool completing_enable = axis.pending_enable && !enabling && enabled;
            if (completing_enable) {
                observe();
                axis.inhibited = false;
            }
            axis.pending_enable = enabling;
            axis.enabled = enabled;
            axis.allowed_while_paused = held;
            if (frame) {
                // A gain/torque update can race delayed publication of an axis
                // event. Only enable can reseed from the measured position,
                // and an explicit target admitted in the meantime wins.
                auto next = *frame;
                if (axis.hold && !(completing_enable && axis.seed_on_enable)) {
                    std::copy_n(axis.hold->data.begin(), kProtocol.position_bytes,
                                next.data.begin());
                }
                axis.hold = next;
            }
            if ((enabling || !(paused_ ? held : enabled)) && axis.heartbeat &&
                !axis.heartbeat->completed()) {
                revoke({*axis.heartbeat});
            }
        }
        void pause(bool paused, const std::set<int> &held) {
            std::lock_guard lock(mutex_);
            paused_ = paused;
            held_ = held;
            if (paused_ && held.empty()) {
                cancel_locked(true);
            }
        }
        void age(std::optional<int64_t> us) {
            std::lock_guard lock(mutex_);
            age_ = us ? std::make_optional(std::chrono::microseconds(*us)) : std::nullopt;
        }
        // Revoke all unclaimed motion in one session operation. Polls on
        // this and other devices must keep running during a drive stop.
        void cancel_targets() {
            std::lock_guard lock(mutex_);
            cancel_locked(true, "cancel", false, true);
            kInterlock->wake.notify_one();
        }
        void cancel_stream(uint64_t key) {
            std::lock_guard lock(mutex_);
            if (stream_ && stream_->key == key) {
                cancel_locked(true);
            } else {
                // The last batch may have published "done" before the
                // shared writer claimed it. Never cancel another plan.
                std::vector<Ticket> tickets;
                for (const auto &[id, axis] : axes_) {
                    if (axis.stream_key == key) {
                        collect_pending(tickets, axis.target);
                    }
                }
                revoke(tickets);
            }
            kInterlock->wake.notify_one();
        }
        void cancel(bool queued, bool slots_only) {
            std::lock_guard lock(mutex_);
            if (slots_only && stream_ && !stream_->slotted) {
                return;
            }
            cancel_locked(queued, "cancel", slots_only);
            kInterlock->wake.notify_one();
        }
        // H75: capture before explicit release, invalidate on lock or
        // failed release. A later enabled status must not revive a permit.
        void brake(int id, std::optional<bool> released) {
            std::lock_guard lock(mutex_);
            require_open();
            observe();
            auto &axis = axes_[id];
            if (released.value_or(false)) {
                if (!axis.brake_pending || axis.brake_epoch != observed_[id & 7]) {
                    throw MotionBlocked(blocked_reason(id));
                }
                axis.brake_pending = false;
                return;
            }
            axis.brake_pending = !released;
            axis.brake_epoch = axis.brake_pending ? observed_[id & 7] : ~uint64_t{0};
            cancel_locked(true);
            revoke(axis.direct);
            axis.direct.clear();
        }
        [[nodiscard]] uint64_t mode_stamp(int id) const noexcept {
            return kInterlock->modes[id & 7].load();
        }
        [[nodiscard]] ModeSnapshot mode_snapshot() const {
            auto result = std::make_shared<std::array<uint64_t, 8>>();
            for (size_t i = 0; i < result->size(); ++i) {
                (*result)[i] = kInterlock->modes[i].load();
            }
            return result;
        }
        // The returned guard must only be invoked under the Session lock
        // via SendOptions::cancel_before_claim.
        std::function<bool()> motion_guard(unsigned mask, ModeSnapshot modes = {}) {
            std::lock_guard lock(mutex_);
            require_open();
            observe();
            return claim_guard(mask, std::move(modes));
        }
        // Direct user commands keep their existing Python FIFO/latest adapter.
        // Suppress a watchdog between FIFO admission and publishing its ticket.
        void before_direct() {
            std::lock_guard lock(mutex_);
            require_open();
            direct_ = true;
            cancel_locked(true);
        }
        bool submit_direct(const std::vector<int> &ids, bool hold, Ticket &ticket,
                           tr::MessageBatch batch, tr::SendOptions options,
                           bool replace_only = false) {
            std::lock_guard lock(mutex_);
            require_open();
            if (!direct_ || ids.empty() || ids.size() != batch.frames.size()) {
                throw can::ValidationError("Invalid direct arm target batch");
            }
            observe();
            // The stop/enable owner alone may seed a measured reference on
            // disabled drives. It has its own deadline and cancellation path.
            unsigned mask = 0;
            if (!hold) {
                if (paused_) {
                    throw MotionBlocked("Motion stopped; call resume() before new targets");
                }
                for (int id : ids) {
                    require_motion(id);
                    mask |= 1u << (id & 7);
                }
            }
            if (!hold) {
                auto guard = claim_guard(mask);
                if (options.cancel_before_claim) {
                    options.cancel_before_claim = [guard = std::move(guard),
                                                   extra = std::move(options.cancel_before_claim)] {
                        return guard() || extra();
                    };
                } else {
                    options.cancel_before_claim = std::move(guard);
                }
            }
            if (replace_only) {
                auto next =
                    session_->replace_latest_if_pending(std::move(batch), std::move(options));
                if (!next) {
                    return false;
                }
                ticket = std::move(*next);
            } else {
                ticket = session_->submit(std::move(batch), std::move(options));
            }
            if (!hold) {
                for (int id : ids) {
                    auto &pending = axes_[id].direct;
                    pending.erase(std::remove_if(pending.begin(), pending.end(),
                                                 [](const Ticket &t) { return t.completed(); }),
                                  pending.end());
                    if (!ticket.completed()) {
                        pending.push_back(ticket);
                    }
                }
                kInterlock->wake.notify_one();
            }
            return true;
        }
        void after_direct(const Input &input, const std::optional<Ticket> &ticket) {
            std::lock_guard lock(mutex_);
            direct_ = false;
            if (ticket) {
                for (const auto &[id, frame] : input) {
                    remember({id, frame}, *ticket, false);
                }
            }
        }
        void submit(uint64_t key, const Input &input) {
            auto point = prepare(input);
            std::lock_guard lock(mutex_);
            require_open();
            if (paused_ || stream_ || !use_grid()) {
                throw can::ValidationError("Position slot scheduling is unavailable");
            }
            observe();
            require_event_space();
            for (const auto &command : point) {
                require_motion(command.id);
            }
            auto plan = schedule(key, std::move(point), tr::Clock::now());
            auto &destination = active_ && (active_->cursor != 0u) ? waiting_ : active_;
            if (destination) {
                event(destination->key, "superseded");
            }
            destination = std::move(plan);
            kInterlock->wake.notify_one();
        }
        void stream(uint64_t key, const std::vector<Input> &input, double seconds,
                    const Values &positions, const Values &limits, bool final) {
            begin_stream(key, input, seconds, positions, limits, final, {}, 0);
        }
        // The source runs under the cycle lock; it must not block or re-enter
        // this cycle. As with stream(), drain events throughout playback.
        void stream_source(uint64_t key, size_t count, PointSource source, double seconds,
                           const Values &limits, StreamPolicy policy = {}) {
            if ((count == 0u) || !source) {
                throw can::ValidationError("Empty arm trajectory");
            }
            auto [first, angles] = source(0);
            begin_stream(key, {std::move(first)}, seconds, {std::move(angles)}, limits, true,
                         std::move(source), count, std::move(policy));
        }

      private:
        void begin_stream(uint64_t key, const std::vector<Input> &input, double seconds,
                          const Values &positions, const Values &limits, bool final,
                          PointSource source, size_t total, StreamPolicy policy = {}) {
            if (input.empty() || input.size() != positions.size()) {
                throw can::ValidationError("Invalid arm trajectory length");
            }
            std::vector<Point> points;
            points.reserve(input.size());
            std::set<int> axes;
            for (const auto &point : input) {
                points.push_back(prepare(point));
                for (const auto &command : points.back()) {
                    axes.insert(command.id);
                }
            }
            auto interval = period(seconds);
            std::lock_guard lock(mutex_);
            require_open();
            if (paused_ || stream_) {
                throw can::ValidationError("Cannot start arm trajectory");
            }
            StreamProfile profile(positions, limits);
            observe();
            require_event_space();
            for (int id : axes) {
                require_motion(id);
            }
            cancel_locked(true);
            require_event_space();
            rest_ = 0;
            stream_.emplace(Stream{key,
                                   std::move(points),
                                   interval,
                                   tr::Clock::now() + interval,
                                   std::move(profile),
                                   use_grid(),
                                   0,
                                   {},
                                   0,
                                   final,
                                   std::move(source),
                                   total,
                                   std::move(policy)});
            kInterlock->wake.notify_one();
        }

      public:
        bool extend_stream(uint64_t key, const std::vector<Input> &input, const Values &positions,
                           bool final) {
            if (input.empty() || input.size() != positions.size()) {
                throw can::ValidationError("Invalid arm trajectory continuation");
            }
            std::vector<Point> more;
            more.reserve(input.size());
            for (const auto &row : input) {
                more.push_back(prepare(row));
            }
            std::lock_guard lock(mutex_);
            if (!stream_ || stream_->key != key || stream_->final) {
                return false; // Already cancelled or faulted. Never resurrect a plan.
            }
            auto &s = *stream_;
            for (const auto &point : more) {
                for (const auto &command : point) {
                    require_motion(command.id);
                }
            }
            s.points.reserve(s.points.size() - s.index + more.size());
            s.profile.extend(s.index, positions);
            s.points.erase(s.points.begin(),
                           s.points.begin() + static_cast<std::ptrdiff_t>(s.index));
            for (auto &point : more) {
                s.points.push_back(std::move(point));
            }
            s.offset += s.index;
            s.index = 0;
            s.final = final;
            kInterlock->wake.notify_one();
            return true;
        }
        double rest() {
            std::lock_guard lock(mutex_);
            return rest_;
        }
        std::vector<Event> drain() {
            std::lock_guard lock(mutex_);
            return std::exchange(events_, {});
        }
    };
} // namespace linkerbot::transport::axis

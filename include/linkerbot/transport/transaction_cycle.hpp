// One owner per hand inbox. The actor can borrow the route for an explicit
// transaction only after pause() has drained the current task and its guard.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <functional>
#include <iterator>
#include <linkerbot/can/vendor_canfd_transport.hpp>
#include <linkerbot/transport/session.hpp>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace linkerbot::transport::cycle {
    namespace tr = linkerbot::transport;
    using Clock = tr::Clock;
    using Time = tr::Deadline;
    using Duration = Clock::duration;
    using namespace std::chrono_literals;
    using Match = std::tuple<uint32_t, bool, std::string, std::string>;

    inline Duration duration(double seconds) {
        if (!std::isfinite(seconds) || seconds < 0 || seconds > 1e9) {
            throw std::invalid_argument("invalid cycle duration");
        }
        return std::chrono::ceil<Duration>(std::chrono::duration<double>(seconds));
    }
    // Shared with actors using an injected monotonic clock. Take a small
    // phase correction, never bank multiple missed command slots.
    template <class Stamp, class Interval>
    Stamp next_command(Stamp due, Stamp now, Interval period, Interval slack) {
        const auto late = now - due;
        if (due > Stamp{} && late >= Interval{} && late <= period) {
            return now + period - std::min(late, std::min(period / 2, slack));
        }
        return now + period;
    }

    // Public enumerators match the established bindings.
    // NOLINTNEXTLINE(readability-identifier-naming)
    enum class Progress { unrelated, partial, complete, invalid };
    struct Decoded {
        std::string raw;
        bool feedback = false;
        bool received = false;
    };
    using EncodedReply = std::pair<uint32_t, std::string>;
    struct Stage;
    using Plan = std::vector<Stage>;
    struct Stage {
        std::function<void(tr::MessageBatch &)> prepare;

        tr::MessageBatch batch;
        Duration timeout{}, guard{};
        std::vector<Match> matches;
        std::function<Progress(const can::Message &, Decoded *, std::optional<EncodedReply> &)>
            consume;
        bool decoded_result = false;
        bool timed_boundary = false;
        bool yield_after = false;
        Duration initial_delay{};
        // Optional native continuation at a verified reply boundary.
        std::function<Plan(const std::vector<EncodedReply> &)> following;
        void validate() const {
            if (batch.frames.empty() || batch.frames.size() > 32) {
                throw std::invalid_argument("invalid hand frame count");
            }
            for (const auto &[id, ext, mask, value] : matches) {
                if (mask.size() != value.size() || mask.size() > 64) {
                    throw std::invalid_argument("invalid CAN response mask");
                }
            }
            if (expects_reply() && timeout <= Duration::zero()) {
                throw std::invalid_argument("missing cycle reply timeout");
            }
            if (guard < Duration::zero() || batch.gap.count() < 0 ||
                initial_delay < Duration::zero()) {
                throw std::invalid_argument("invalid cycle duration");
            }
        }
        [[nodiscard]] bool expects_reply() const {
            return consume || !matches.empty();
        }
        Progress accept(const can::Message &m) {
            for (auto it = matches.begin(); it != matches.end(); ++it) {
                const auto &[id, ext, mask, value] = *it;
                if (id != m.id || ext != m.is_extended || m.dlc < mask.size()) {
                    continue;
                }
                bool ok = true;
                for (size_t i = 0; i < mask.size(); ++i) {
                    if ((m.data[i] & uint8_t(mask[i])) != uint8_t(value[i])) {
                        ok = false;
                        break;
                    }
                }
                if (!ok) {
                    continue;
                }
                matches.erase(it);
                return matches.empty() ? Progress::complete : Progress::partial;
            }
            return Progress::unrelated;
        }
    };
    struct Job {
        std::string key;
        uint64_t token; // A nonzero token with a key denotes an explicit read.
        Plan plan;
        bool angle;
        uint64_t revision = 0;
    };
    struct Poll {
        Job job;
        Duration period;
        Time due;
        unsigned timeouts = 0;
        Time next_boundary_at{};
    };
    struct Event {
        std::string key;
        uint64_t token = 0;
        std::string status;
        size_t sent = 0;
        Time dispatched{}, completed{};
        std::vector<std::vector<tr::RoutedMessage>> replies;
        std::vector<EncodedReply> ranges{};
        // A claimed write may finish while the owner drains the session.
        std::optional<tr::SendReceipt> interrupted{};
        std::optional<Decoded> decoded{};
        bool expanded = false;
    };
    class TransactionCycle {
        std::shared_ptr<tr::DeviceSession> device_;
        std::shared_ptr<tr::RouteInbox> inbox_;
        std::shared_ptr<tr::ChangeSignal> signal_;
        Duration period_;
        std::mutex mutex_, join_, handoff_;
        std::condition_variable changed_;
        std::map<std::string, Poll> polls_;
        std::optional<Job> command_, query_;
        std::deque<Event> events_;
        uint64_t revision_ = 0;
        unsigned active_polls_ = 0;
        bool paused_ = true, parked_ = true, woken_ = false, prefer_poll_ = false;
        std::atomic<bool> stop_{false};
        Time next_{}, not_before_{};
        std::thread worker_;

        void publish(Event event) {
            // Keep command receipts. If publication is stalled, coalesce old
            // telemetry rather than building an unbounded backlog of samples.
            if (events_.size() >= 256) {
                auto it = std::find_if(events_.begin(), events_.end(), [](const Event &e) {
                    return e.status == "inbound" || ((e.token == 0u) && !e.key.empty() &&
                                                     (e.status == "ok" || e.status == "due"));
                });
                if (it == events_.end()) {
                    // A disconnected or malformed peer can generate only
                    // failures. Bound that backlog during a long Python pause.
                    it = std::find_if(events_.begin(), events_.end(), [](const Event &e) {
                        return (e.token == 0u) && !e.key.empty();
                    });
                }
                if (it != events_.end()) {
                    events_.erase(it);
                } else if (event.status == "inbound" ||
                           ((event.token == 0u) && !event.key.empty())) {
                    return;
                }
            }
            events_.push_back(std::move(event));
            changed_.notify_all();
        }
        void inbound(tr::RoutedMessage msg) {
            if (!msg.message.is_rx.value_or(true)) {
                return;
            }
            Event event{"", 0, "inbound", 0, {}, msg.received_at, {{std::move(msg)}}};
            std::lock_guard<std::mutex> lock(mutex_);
            publish(std::move(event));
        }
        static Time advance(Time due, Time now, Duration period) {
            if (due > now) {
                return due;
            }
            return due + period * ((now - due) / period + 1);
        }
        void advance_command(Time now) {
            next_ = next_command(next_, now, period_, std::chrono::duration_cast<Duration>(250us));
            prefer_poll_ = true;
        }
        std::optional<Job> select(Time now, Time &until, bool between_stages = false) {
            if (now < not_before_) {
                until = not_before_;
                return {};
            }
            Poll *poll = nullptr;
            bool angle_due = false;
            for (auto &[key, p] : polls_) {
                if (p.timeouts >= 3 ||
                    (between_stages && (key != "angles" || p.job.plan.empty()))) {
                    continue;
                }
                const auto ready = std::max(p.due, p.next_boundary_at);
                until = std::min(until, ready);
                if (ready > now) {
                    continue;
                }
                if ((poll == nullptr) || p.due < poll->due) {
                    poll = &p;
                }
                angle_due |= p.job.angle;
            }
            const bool query = !between_stages && query_.has_value();
            if (command_) {
                until = std::min(until, next_);
                if (next_ <= now && (((poll == nullptr) && !query) || !prefer_poll_ ||
                                     (!query && angle_due && command_->angle))) {
                    auto job = std::move(command_);
                    command_.reset();
                    advance_command(now);
                    return job;
                }
            }
            if (query) {
                auto job = std::move(query_);
                query_.reset();
                prefer_poll_ = false;
                return job;
            }
            if (poll == nullptr) {
                return {};
            }
            poll->due = advance(poll->due, now, poll->period);
            prefer_poll_ = false;
            // Selection and removal share mutex_. Count nested angle reads
            // too, including those borrowed by a parked worker's yield_once.
            ++active_polls_;
            return poll->job;
        }
        std::string run_stage(Stage &stage, Event &e, bool last) {
            tr::SendOptions opts;
            opts.completion_signal = signal_;
            opts.priority = e.key.empty() ? 100 : 80;
            opts.deadline_policy = tr::DeadlinePolicy::kDispatchStart;
            if (stage.prepare) {
                stage.prepare(stage.batch);
            }
            auto receipt = device_->submit(std::move(stage.batch), opts);
            tr::SendResult result;
            for (;;) {
                const auto rev = signal_->revision();
                result = receipt.result();
                if (result.outcome != tr::SendOutcome::pending) {
                    break;
                }
                if (stop_) {
                    device_->cancel_pending({receipt});
                    e.interrupted = std::move(receipt);
                    return "failed";
                }
                (void)signal_->wait_until(rev, Time::max());
            }
            e.sent += result.sent_frames;
            const auto dispatched = result.completed_at.value_or(Clock::now());
            if ((e.sent != 0u) && e.dispatched == Time{}) {
                e.dispatched = dispatched;
            }
            if (result.outcome != tr::SendOutcome::dispatched) {
                return "failed";
            }
            if (last && e.key.empty()) {
                std::lock_guard<std::mutex> lock(mutex_);
                publish({"", e.token, "dispatched", e.sent, dispatched, dispatched, {}});
            }
            auto &group = e.replies.emplace_back();
            if (!stage.expects_reply()) {
                return "ok";
            }
            const auto deadline = dispatched + stage.timeout;
            for (;;) {
                auto rev = signal_->revision();
                if (stop_) {
                    return "failed";
                }
                if (auto msg = inbox_->try_receive()) {
                    // A local TX echo has the same opcode and payload shape
                    // as an L6 angle reply. It cannot complete a transaction.
                    const bool eligible =
                        msg->message.is_rx.value_or(true) && msg->generation == result.generation &&
                        result.claimed_order && msg->received_order > *result.claimed_order &&
                        msg->received_at <= deadline;
                    auto progress = Progress::unrelated;
                    std::optional<EncodedReply> encoded;
                    if (eligible) {
                        if (stage.consume) {
                            progress = stage.consume(msg->message,
                                                     e.decoded ? &*e.decoded : nullptr, encoded);
                        } else {
                            progress = stage.accept(msg->message);
                        }
                    }
                    const auto late = msg->received_at > deadline;
                    if (progress == Progress::unrelated) {
                        inbound(std::move(*msg));
                    } else {
                        group.push_back(std::move(*msg));
                        if (progress == Progress::invalid || group.size() > 512) {
                            if (e.decoded) {
                                return "invalid";
                            }
                            return "failed";
                        }
                        if (progress == Progress::complete) {
                            if (encoded) {
                                e.ranges.push_back(std::move(*encoded));
                            }
                            return "ok";
                        }
                    }
                    if (late) {
                        return "timeout";
                    }
                    continue;
                }
                if (Clock::now() >= deadline) {
                    return "timeout";
                }
                (void)signal_->wait_until(rev, deadline);
            }
        }
        // At most one command or angle read can borrow a sensor boundary.
        // The caller holds mutex_; never execute the nested job under it.
        std::optional<Job> urgent_job(std::unique_lock<std::mutex> &lock, Time end = {},
                                      bool borrowed = false) {
            while (!paused_ && !stop_ && !(borrowed && command_)) {
                const auto rev = signal_->revision();
                if (inbox_->health().closed || device_->closed()) {
                    return {};
                }
                auto until = end;
                auto now = Clock::now();
                auto job = borrowed ? std::nullopt : select(now, until, true);
                if (job || now >= end) {
                    return job;
                }
                lock.unlock();
                (void)signal_->wait_until(rev, std::min(until, end));
                lock.lock();
            }
            return {};
        }
        // Other session activity between rows means this matrix shares the
        // wire. Spread the next finger over the remaining poll budget. Cap
        // the wait at half a finger so slow polls do not delay acquisition.
        Time next_boundary(const Job &job, const Event &e) const {
            const auto &group = e.replies.back();
            if (group.size() < 2 ||
                group.back().received_order - group.front().received_order < group.size()) {
                return {};
            }
            auto it = polls_.find(job.key);
            if (it == polls_.end() || it->second.job.revision != job.revision) {
                return {};
            }
            const auto &p = it->second;
            const auto count = static_cast<int64_t>(job.plan.size());
            const auto remaining = count - static_cast<int64_t>(e.replies.size());
            const auto span = group.back().received_at - group.front().received_at;
            if (span <= Duration::zero()) {
                return {};
            }
            // Centre each reply train inside its slot. An angle read often
            // occupies the leading edge; without this margin the next finger
            // immediately catches up and starves lower-priority feedback.
            const auto slot = p.period / count;
            const auto margin = std::clamp((slot - span) / 2, Duration::zero(), span / 2);
            const auto last = group.back().received_at;
            // Reserve up to two row times even if the preceding finger ran late.
            const auto gap =
                std::min({span * 2 / static_cast<int64_t>(group.size()), slot / 8, span / 2});
            return std::clamp(p.due - slot * remaining + margin, last + gap, last + span / 2);
        }
        // Only commands or an angles poll may interrupt a sensor transaction.
        // Neither job can yield to another job, so nesting is bounded to two.
        // NOLINTNEXTLINE(misc-no-recursion)
        void execute(Job &job) {
            Event e{job.key, job.token, "due", 0, {}, {}, {}};
            if (std::any_of(job.plan.begin(), job.plan.end(),
                            [](const Stage &s) { return s.decoded_result; })) {
                e.decoded.emplace();
            }
            Duration guard{};
            bool timed_boundary = false;
            e.expanded = !job.plan.empty() && bool(job.plan.back().following);
            for (size_t index = 0; index < job.plan.size(); ++index) {
                auto &stage = job.plan[index];
                if (stop_ || inbox_->health().closed || device_->closed()) {
                    // A closed poll produces only the route close event. Keep
                    // the sent count of a partially completed command instead.
                    if (!job.key.empty()) {
                        std::lock_guard<std::mutex> lock(mutex_);
                        if (job.token == 0u) {
                            --active_polls_;
                        }
                        changed_.notify_all();
                        return;
                    }
                    e.status = "failed";
                    break;
                }
                if (stage.initial_delay > Duration::zero()) {
                    // Do not hold the shared Session transmitter while this device settles.
                    const auto ready = Clock::now() + stage.initial_delay;
                    std::unique_lock<std::mutex> lock(mutex_);
                    changed_.wait_until(lock, ready, [&] { return stop_.load(); });
                    if (stop_) {
                        e.status = "failed";
                        break;
                    }
                }
                try {
                    e.status =
                        run_stage(stage, e, index + 1 == job.plan.size() && !stage.following);
                } catch (const std::exception &) {
                    e.status = "failed";
                }
                if (e.status != "ok") {
                    guard = stage.guard;
                    break;
                }
                timed_boundary = stage.timed_boundary || e.decoded.has_value();
                // Only yield a long sensor read at a codec-approved boundary.
                // The nested job is a command or an angle query, never another
                // sensor read. It owns the same inbox until its response ends.
                if (stage.yield_after && !job.key.empty() && job.key != "angles") {
                    std::optional<Job> urgent;
                    Time boundary{};
                    {
                        std::unique_lock<std::mutex> lock(mutex_);
                        if (timed_boundary) {
                            boundary = next_boundary(job, e);
                        }
                        urgent = urgent_job(lock, boundary);
                    }
                    if (urgent) {
                        execute(*urgent);
                        // A short angle transaction can finish before the reserved gap ends.
                        // Leave the remaining time for peer replies before the next matrix burst.
                        if (boundary > Clock::now()) {
                            std::unique_lock<std::mutex> lock(mutex_);
                            (void)urgent_job(lock, boundary, true);
                        }
                    }
                }
                if (stage.following) {
                    const auto late = stage.guard;
                    try {
                        if (e.ranges.size() != e.replies.size()) {
                            throw std::invalid_argument(
                                "cycle continuation requires verified ranges");
                        }
                        auto more = stage.following(e.ranges);
                        // HOP Classic is byte-segmented; bound any extension
                        // without shrinking the static plan API.
                        if (job.plan.size() + more.size() > 1024) {
                            throw std::invalid_argument("cycle continuation capacity exceeded");
                        }
                        for (const auto &part : more) {
                            part.validate();
                        }
                        job.plan.insert(job.plan.end(), std::make_move_iterator(more.begin()),
                                        std::make_move_iterator(more.end()));
                    } catch (const std::exception &) {
                        e.status = "failed";
                        guard = late;
                        break;
                    }
                }
            }
            // Retain frames for error classification unless every stage produced
            // an encoded reply and the entire plan completed successfully.
            if (e.status == "ok" && e.ranges.size() == job.plan.size()) {
                e.replies.clear();
            } else {
                e.ranges.clear();
            }
            e.completed = Clock::now();
            std::unique_lock<std::mutex> lock(mutex_);
            bool repeat_sensor = false;
            if (job.key.empty()) {
                if (job.angle && e.status == "ok") {
                    if (auto it = polls_.find("angles"); it != polls_.end()) {
                        auto &p = it->second;
                        // Even QUERY_ONLY receives verified command feedback;
                        // only ADAPTIVE may postpone the next active query.
                        p.timeouts = 0;
                        if (p.job.angle) {
                            p.due = std::max(p.due, e.completed + p.period);
                        }
                    }
                }
            } else if (job.token != 0u) {
                if (e.status == "ok") {
                    if (auto it = polls_.find(job.key); it != polls_.end()) {
                        it->second.timeouts = 0;
                    }
                }
            } else if (auto it = polls_.find(job.key);
                       it != polls_.end() && it->second.job.revision == job.revision) {
                auto &p = it->second;
                p.timeouts = e.status == "timeout" ? p.timeouts + 1 : 0;
                // Treat the wrap to the first finger like any other boundary,
                // without shifting the poll epoch or holding back commands.
                if (timed_boundary && e.status == "ok" && !e.replies.empty() &&
                    job.plan.size() > 1) {
                    p.next_boundary_at = next_boundary(job, e);
                }
                // Under load the next matrix can already be overdue. Its first
                // finger must not extend the previous last finger's blind spot.
                repeat_sensor = e.status == "ok" && p.due <= e.completed && job.key != "angles" &&
                                job.plan.size() > 1 && job.plan.front().yield_after &&
                                !job.plan.back().yield_after;
                if (p.due <= e.completed && e.completed - p.due >= p.period) {
                    p.due = advance(p.due, e.completed, p.period);
                    // Drop obsolete ticks, but keep the current sample eligible.
                    // select() advances it past now in one step, never replaying
                    // missed reads. Failures retain their normal guard and skip.
                    if (repeat_sensor) {
                        p.due -= p.period;
                    }
                }
            }
            if (e.decoded) {
                // Rows are useful for inter-finger timing, not for Python replay.
                e.replies.clear();
                if (e.status != "ok") {
                    e.decoded->raw.clear();
                }
            }
            auto safe = e.completed + guard;
            publish(std::move(e));
            if (guard > Duration::zero()) {
                changed_.wait_until(lock, safe, [&] { return stop_.load(); });
            }
            if (!job.key.empty() && (job.token == 0u)) {
                --active_polls_;
                changed_.notify_all();
            }
            if (repeat_sensor) {
                if (auto urgent = urgent_job(lock)) {
                    lock.unlock();
                    execute(*urgent);
                }
            }
        }
        void run() noexcept {
            try {
                for (;;) {
                    const auto rev = signal_->revision();
                    auto until = Time::max();
                    std::optional<Job> job;
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        // Check stop after sampling the revision: shutdown can race startup
                        // while the initially paused worker has no wake-up deadline.
                        if (stop_) {
                            break;
                        }
                        parked_ = paused_;
                        if (paused_) {
                            changed_.notify_all();
                        } else {
                            if (inbox_->health().closed || device_->closed()) {
                                break;
                            }
                            job = select(Clock::now(), until);
                        }
                    }
                    if (job) {
                        execute(*job);
                        continue;
                    }
                    if (!parked_) {
                        if (auto msg = inbox_->try_receive()) {
                            inbound(std::move(*msg));
                            continue;
                        }
                    }
                    (void)signal_->wait_until(rev, until);
                }
            } catch (...) {
                // A worker failure closes the cycle and wakes waiters just like a closed inbox.
                finish_worker();
                return;
            }
            finish_worker();
        }
        void finish_worker() {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!stop_.exchange(true)) {
                publish({"", 0, "closed", 0, {}, Clock::now(), {}});
            }
            parked_ = true;
            changed_.notify_all();
        }

      public:
        TransactionCycle(std::shared_ptr<tr::DeviceSession> dev,
                         std::shared_ptr<tr::RouteInbox> route, double period)
            : device_(std::move(dev)), inbox_(std::move(route)), period_(duration(period)) {
            if (!device_ || !inbox_ || period_ <= Duration::zero() ||
                !device_->owns_primary_inbox(*inbox_)) {
                throw std::invalid_argument("invalid hand cycle session");
            }
            // Only this route and this worker's receipts should wake the
            // cycle. Python retains control of the inbox while parked.
            signal_ = std::make_shared<tr::ChangeSignal>();
            worker_ = std::thread([this] { run(); });
        }
        ~TransactionCycle() {
            stop();
        }
        void set_poll(const std::string &key, double period, Plan stages, bool angle) {
            for (const auto &stage : stages) {
                stage.validate();
            }
            install_poll(key, period, std::move(stages), angle);
        }
        void query(const std::string &key, Plan plan) {
            if (key.empty() || plan.empty()) {
                throw std::invalid_argument("empty hand query");
            }
            for (const auto &stage : plan) {
                stage.validate();
            }
            std::lock_guard<std::mutex> lock(mutex_);
            if (stop_ || query_) {
                throw std::runtime_error("hand query slot unavailable");
            }
            query_ = Job{key, 1, std::move(plan), false};
            signal_->notify();
        }
        bool command(uint64_t token, Plan stages, bool angle, uint64_t replace_token) {
            for (const auto &stage : stages) {
                stage.validate();
            }
            return enqueue(token, std::move(stages), angle, replace_token);
        }

      private:
        void install_poll(const std::string &key, double period, Plan plan, bool angle) {
            if (key.empty()) {
                throw std::invalid_argument("empty poll key");
            }
            auto dt = duration(period);
            std::lock_guard<std::mutex> lock(mutex_);
            if (dt == Duration::zero()) {
                polls_.erase(key);
            } else {
                auto due = Clock::now();
                // Sensor discovery can turn a timer-only query into a fixed
                // plan. Keep its phase instead of sampling again immediately.
                if (auto old = polls_.find(key);
                    old != polls_.end() && old->second.period == dt && !plan.empty() &&
                    (old->second.job.plan.empty() || old->second.job.plan.back().following)) {
                    due = old->second.due;
                }
                polls_.insert_or_assign(
                    key, Poll{Job{key, 0, std::move(plan), angle, ++revision_}, dt, due});
            }
            signal_->notify();
        }
        bool enqueue(uint64_t token, Plan plan, bool angle, uint64_t replace_token) {
            if (plan.empty()) {
                throw std::invalid_argument("empty hand command");
            }
            std::lock_guard<std::mutex> lock(mutex_);
            if (stop_) {
                throw std::runtime_error("hand cycle stopped");
            }
            if ((replace_token != 0u) && (!command_ || command_->token != replace_token)) {
                return false;
            }
            if (command_) {
                publish({"", command_->token, "superseded", 0, {}, Clock::now(), {}});
            }
            command_ = Job{"", token, std::move(plan), angle};
            signal_->notify();
            return true;
        }

      public:
        // Commands with a protocol delay are executed by the actor. Use the
        // same admission clock without parking polling while a slot is pending.
        double reserve_command() {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stop_) {
                throw std::runtime_error("hand cycle stopped");
            }
            auto now = Clock::now();
            auto due = std::max(next_, not_before_);
            if (now < due) {
                return std::chrono::duration<double>(due - now).count();
            }
            advance_command(now);
            return 0;
        }
        void reset_poll_failures(const std::string &key) {
            // A verified read from the compatibility adapter breaks the
            // same failure streak as a periodic read.
            std::lock_guard<std::mutex> lock(mutex_);
            if (auto it = polls_.find(key); it != polls_.end()) {
                it->second.timeouts = 0;
            }
        }
        bool wait_polls(double timeout) {
            const auto deadline = Clock::now() + duration(timeout);
            std::unique_lock<std::mutex> lock(mutex_);
            return changed_.wait_until(lock, deadline,
                                       [&] { return (active_polls_ == 0u) || stop_; });
        }
        // Only the current route owner can revoke a compiled plan. pause()
        // has already drained the active job. Preserve pacing and RX guards.
        void discard_pending() {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!stop_ && (!paused_ || !parked_)) {
                throw std::logic_error("cannot discard an active hand cycle");
            }
            command_.reset();
            query_.reset();
            polls_.clear();
        }
        void pause() {
            std::lock_guard<std::mutex> owner(handoff_);
            std::unique_lock<std::mutex> lock(mutex_);
            paused_ = true;
            signal_->notify();
            changed_.wait(lock, [&] { return parked_ || stop_; });
            inbox_->set_device_notification(nullptr);
        }
        bool yield_once(std::optional<double> when) {
            // The native worker has relinquished the inbox to an explicit
            // multipart query. Only at a safe boundary may we run one due job.
            std::lock_guard<std::mutex> owner(handoff_);
            std::optional<Job> job;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (stop_ || !paused_ || !parked_) {
                    return false;
                }
                not_before_ = when ? Time(duration(*when)) : Time{};
                auto until = Time::max();
                job = select(Clock::now(), until, true);
            }
            if (!job) {
                return false;
            }
            try {
                inbox_->set_device_notification(signal_);
            } catch (const can::ClosedError &) {
                // Selection already took the command or counted a poll. The
                // closed-route path in execute settles it without sending.
                execute(*job);
                throw;
            }
            try {
                execute(*job);
            } catch (...) {
                inbox_->set_device_notification(nullptr);
                throw;
            }
            inbox_->set_device_notification(nullptr);
            return true;
        }
        void resume(std::optional<double> when) {
            std::lock_guard<std::mutex> owner(handoff_);
            std::lock_guard<std::mutex> lock(mutex_);
            if (stop_) {
                return;
            }
            inbox_->set_device_notification(signal_);
            paused_ = false;
            not_before_ = when ? Time(duration(*when)) : Time{};
            signal_->notify();
        }
        void stop() {
            std::lock_guard<std::mutex> join(join_);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                stop_ = true;
            }
            signal_->notify();
            changed_.notify_all();
            if (worker_.joinable()) {
                worker_.join();
                std::lock_guard<std::mutex> owner(handoff_);
                inbox_->set_device_notification(nullptr);
            }
        }
        void wake() {
            std::lock_guard<std::mutex> lock(mutex_);
            woken_ = true;
            changed_.notify_all();
        }
        void wait(std::optional<double> timeout) {
            std::unique_lock<std::mutex> lock(mutex_);
            auto ready = [&] { return stop_ || woken_ || !events_.empty(); };
            if (timeout) {
                changed_.wait_for(lock, duration(*timeout), ready);
            } else {
                changed_.wait(lock, ready);
            }
            woken_ = false;
        }
        std::optional<Event> take() {
            Event e;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (events_.empty()) {
                    return std::nullopt;
                }
                e = std::move(events_.front());
                events_.pop_front();
            }
            if (e.interrupted) {
                e.sent += e.interrupted->result().sent_frames;
            }
            return e;
        }
    };
} // namespace linkerbot::transport::cycle

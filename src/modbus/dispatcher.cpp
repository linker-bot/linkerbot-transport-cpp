#include <linkerbot/modbus/dispatcher.hpp>

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <utility>

namespace linkerbot::modbus {
    using transport::Clock;
    using namespace std::chrono_literals;

    namespace {
        void check_timeout(double value) {
            if (!std::isfinite(value) || value <= 0) {
                throw std::invalid_argument("RTU timeouts must be finite and positive");
            }
        }

        Deadline after(Deadline from, double seconds) {
            if (seconds >= std::chrono::duration<double>(Deadline::max() - from).count()) {
                return Deadline::max();
            }
            return from +
                   std::chrono::ceil<Clock::duration>(std::chrono::duration<double>(seconds));
        }
    } // namespace

    std::vector<std::string> ResponseFramer::feed(const std::string &data, const Request *request) {
        buffer_ += data;
        std::vector<std::string> frames;
        size_t offset = 0;
        size_t consumed = 0;
        while (buffer_.size() - offset >= 5) {
            const size_t pos = offset++;
            const auto id = static_cast<uint8_t>(buffer_[pos]);
            const auto fn = static_cast<uint8_t>(buffer_[pos + 1]);
            if (id < 1 || id > 247 ||
                ((request != nullptr) &&
                 (id != request->unit_id ||
                  (fn != request->function && fn != (request->function | 0x80))))) {
                continue;
            }
            size_t length;
            if (fn == 3 || fn == 4) {
                const auto n = static_cast<uint8_t>(buffer_[pos + 2]);
                if ((n == 0u) || n > 250 || ((n & 1) != 0) ||
                    ((request != nullptr) && n != request->quantity * 2)) {
                    continue;
                }
                length = 5u + n;
            } else if (fn == 6 || fn == 16) {
                length = 8;
            } else if (fn == 0x83 || fn == 0x84 || fn == 0x86 || fn == 0x90) {
                length = 5;
            } else {
                continue;
            }
            if (buffer_.size() - pos < length) {
                if (request == nullptr) {
                    continue;
                }
                // An incomplete reply may contain a CRC-valid sequence in
                // its register data. Never deliver that sequence on its own.
                buffer_.erase(0, pos);
                return frames;
            }
            if (crc16(reinterpret_cast<const uint8_t *>(buffer_.data() + pos), length) != 0u) {
                continue;
            }
            frames.push_back(buffer_.substr(pos, length));
            consumed = offset = pos + length;
        }
        buffer_.erase(0,
                      std::max(consumed, buffer_.size() - std::min(buffer_.size(), size_t{254})));
        return frames;
    }

    std::optional<RtuReply> match_reply(const Request &request, const std::string &frame) {
        RtuReply result{frame, {}, {}};
        try {
            const auto data = decode_response(request, Bytes(frame.begin(), frame.end()));
            if (request.function == 3 || request.function == 4) {
                for (size_t i = 0; i < data.size(); i += 2) {
                    result.registers.push_back(static_cast<uint16_t>(data[i] << 8 | data[i + 1]));
                }
            }
        } catch (const ExceptionResponse &error) {
            result.exception = error.code();
        } catch (const ProtocolError &) {
            return std::nullopt;
        }
        return result;
    }

    RtuSchedule::RtuSchedule(const serial::Config &config, double guard, std::optional<double> gap,
                             double turnaround)
        : turnaround_(turnaround), guard_(guard) {
        const auto timing = rtu_timing(config);
        const auto bits = 9 + static_cast<int>(config.parity != serial::Parity::kNone) +
                          (config.stop_bits == serial::StopBits::kTwo ? 2 : 1);
        seconds_per_byte_ = static_cast<double>(bits) / config.baud_rate;
        // Python's public pool key uses exact seconds at low rates, not
        // the rounded-up microseconds used by synchronous RtuSession.
        const auto minimum = config.baud_rate > 19200
                                 ? std::chrono::duration<double>(timing.inter_frame).count()
                                 : 3.5 * bits / config.baud_rate;
        gap_ = gap.value_or(minimum);
        check_timeout(gap_);
        check_timeout(guard);
        if (gap_ < minimum) {
            throw std::invalid_argument("inter_frame_s is shorter than the RTU minimum");
        }
        if (!std::isfinite(turnaround) || turnaround < 0) {
            throw std::invalid_argument("invalid RTU turnaround");
        }
    }

    void RtuSchedule::quarantine(Deadline deadline) {
        discard_until_ = std::max(discard_until_, after(deadline, guard_));
        not_before_ = std::max(not_before_, discard_until_);
    }

    void RtuSchedule::observed(Deadline now, bool idle) {
        not_before_ = std::max(not_before_, after(now, gap_));
        if (idle && now < discard_until_) {
            quarantine(now);
        }
    }

    struct RtuDispatcher::Impl {
        serial::ByteStream &stream;
        RtuSchedule &timing;
        const double kWriteTimeout;
        const double kAcquireTimeout;
        std::mutex &mutex;
        std::condition_variable changed;
        struct Pending {
            Request request;
            uint64_t token;
            Deadline until, window_end{};
        };
        std::shared_ptr<Pending> pending;
        bool draining = false;
        bool writing = false;
        std::thread::id reader;
        bool publishing = false;
        bool stopped = false;

        Impl(serial::ByteStream &port, RtuSchedule &schedule, double write_s, double acquire_s)
            : stream(port), timing(schedule), kWriteTimeout(write_s), kAcquireTimeout(acquire_s),
              mutex(schedule.mutex_) {
            check_timeout(write_s);
            check_timeout(acquire_s);
            std::lock_guard<std::mutex> lock(mutex);
            if (timing.in_use_) {
                throw std::logic_error("RTU schedule already belongs to a live dispatcher");
            }
            timing.in_use_ = true;
            timing.quarantine(Clock::now());
        }

        void stop_locked() {
            if (stopped) {
                return;
            }
            stopped = true;
            timing.in_use_ = false;
            if (pending) {
                timing.quarantine(std::max(Clock::now(), pending->window_end));
            }
            pending.reset();
            changed.notify_all();
        }

        size_t drain(Deadline until = Clock::now() + 1ms) {
            uint8_t bytes[256];
            const auto count = stream.read_some(bytes, sizeof(bytes), until);
            if (count > sizeof(bytes)) {
                throw ProtocolError("Serial backend exceeded read capacity");
            }
            return count;
        }

        void write(const Bytes &frame, Deadline admit_until, Deadline deadline,
                   double response_window) {
            // The short probe is enough on a previously idle line. After
            // unexpected input, measure a full gap from the last received byte.
            const auto clear_until = Clock::now() + 10ms;
            auto probe_until = std::min(admit_until, Clock::now() + 1ms);
            for (;;) {
                if (Clock::now() >= admit_until) {
                    throw AdmissionTimeout("RTU transaction expired before transmission");
                }
                const auto count = drain(probe_until);
                std::unique_lock<std::mutex> lock(mutex);
                if (stopped) {
                    throw serial::ClosedError("RTU connection stopped before transmission");
                }
                const auto now = Clock::now();
                if (count == 0u) {
                    if (now < timing.not_before_) {
                        // A custom stream may report an early empty read.
                        changed.wait_until(lock, timing.not_before_, [&] { return stopped; });
                        if (stopped) {
                            throw serial::ClosedError("RTU connection stopped before transmission");
                        }
                        probe_until = std::min(admit_until, Clock::now() + 1ms);
                        continue;
                    }
                    if (now >= admit_until) {
                        throw AdmissionTimeout("RTU transaction expired before transmission");
                    }
                    pending->window_end = after(now, kWriteTimeout + response_window);
                    break;
                }
                timing.observed(now, true);
                if (timing.not_before_ >= admit_until) {
                    throw AdmissionTimeout("No budget for RTU frame interval");
                }
                if (now >= clear_until) {
                    throw serial::TimeoutError("serial input did not become idle");
                }
                probe_until = timing.not_before_;
            }
            // No retries of an uncertain write; only continue a known prefix.
            const auto before_write = Clock::now();
            if (before_write >= admit_until) {
                throw AdmissionTimeout("RTU transaction expired before transmission");
            }
            const auto until = std::min(deadline, after(before_write, kWriteTimeout));
            size_t offset = 0;
            while (offset < frame.size()) {
                const size_t left = frame.size() - offset;
                auto count = stream.write_some(frame.data() + offset, left, until);
                if ((count == 0u) || count > left) {
                    throw serial::IOError("invalid serial write length");
                }
                offset += count;
            }
        }

        std::optional<RtuReply> receive(const Pending &item) {
            ResponseFramer parser;
            uint8_t bytes[256];
            while (Clock::now() < item.until) {
                const auto count = stream.read_some(bytes, sizeof(bytes), item.until);
                if ((count == 0u) || Clock::now() >= item.until) {
                    break;
                }
                if (count > sizeof(bytes)) {
                    throw ProtocolError("Serial backend exceeded read capacity");
                }
                for (const auto &frame :
                     parser.feed(std::string(reinterpret_cast<const char *>(bytes), count),
                                 &item.request)) {
                    if (auto reply = match_reply(item.request, frame)) {
                        return reply;
                    }
                }
            }
            return std::nullopt;
        }
    };

    RtuDispatcher::RtuDispatcher(serial::ByteStream &stream, RtuSchedule &schedule,
                                 double write_timeout, double acquire_timeout)
        : impl_(std::make_unique<Impl>(stream, schedule, write_timeout, acquire_timeout)) {}

    RtuDispatcher::~RtuDispatcher() {
        stop();
    }

    void RtuDispatcher::stop() {
        auto &s = *impl_;
        {
            std::lock_guard<std::mutex> lock(s.mutex);
            if (s.stopped) {
                return;
            }
            s.stop_locked();
        }
        s.stream.cancel();
    }

    // Preserve the public send(request, timeout, token, ...) argument order.
    void
    RtuDispatcher::send(const Request &request,
                        double response_timeout, // NOLINT(bugprone-easily-swappable-parameters)
                        uint64_t token, Deadline execution_deadline) {
        check_timeout(response_timeout);
        auto &s = *impl_;
        const auto frame = encode_request(request);
        auto item = std::make_shared<Impl::Pending>(Impl::Pending{request, token, {}});
        const auto wire_time =
            s.timing.seconds_per_byte_ * static_cast<double>(frame.size()) + s.timing.turnaround_;
        const auto admit_until =
            std::min(execution_deadline, after(Clock::now(), s.kAcquireTimeout));
        std::unique_lock<std::mutex> lock(s.mutex);
        for (;;) {
            if (s.stopped) {
                throw serial::ClosedError("RTU connection is stopping");
            }
            const auto now = Clock::now();
            if (now >= admit_until) {
                throw AdmissionTimeout("RTU bus acquisition timed out before transmission");
            }
            // Do not send the next request while a slow subscriber still
            // owns the only receive thread. A callback may itself submit.
            if (s.reader == std::thread::id{} || s.pending || s.draining ||
                (s.publishing && s.reader != std::this_thread::get_id())) {
                s.changed.wait_until(lock, admit_until);
            } else if (now < s.timing.not_before_) {
                s.changed.wait_until(lock, std::min(admit_until, s.timing.not_before_));
            } else {
                break;
            }
        }

        // Reserve before touching the driver; release the state lock while writing
        // so close and bounded admission cannot block behind a slow adapter.
        s.pending = item;
        s.writing = true;
        lock.unlock();
        try {
            s.write(frame, admit_until, execution_deadline, wire_time + response_timeout);
        } catch (const AdmissionTimeout &) {
            lock.lock();
            s.writing = false;
            s.pending.reset();
            s.changed.notify_all();
            throw;
        } catch (...) {
            lock.lock();
            s.writing = false;
            s.stop_locked();
            throw;
        }
        const auto submitted = after(Clock::now(), wire_time);
        lock.lock();
        s.writing = false;
        item->window_end = after(submitted, response_timeout);
        item->until = std::min(execution_deadline, item->window_end);
        s.changed.notify_all();
        // An early matching response proves transmission already finished.
        s.changed.wait_until(lock, std::min(submitted, item->until),
                             [&] { return s.stopped || s.pending != item; });
        if (s.stopped) {
            throw serial::ClosedError("RTU connection stopped during transmission");
        }
    }

    void RtuDispatcher::serve(const Publish &publish) {
        auto &s = *impl_;
        std::unique_lock<std::mutex> lock(s.mutex);
        if (s.reader != std::thread::id{} || !publish) {
            throw std::logic_error("RTU requires a single receive loop with a callback");
        }
        s.reader = std::this_thread::get_id();
        s.changed.notify_all();
        try {
            while (!s.stopped) {
                if (s.writing) {
                    s.changed.wait(lock, [&] { return s.stopped || !s.writing; });
                    continue;
                }
                if (!s.pending) {
                    // Drain late traffic during quarantine. Keep idle reads short
                    // so a newly admitted send never races a read or reset.
                    s.draining = true;
                    lock.unlock();
                    const auto count = s.drain();
                    lock.lock();
                    s.draining = false;
                    s.changed.notify_all();
                    if (s.stopped) {
                        return;
                    }
                    if (count != 0u) {
                        s.timing.observed(Clock::now(), true);
                    } else {
                        s.changed.wait_for(lock, 5ms, [&] { return s.stopped || s.pending; });
                    }
                    continue;
                }

                auto item = s.pending;
                lock.unlock();
                auto result = s.receive(*item);
                lock.lock();
                if (s.stopped) {
                    return;
                }
                s.pending.reset();
                s.publishing = true;
                if (result) {
                    s.timing.observed(Clock::now(), false);
                } else {
                    // A round budget can end before the device's regular RX
                    // window. Quarantine through that full window without delivering it.
                    s.timing.quarantine(std::max(Clock::now(), item->window_end));
                }
                s.changed.notify_all();
                lock.unlock();
                publish(item->token, result);
                lock.lock();
                s.publishing = false;
                s.changed.notify_all();
            }
        } catch (...) {
            if (!lock.owns_lock()) {
                lock.lock();
            }
            if (s.stopped) {
                return;
            }
            s.stop_locked();
            throw;
        }
    }
} // namespace linkerbot::modbus

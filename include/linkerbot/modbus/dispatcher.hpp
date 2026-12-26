#pragma once

#include <linkerbot/modbus/rtu.hpp>

#include <mutex>
#include <optional>
#include <string>

namespace linkerbot::modbus {
    // Stream parsing for asynchronous consumers. The strict, synchronous
    // RtuSession instead treats unrelated data as a loss of synchronization.
    class ResponseFramer {
      public:
        std::vector<std::string> feed(const std::string &data, const Request *request = nullptr);

      private:
        std::string buffer_;
    };

    struct RtuReply {
        std::string frame;
        std::vector<uint16_t> registers;
        std::optional<uint8_t> exception;
    };
    std::optional<RtuReply> match_reply(const Request &request, const std::string &frame);

    // Retain this across close/open of the same logical bus. An unfinished
    // read and its quarantine must survive a replacement of the serial port.
    class RtuSchedule {
      public:
        explicit RtuSchedule(const serial::Config &config, double guard = 0.2,
                             std::optional<double> gap = {}, double turnaround = 0);
        [[nodiscard]] double inter_frame_s() const noexcept {
            return gap_;
        }

      private:
        friend class RtuDispatcher;
        std::mutex mutex_;
        bool in_use_ = false;
        double seconds_per_byte_, turnaround_, gap_, guard_;
        Deadline not_before_{}, discard_until_{};
        void quarantine(Deadline deadline);
        void observed(Deadline now, bool idle);
    };

    class AdmissionTimeout : public serial::TimeoutError {
      public:
        using serial::TimeoutError::TimeoutError;
    };

    // One asynchronous bus owner across all unit IDs. Run serve() once on
    // the caller's receive thread. send() waits only through estimated TX;
    // serve() publishes a matched reply or a timeout (nullopt) independently.
    // stop() interrupts I/O. Join the caller's thread and finish outstanding
    // sends before releasing this dispatcher, the schedule or the stream.
    class RtuDispatcher {
      public:
        using Publish = std::function<void(uint64_t, const std::optional<RtuReply> &)>;
        RtuDispatcher(serial::ByteStream &stream, RtuSchedule &schedule, double write_timeout,
                      double acquire_timeout);
        ~RtuDispatcher();
        RtuDispatcher(const RtuDispatcher &) = delete;
        RtuDispatcher &operator=(const RtuDispatcher &) = delete;
        void send(const Request &request, double response_timeout, uint64_t token,
                  Deadline execution_deadline = Deadline::max());
        void serve(const Publish &publish);
        void stop();

      private:
        struct Impl;
        std::unique_ptr<Impl> impl_;
    };
} // namespace linkerbot::modbus

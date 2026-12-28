#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <future>
#include <limits>
#include <linkerbot/modbus/dispatcher.hpp>
#include <utility>

#include "rtu_test_stream.hpp"

using namespace linkerbot;
using namespace linkerbot::modbus;
using namespace linkerbot::test_support;
using namespace std::chrono_literals;
namespace {
    const Request kRead{1, 3, 0x100, 2, {}};
    void await_writes(const std::shared_ptr<RtuWire> &wire) {
        std::unique_lock<std::mutex> lock(wire->mutex);
        REQUIRE(wire->changed.wait_for(lock, 1s, [&] { return wire->writes > 0; }));
    }

    // Exercise shutdown and driver faults at the actual I/O boundaries.
    // The sender checks for stale input, the receive loop handles everything else.
    struct DispatchStream final : serial::ByteStream {
        const std::thread::id kSender = std::this_thread::get_id();
        std::function<size_t(size_t)> preflight = [](size_t) { return 0; };
        std::function<size_t(size_t)> receive = [](size_t) { return 0; };
        std::function<size_t(size_t)> write = [](size_t size) { return size; };
        std::atomic<unsigned> writes{0};

        size_t read_some(uint8_t *data, size_t capacity, Deadline, CancellationToken) override {
            if (capacity != 0) {
                data[0] = 0x7e;
            }
            return std::this_thread::get_id() == kSender ? preflight(capacity) : receive(capacity);
        }
        size_t write_some(const uint8_t *, size_t size, Deadline, CancellationToken) override {
            ++writes;
            return write(size);
        }
        void drain_output_until(Deadline, CancellationToken) override {}
        void cancel() noexcept override {}
        void close() override {}
    };

    struct Receiver {
        RtuDispatcher &bus;
        unsigned published = 0;
        std::future<void> done;
        explicit Receiver(RtuDispatcher &dispatcher) : bus(dispatcher) {
            done = std::async(std::launch::async, [this] {
                bus.serve([this](uint64_t, const auto &) { ++published; });
            });
        }
        ~Receiver() {
            bus.stop();
            if (done.valid()) {
                done.wait();
            }
        }
    };
} // namespace

TEST_CASE("Async RTU validates timing and cannot wrap a long guard into early transmission",
          "[modbus][dispatcher]") {
    const auto config = rtu_config().serial;
    REQUIRE_THROWS_AS(RtuSchedule(config, 0), std::invalid_argument);
    REQUIRE_THROWS_AS(RtuSchedule(config, 1, {}, -1), std::invalid_argument);
    REQUIRE_THROWS_AS(RtuSchedule(config, std::numeric_limits<double>::infinity()),
                      std::invalid_argument);
    DispatchStream stream;
    RtuSchedule line(config, std::numeric_limits<double>::max());
    RtuDispatcher bus(stream, line, 0.1, 0.03);
    REQUIRE_THROWS_AS(bus.serve({}), std::logic_error);
    Receiver reader(bus);
    REQUIRE_THROWS_AS(bus.send(kRead, 0, 1), std::invalid_argument);
    REQUIRE_THROWS_AS(bus.send(kRead, 1, 2), AdmissionTimeout);
    REQUIRE(stream.writes == 0);
}

TEST_CASE("Async RTU quarantines late traffic and suppresses idle callbacks during stop",
          "[modbus][dispatcher]") {
    DispatchStream stream;
    RtuSchedule line(rtu_config().serial, 1);
    RtuDispatcher bus(stream, line, 0.1, 0.5);
    unsigned reads = 0;
    stream.receive = [&](size_t) {
        if (++reads == 1) {
            return 1;
        }
        bus.stop();
        return 0;
    };
    Receiver reader(bus);
    REQUIRE(reader.done.wait_for(1s) == std::future_status::ready);
    reader.done.get();
    REQUIRE(reads == 2);
    REQUIRE(reader.published == 0);
    REQUIRE_THROWS_AS(bus.send(kRead, 0.1, 1), serial::ClosedError);
}

TEST_CASE("Async RTU releases an unsent reservation when the preflight deadline expires",
          "[modbus][dispatcher][deadline]") {
    DispatchStream stream;
    RtuSchedule line(rtu_config().serial, 0.001);
    RtuDispatcher bus(stream, line, 0.1, 0.5);
    const bool stale = GENERATE(false, true);
    CAPTURE(stale);
    const auto deadline = transport::Clock::now() + 50ms;
    stream.preflight = [&](size_t) {
        std::this_thread::sleep_until(deadline);
        return stale ? 1 : 0;
    };
    Receiver reader(bus);
    REQUIRE_THROWS_AS(bus.send(kRead, 0.1, 1, deadline), AdmissionTimeout);
    REQUIRE(stream.writes == 0);
    stream.preflight = [](size_t) { return 0; };
    bus.send(kRead, 0.1, 2);
    REQUIRE(stream.writes == 1);
}

TEST_CASE("Async RTU waits a full frame gap from the last preflight byte",
          "[modbus][dispatcher][regression]") {
    DispatchStream stream;
    RtuSchedule line(rtu_config().serial, 0.001, 0.008);
    RtuDispatcher bus(stream, line, 0.1, 0.5);
    Deadline stale;
    Deadline written;
    unsigned reads = 0;
    stream.preflight = [&](size_t) {
        if (++reads > 2) {
            return 0;
        }
        stale = transport::Clock::now();
        return 1;
    };
    stream.write = [&](size_t count) {
        written = transport::Clock::now();
        return count;
    };
    Receiver reader(bus);
    bus.send(kRead, 0.1, 1);
    REQUIRE(reads >= 3);
    REQUIRE(written - stale >= 8ms);
}

TEST_CASE("Async RTU refuses a stale preflight without enough budget for silence",
          "[modbus][dispatcher][regression]") {
    DispatchStream stream;
    RtuSchedule line(rtu_config().serial, 0.001, 0.2);
    RtuDispatcher bus(stream, line, 0.1, 0.5);
    bool stale = true;
    stream.preflight = [&](size_t) { return std::exchange(stale, false) ? 1 : 0; };
    Receiver reader(bus);
    REQUIRE_THROWS_AS(bus.send(kRead, 0.1, 1, transport::Clock::now() + 100ms), AdmissionTimeout);
    REQUIRE_FALSE(stale);
    REQUIRE(stream.writes == 0);
}

TEST_CASE("Stopping the RTU dispatcher during preflight prevents the reserved write",
          "[modbus][dispatcher]") {
    DispatchStream stream;
    RtuSchedule line(rtu_config().serial, 0.001);
    RtuDispatcher bus(stream, line, 0.1, 0.5);
    stream.preflight = [&](size_t) {
        bus.stop();
        return 0;
    };
    Receiver reader(bus);
    REQUIRE_THROWS_AS(bus.send(kRead, 0.1, 1), serial::ClosedError);
    REQUIRE(reader.done.wait_for(1s) == std::future_status::ready);
    reader.done.get();
    CHECK(stream.writes == 0);
    CHECK(reader.published == 0);
}

TEST_CASE("Async RTU stops after ambiguous adapter failures without replay",
          "[modbus][dispatcher]") {
    DispatchStream stream;
    RtuSchedule line(rtu_config().serial, 0.001);
    RtuDispatcher bus(stream, line, 0.1, 0.5);
    Receiver reader(bus);
    SECTION("overlong stale input") {
        stream.preflight = [](size_t capacity) { return capacity + 1; };
        REQUIRE_THROWS_AS(bus.send(kRead, 0.1, 1), ProtocolError);
        REQUIRE(stream.writes == 0);
    }
    SECTION("input never goes idle") {
        stream.preflight = [](size_t) {
            std::this_thread::sleep_for(15ms);
            return 1;
        };
        REQUIRE_THROWS_AS(bus.send(kRead, 0.1, 1), serial::TimeoutError);
        REQUIRE(stream.writes == 0);
    }
    SECTION("zero write") {
        stream.write = [](size_t) { return 0; };
        REQUIRE_THROWS_AS(bus.send(kRead, 0.1, 1), serial::IOError);
        REQUIRE(stream.writes == 1);
    }
    SECTION("driver stops before reporting a write failure") {
        stream.write = [&](size_t size) {
            bus.stop();
            return size + 1;
        };
        REQUIRE_THROWS_AS(bus.send(kRead, 0.1, 1), serial::IOError);
        REQUIRE(stream.writes == 1);
    }
    SECTION("shutdown while transmitting") {
        stream.write = [&](size_t size) {
            bus.stop();
            return size;
        };
        REQUIRE_THROWS_AS(bus.send(kRead, 0.1, 1), serial::ClosedError);
        REQUIRE(stream.writes == 1);
    }
    REQUIRE(reader.done.wait_for(1s) == std::future_status::ready);
    reader.done.get();
    REQUIRE(reader.published == 0);
    REQUIRE_THROWS_AS(bus.send(kRead, 0.1, 2), serial::ClosedError);
}

TEST_CASE("Async RTU suppresses replies after driver failure or close during receive",
          "[modbus][dispatcher]") {
    DispatchStream stream;
    RtuSchedule line(rtu_config().serial, 0.001);
    RtuDispatcher bus(stream, line, 0.1, 0.5);
    const bool closing = GENERATE(false, true);
    CAPTURE(closing);
    std::promise<void> sent;
    auto submitted = sent.get_future();
    stream.receive = [&](size_t capacity) -> size_t {
        if (stream.writes == 0) {
            return 0;
        }
        submitted.wait_for(1s);
        if (!closing) {
            return capacity + 1;
        }
        bus.stop();
        return 0;
    };
    Receiver reader(bus);
    bus.send(kRead, 0.5, 1);
    sent.set_value();
    REQUIRE(reader.done.wait_for(1s) == std::future_status::ready);
    if (closing) {
        REQUIRE_NOTHROW(reader.done.get());
    } else {
        REQUIRE_THROWS_AS(reader.done.get(), ProtocolError);
    }
    REQUIRE(reader.published == 0);
    REQUIRE_THROWS_AS(bus.send(kRead, 0.1, 2), serial::ClosedError);
}

TEST_CASE("Async RTU preserves request identity across fragments and callback delays",
          "[modbus][dispatcher]") {
    auto wire = std::make_shared<RtuWire>();
    wire->read_chunk = 1;
    wire->write_chunk = 2;
    wire->reply = normal_reply;
    RtuStream port(wire);
    auto config = rtu_config().serial;
    config.baud_rate = 9600;
    RtuSchedule line(config, 0.005);
    REQUIRE(line.inter_frame_s() == 3.5 * 11 / 9600);
    REQUIRE_THROWS_AS(RtuSchedule(config, 0.005, 0.001), std::invalid_argument);
    RtuDispatcher bus(port, line, 0.1, 0.05);
    REQUIRE_THROWS_AS(RtuDispatcher(port, line, 0.1, 0.05), std::logic_error);
    std::promise<void> entered;
    std::promise<void> release;
    auto wait = release.get_future();
    std::optional<RtuReply> result;
    uint64_t received = 0;
    auto worker = std::async(std::launch::async, [&] {
        bus.serve([&](uint64_t token, const std::optional<RtuReply> &reply) {
            received = token;
            result = reply;
            entered.set_value();
            wait.wait_for(1s);
            bus.stop();
        });
    });
    try {
        bus.send(kRead, 0.5, 42);
        // The fake slave responds only after the test explicitly drains TX.
        port.drain_output_until(transport::Clock::now() + 1s, {});
        REQUIRE(entered.get_future().wait_for(1s) == std::future_status::ready);
        // A blocked subscriber cannot let another request hit the wire with
        // no receive loop available to observe its reply.
        REQUIRE_THROWS_AS(bus.send(kRead, 0.1, 43), AdmissionTimeout);
    } catch (...) {
        release.set_value();
        bus.stop();
        throw;
    }
    release.set_value();
    worker.get();
    REQUIRE(wire->sent == encode_request(kRead));
    REQUIRE(received == 42);
    if (result) {
        REQUIRE(result->registers == std::vector<uint16_t>{0x1230, 0x1231});
    } else {
        FAIL("The fragmented reply timed out");
    }
    REQUIRE_THROWS_AS(bus.send(kRead, 0.1, 44), serial::ClosedError);
}

TEST_CASE("Async RTU timeout releases a unit without replaying its request",
          "[modbus][dispatcher]") {
    auto wire = std::make_shared<RtuWire>();
    RtuStream port(wire);
    RtuSchedule line(rtu_config().serial, 0.005);
    RtuDispatcher bus(port, line, 0.1, 0.5);
    std::vector<uint64_t> expired;
    std::promise<void> last_response;
    auto worker = std::async(std::launch::async, [&] {
        bus.serve([&](uint64_t token, const std::optional<RtuReply> &reply) {
            if (!reply) {
                expired.push_back(token);
            }
            if (token == 2) {
                last_response.set_value();
            }
        });
    });
    const Request write{2, 6, 0x100, 1, {0x1234}};
    try {
        bus.send(write, 0.01, 1);
        bus.send(kRead, 0.01, 2);
        // A coarse scheduler may deliver the timeout before send() returns.
        // Stop from the sender only after both operations have completed.
        REQUIRE(last_response.get_future().wait_for(1s) == std::future_status::ready);
    } catch (...) {
        bus.stop();
        throw;
    }
    bus.stop();
    worker.get();
    auto expected = encode_request(write);
    const auto read = encode_request(kRead);
    expected.insert(expected.end(), read.begin(), read.end());
    REQUIRE(wire->sent == expected);
    REQUIRE(expired == std::vector<uint64_t>{1, 2});
}

TEST_CASE("Async RTU preserves the full late-response guard when a round expires",
          "[modbus][dispatcher][deadline]") {
    auto wire = std::make_shared<RtuWire>();
    RtuStream port(wire);
    constexpr auto guard = 5ms;
    constexpr auto device_timeout = 400ms;
    RtuSchedule line(rtu_config().serial, std::chrono::duration<double>(guard).count());
    RtuDispatcher bus(port, line, 0.1, 0.5);
    std::promise<std::pair<bool, Deadline>> expired;
    auto completion = expired.get_future();
    auto worker = std::async(std::launch::async, [&] {
        bus.serve([&](uint64_t token, const std::optional<RtuReply> &reply) {
            if (token == 1) {
                expired.set_value({!reply, transport::Clock::now()});
            }
        });
    });
    try {
        // Admission includes starting the reader and draining the port. Several
        // short idle waits can span whole scheduler ticks on Windows.
        const auto start = transport::Clock::now();
        const auto round_deadline = start + 200ms;
        bus.send(kRead, std::chrono::duration<double>(device_timeout).count(), 1, round_deadline);
        REQUIRE(completion.wait_until(start + device_timeout) == std::future_status::ready);
        const auto [timed_out, published_at] = completion.get();
        REQUIRE(timed_out);
        REQUIRE(published_at >= round_deadline);
        REQUIRE(published_at <= round_deadline + 60ms);
        // The caller is finished, but a wire reply can still arrive within
        // its ordinary response window. No other request may claim it.
        const auto retry_deadline = transport::Clock::now() + 55ms;
        REQUIRE(retry_deadline < start + device_timeout);
        REQUIRE_THROWS_AS(bus.send(kRead, 0.05, 2, retry_deadline), AdmissionTimeout);
        bus.send(kRead, 0.02, 3);
        REQUIRE(transport::Clock::now() >= start + device_timeout + guard);
    } catch (...) {
        bus.stop();
        throw;
    }
    bus.stop();
    worker.get();
    const auto packet = encode_request(kRead);
    auto expected = packet;
    expected.insert(expected.end(), packet.begin(), packet.end());
    REQUIRE(wire->sent == expected);
}

TEST_CASE("RTU Client reads and writes through fragmented byte streams", "[modbus][session]") {
    auto wire = std::make_shared<RtuWire>();
    wire->read_chunk = 1;
    wire->write_chunk = 2;
    wire->reply = normal_reply;
    auto session = make_session(wire);
    Client client(session, 1);
    REQUIRE(client.read_holding_registers(0x100, 2, options()) ==
            std::vector<uint16_t>{0x1230, 0x1231});
    REQUIRE(client.read_input_registers(0x100, 1, options()) == std::vector<uint16_t>{0x1230});
    const auto single = client.write_single_register(0x100, 0xabcd, options());
    REQUIRE(single.outcome == Outcome::kResponse);
    REQUIRE(single.request_dispatched);
    REQUIRE_FALSE(single.delivery_uncertain);
    REQUIRE(single.bytes_sent == 8);
    REQUIRE(single.completed_at >= single.accepted_at);
    REQUIRE_NOTHROW(single.rethrow_if_error());
    REQUIRE(client.write_multiple_registers(0x100, {1, 0xabcd}, options()).outcome ==
            Outcome::kResponse);
    REQUIRE(session->health().transactions == 4);
    REQUIRE_FALSE(session->health().faulted);
    REQUIRE_THROWS_AS(Client(nullptr, 1), std::invalid_argument);
    REQUIRE_THROWS_AS(Client(session, 0), std::invalid_argument);
    REQUIRE_THROWS_AS(client.write_multiple_registers(0, {}, options()), std::invalid_argument);
    REQUIRE_THROWS_AS(client.write_multiple_registers(0, std::vector<uint16_t>(124), options()),
                      std::invalid_argument);
    REQUIRE_NOTHROW(session->close());
    REQUIRE_NOTHROW(session->close());
    REQUIRE_THROWS_AS(session->transact(kRead, options()), serial::ClosedError);
    REQUIRE_THROWS_AS(session->recover(1), serial::ClosedError);
}
TEST_CASE("RTU factory and admission validation do not write bytes", "[modbus][session]") {
    auto config = rtu_config();
    config.queue_capacity = 0;
    REQUIRE_THROWS_AS(make_session(std::make_shared<RtuWire>(), config), std::invalid_argument);
    config = rtu_config();
    config.late_response_guard = 0ns;
    REQUIRE_THROWS_AS(make_session(std::make_shared<RtuWire>(), config), std::invalid_argument);
    REQUIRE_THROWS_AS(RtuSession::create(rtu_config(), {}), std::invalid_argument);
    REQUIRE_THROWS_AS(
        RtuSession::create(
            rtu_config(),
            [](const serial::Config &) -> std::unique_ptr<serial::ByteStream> { return nullptr; }),
        std::invalid_argument);
    auto wire = std::make_shared<RtuWire>();
    auto session = make_session(wire);
    REQUIRE_THROWS_AS(session->transact(kRead, {}), std::invalid_argument);
    REQUIRE_THROWS_AS(session->transact(kRead, options(-1ms)), serial::TimeoutError);
    auto limits = options();
    limits.response_timeout = 0ms;
    REQUIRE_THROWS_AS(session->transact(kRead, limits), std::invalid_argument);
    limits.response_timeout.reset();
    limits.acquire_timeout = -1ns;
    REQUIRE_THROWS_AS(session->transact(kRead, limits), std::invalid_argument);
    limits.acquire_timeout.reset();
    limits.send_timeout = 0ns;
    REQUIRE_THROWS_AS(session->transact(kRead, limits), std::invalid_argument);
    transport::CancellationSource cancellation;
    cancellation.cancel();
    limits = options();
    limits.cancellation = cancellation.token();
    REQUIRE_THROWS_AS(session->transact(kRead, limits), transport::CancelledError);
    REQUIRE(session->health().transactions == 0);
    REQUIRE(wire->writes == 0);
}

TEST_CASE("RTU guarded reads reject oversized driver counts before and after dispatch",
          "[modbus][session]") {
    const bool before_dispatch = GENERATE(false, true);
    CAPTURE(before_dispatch);
    auto wire = std::make_shared<RtuWire>();
    wire->oversized_read = true;
    wire->reply = normal_reply;
    if (before_dispatch) {
        wire->input.push_back(1);
    }
    auto config = rtu_config();
    config.late_response_guard = 5ms;
    auto session = make_session(wire, config);
    const auto result = session->transact(kRead, options());
    REQUIRE_THROWS_AS(result.rethrow_if_error(), ProtocolError);
    REQUIRE(result.request_dispatched == !before_dispatch);
    REQUIRE(result.delivery_uncertain == !before_dispatch);
    REQUIRE(session->health().faulted);
    REQUIRE(wire->writes == (before_dispatch ? 0u : 1u));
}

TEST_CASE("RTU overslept idle reads expire before dispatch and allow a later fragmented reply",
          "[modbus][session][deadline]") {
    auto wire = std::make_shared<RtuWire>();
    wire->idle_wakeup_delay = 30ms;
    wire->read_chunk = 2;
    wire->reply = normal_reply;
    auto config = rtu_config();
    config.late_response_guard = 5ms;
    auto session = make_session(wire, config);
    auto limits = options();
    limits.acquire_timeout = 20ms;
    const auto expired = session->transact(kRead, limits);
    REQUIRE_THROWS_AS(expired.rethrow_if_error(), AdmissionTimeout);
    REQUIRE_FALSE(expired.request_dispatched);
    REQUIRE_FALSE(session->health().faulted);
    REQUIRE(wire->sent.empty());

    wire->idle_wakeup_delay = 0ms;
    limits = options();
    limits.response_timeout = std::chrono::milliseconds::max();
    const auto reply = session->transact(kRead, limits);
    REQUIRE(reply.outcome == Outcome::kResponse);
    REQUIRE(reply.data == Bytes{0x12, 0x30, 0x12, 0x31});
    REQUIRE(wire->sent == encode_request(kRead));
}

TEST_CASE("RTU cancellation inside the replacement factory closes the unclaimed stream",
          "[modbus][session][recovery]") {
    transport::CancellationSource cancel;
    auto original = std::make_shared<RtuWire>();
    auto abandoned = std::make_shared<RtuWire>();
    auto replacement = std::make_shared<RtuWire>();
    int opens = 0;
    auto session = RtuSession::create(rtu_config(), [&](const serial::Config &) {
        if (++opens == 2) {
            cancel.cancel();
            return std::make_unique<RtuStream>(abandoned);
        }
        return std::make_unique<RtuStream>(opens == 1 ? original : replacement);
    });
    REQUIRE_THROWS_AS(session->recover_until(1, transport::Clock::now() + 1s, cancel.token()),
                      transport::CancelledError);
    REQUIRE(original->closed);
    REQUIRE(abandoned->closed);
    REQUIRE(session->health().generation == 1);
    REQUIRE(session->health().faulted);
    REQUIRE_FALSE(session->health().recovering);
    REQUIRE(session->recover(1) == 2);
    REQUIRE_FALSE(replacement->closed);
    REQUIRE(replacement->sent.empty());
}

TEST_CASE("RTU device exceptions preserve the line for the next transaction", "[modbus][session]") {
    auto wire = std::make_shared<RtuWire>();
    wire->reply = [](const Bytes &request) {
        return with_crc({request[0], static_cast<uint8_t>(request[1] | 0x80U), 2});
    };
    auto session = make_session(wire);
    auto result = session->transact(kRead, options());
    REQUIRE(result.outcome == Outcome::kException);
    REQUIRE_FALSE(result.delivery_uncertain);
    REQUIRE_THROWS_AS(result.rethrow_if_error(), ExceptionResponse);
    REQUIRE(session->health().exceptions == 1);
    REQUIRE_FALSE(session->health().faulted);
    wire->reply = normal_reply;
    REQUIRE(session->transact(kRead, options()).outcome == Outcome::kResponse);
}
TEST_CASE("RTU failure after transmission faults the line without retrying", "[modbus][session]") {
    for (int scenario = 0; scenario < 8; ++scenario) {
        INFO("scenario: " << scenario);
        auto wire = std::make_shared<RtuWire>();
        if (scenario == 0) {
            wire->reply = [](const Bytes &) { return Bytes{}; };
        }
        if (scenario == 1) {
            wire->fail_write = true;
        }
        if (scenario == 2) {
            wire->zero_write = true;
        }
        if (scenario == 3) {
            wire->oversized_write = true;
        }
        if (scenario == 4) {
            wire->reply = [](const Bytes &) {
                auto b = with_crc({1, 3, 4, 0, 1, 0, 2});
                b.back() ^= 1;
                return b;
            };
        }
        if (scenario == 5) {
            wire->reply = [](const Bytes &) { return with_crc({2, 3, 4, 0, 1, 0, 2}); };
        }
        if (scenario == 6) {
            wire->reply = [](const Bytes &) { return Bytes{1, 3, 255}; };
        }
        if (scenario == 7) {
            wire->reply = normal_reply;
            wire->oversized_read = true;
        }
        auto session = make_session(wire);
        const auto result = session->transact(kRead, options());
        REQUIRE(result.error);
        REQUIRE(result.delivery_uncertain);
        REQUIRE(session->health().faulted);
        REQUIRE(wire->writes == 1);
        REQUIRE_THROWS_AS(session->transact(kRead, options()), FaultedError);
        REQUIRE_THROWS(result.rethrow_if_error());
        if (scenario == 0) {
            REQUIRE(result.outcome == Outcome::kExpired);
            REQUIRE(session->health().timeouts == 1);
        }
        if (scenario == 4) {
            REQUIRE(session->health().crc_errors == 1);
        }
    }
}
TEST_CASE("RTU rejects stale input and does not consume it as a fresh reply", "[modbus][session]") {
    auto wire = std::make_shared<RtuWire>();
    wire->input.push_back(1);
    auto session = make_session(wire);
    const auto result = session->transact(kRead, options());
    REQUIRE(result.outcome == Outcome::kFailed);
    REQUIRE_FALSE(result.delivery_uncertain);
    REQUIRE(wire->writes == 0);
    REQUIRE(session->health().faulted);
}
TEST_CASE("RTU admission budget includes quiet interval and does not fault an unsent request",
          "[modbus][session]") {
    auto config = rtu_config();
    config.serial.baud_rate = 50; // Keep the quiet interval well above the admission budget.
    auto wire = std::make_shared<RtuWire>();
    auto session = make_session(wire, config);
    const auto result = session->transact(kRead, options(100ms));
    REQUIRE(result.outcome == Outcome::kExpired);
    REQUIRE_FALSE(result.delivery_uncertain);
    REQUIRE_FALSE(session->health().faulted);
    REQUIRE(wire->writes == 0);
}
TEST_CASE("RTU local echo requires an explicit matching adapter profile", "[modbus][session]") {
    auto config = rtu_config();
    config.discard_local_echo = true;
    auto wire = std::make_shared<RtuWire>();
    wire->reply = [](const Bytes &request) {
        auto response = request;
        const auto reply = normal_reply(request);
        response.insert(response.end(), reply.begin(), reply.end());
        return response;
    };
    auto session = make_session(wire, config);
    Client client(session, 1);
    REQUIRE(client.write_single_register(0, 0x1234, options()).outcome == Outcome::kResponse);
    wire->reply = normal_reply;
    const auto result = session->transact(kRead, options());
    REQUIRE(result.error);
    REQUIRE(session->health().faulted);
}
TEST_CASE("A stalled RTU drain consumes only the send budget", "[modbus][session]") {
    auto wire = std::make_shared<RtuWire>();
    wire->block_drain = true;
    auto session = make_session(wire);
    auto limits = options();
    limits.deadline = transport::Clock::now() + 2s;
    limits.send_timeout = 15ms;
    const auto result = session->transact({1, 4, 100, 1, {}}, limits);
    REQUIRE(result.outcome == Outcome::kExpired);
    REQUIRE(result.bytes_sent == 8);
    REQUIRE_FALSE(result.request_dispatched);
    REQUIRE(result.completed_at < limits.deadline - 1s);
    REQUIRE(session->health().faulted);
}

TEST_CASE("RTU guards a late reply before another read of the same shape", "[modbus][session]") {
    auto wire = std::make_shared<RtuWire>();
    auto config = rtu_config();
    config.late_response_guard = 60ms;
    config.inter_frame = 3ms;
    auto session = make_session(wire, config);
    auto read = options();
    read.response_timeout = 10ms;
    const auto missed = session->transact(kRead, read);
    REQUIRE(missed.request_dispatched);
    REQUIRE_THROWS_AS(missed.rethrow_if_error(), ResponseTimeout);
    REQUIRE_FALSE(session->health().faulted);

    // No RTU transaction ID distinguishes an old read of another register.
    const auto late = with_crc({1, 3, 4, 0xde, 0xad, 0xbe, 0xef});
    wire->input.insert(wire->input.end(), late.begin(), late.end());
    wire->reply = normal_reply;
    auto short_wait = options();
    short_wait.acquire_timeout = 1ms; // less than the configured frame gap
    const auto blocked = session->transact(kRead, short_wait);
    REQUIRE_FALSE(blocked.request_dispatched);
    REQUIRE_THROWS_AS(blocked.rethrow_if_error(), AdmissionTimeout);
    REQUIRE(wire->writes == 1);
    const auto result = session->transact(kRead, options());
    REQUIRE(result.data == Bytes{0x12, 0x30, 0x12, 0x31});
    REQUIRE(wire->writes == 2);
    REQUIRE_FALSE(session->health().faulted);
}

TEST_CASE("A short RTU transaction deadline cannot truncate the device reply quarantine",
          "[modbus][session][deadline]") {
    auto wire = std::make_shared<RtuWire>();
    auto config = rtu_config();
    config.late_response_guard = 5ms;
    auto session = make_session(wire, config);
    auto read = options(40ms);
    read.response_timeout = 250ms;
    const auto missed = session->transact(kRead, read);
    REQUIRE_THROWS_AS(missed.rethrow_if_error(), ResponseTimeout);
    REQUIRE(missed.request_dispatched);

    // An RTU read reply does not identify the register. Even after draining
    // stray input, a second register must not be queried in the original window.
    wire->input.push_back(0xff);
    wire->reply = normal_reply;
    auto next = options();
    next.acquire_timeout = 40ms;
    const Request other{1, 3, 0x200, 2, {}};
    const auto blocked = session->transact(other, next);
    REQUIRE_THROWS_AS(blocked.rethrow_if_error(), AdmissionTimeout);
    REQUIRE(wire->writes == 1);
    REQUIRE_FALSE(session->health().faulted);
    const auto result = session->transact(other, options(1s));
    REQUIRE(result.outcome == Outcome::kResponse);
    REQUIRE(result.completed_at >= missed.accepted_at + *read.response_timeout);
    REQUIRE(wire->writes == 2);
}

TEST_CASE("RTU honors an independent queue budget without interrupting the active unit",
          "[modbus][session][concurrency]") {
    auto wire = std::make_shared<RtuWire>();
    auto config = rtu_config();
    config.serial.baud_rate = 9600;
    config.inter_frame = 2ms;
    REQUIRE_THROWS_AS(make_session(wire, config), std::invalid_argument);
    config.inter_frame = std::chrono::ceil<std::chrono::nanoseconds>(
        std::chrono::duration<double>(RtuSchedule(config.serial).inter_frame_s()));
    wire->block_drain = true;
    wire->reply = normal_reply;
    auto session = make_session(wire, config);
    auto active =
        std::async(std::launch::async, [&] { return session->transact(kRead, options(2s)); });
    await_writes(wire);
    auto waiting = options();
    waiting.acquire_timeout = 15ms;
    REQUIRE_THROWS_AS(session->transact({2, 3, 0, 1, {}}, waiting), AdmissionTimeout);
    REQUIRE(session->health().pending == 0);
    {
        const std::lock_guard<std::mutex> lock(wire->mutex);
        wire->block_drain = false;
        wire->changed.notify_all();
    }
    REQUIRE(active.get().outcome == Outcome::kResponse);
    REQUIRE(wire->writes == 1);
}

TEST_CASE("RTU shared units serialize and bound waiting transactions",
          "[modbus][session][concurrency]") {
    auto config = rtu_config();
    config.queue_capacity = 1;
    auto wire = std::make_shared<RtuWire>();
    wire->block_drain = true;
    wire->reply = normal_reply;
    auto session = make_session(wire, config);
    auto first =
        std::async(std::launch::async, [&] { return session->transact(kRead, options(2s)); });
    await_writes(wire);
    auto second = std::async(std::launch::async,
                             [&] { return session->transact({2, 3, 0, 1, {}}, options(1s)); });
    const auto wait = transport::Clock::now() + 1s;
    while (session->health().pending != 1 && transport::Clock::now() < wait) {
        std::this_thread::yield();
    }
    const auto pending = session->health().pending;
    bool full = false;
    try {
        (void)session->transact(kRead, options());
    } catch (const QueueFullError &) {
        full = true;
    }
    {
        const std::lock_guard<std::mutex> lock(wire->mutex);
        wire->block_drain = false;
        wire->changed.notify_all();
    }
    REQUIRE(first.get().outcome == Outcome::kResponse);
    REQUIRE(second.get().outcome == Outcome::kResponse);
    REQUIRE(pending == 1);
    REQUIRE(full);
    REQUIRE(wire->sent.size() == 16);
    REQUIRE(wire->sent[0] == 1);
    REQUIRE(wire->sent[8] == 2);
}
TEST_CASE("RTU queued cancellation and timeout never send the queued request",
          "[modbus][session][concurrency]") {
    auto wire = std::make_shared<RtuWire>();
    wire->block_drain = true;
    wire->reply = normal_reply;
    auto session = make_session(wire);
    auto first =
        std::async(std::launch::async, [&] { return session->transact(kRead, options(2s)); });
    await_writes(wire);
    REQUIRE_THROWS_AS(session->transact(kRead, options(5ms)), serial::TimeoutError);
    transport::CancellationSource cancellation;
    auto queued = std::async(std::launch::async, [&] {
        try {
            auto limits = options(1s);
            limits.cancellation = cancellation.token();
            (void)session->transact(kRead, limits);
        } catch (const transport::CancelledError &) {
            return true;
        }
        return false;
    });
    cancellation.cancel();
    REQUIRE(queued.get());
    {
        const std::lock_guard<std::mutex> lock(wire->mutex);
        wire->block_drain = false;
        wire->changed.notify_all();
    }
    REQUIRE(first.get().outcome == Outcome::kResponse);
    REQUIRE(wire->writes == 1);
}
TEST_CASE("RTU active cancellation records uncertain delivery and requires recovery",
          "[modbus][session][concurrency]") {
    auto wire = std::make_shared<RtuWire>();
    wire->block_drain = true;
    auto session = make_session(wire);
    transport::CancellationSource cancellation;
    auto active = std::async(std::launch::async, [&] {
        auto limits = options(1s);
        limits.cancellation = cancellation.token();
        return session->transact(kRead, limits);
    });
    await_writes(wire);
    cancellation.cancel();
    const auto result = active.get();
    REQUIRE(result.outcome == Outcome::kCancelled);
    REQUIRE(result.delivery_uncertain);
    REQUIRE(session->health().faulted);
    REQUIRE(wire->writes == 1);
}
TEST_CASE("RTU close wakes active and waiting operations", "[modbus][session][concurrency]") {
    auto wire = std::make_shared<RtuWire>();
    wire->block_drain = true;
    auto session = make_session(wire);
    auto active =
        std::async(std::launch::async, [&] { return session->transact(kRead, options(2s)); });
    await_writes(wire);
    auto queued = std::async(std::launch::async, [&] {
        try {
            (void)session->transact(kRead, options(2s));
        } catch (const serial::ClosedError &) {
            return true;
        }
        return false;
    });
    session->close();
    REQUIRE(active.get().error);
    REQUIRE(queued.get());
    REQUIRE_FALSE(session->health().open);
}
TEST_CASE("RTU recovery advances generation without replay and leaves failures faulted",
          "[modbus][session][concurrency]") {
    auto old = std::make_shared<RtuWire>();
    old->fail_write = true;
    auto next = std::make_shared<RtuWire>();
    next->reply = normal_reply;
    std::atomic<unsigned> calls{0};
    auto session = RtuSession::create(
        rtu_config(), [&](const serial::Config &) -> std::unique_ptr<serial::ByteStream> {
            const auto call = ++calls;
            if (call == 3) {
                throw serial::IOError("reopen failed");
            }
            if (call == 4) {
                return nullptr;
            }
            return std::make_unique<RtuStream>(call == 1 ? old : next);
        });
    const auto failed = session->transact(kRead, options());
    REQUIRE(failed.error);
    REQUIRE(failed.delivery_uncertain);
    REQUIRE(old->writes == 1);
    REQUIRE(session->recover(1) == 2);
    REQUIRE(old->closed);
    REQUIRE(next->writes == 0);
    REQUIRE(session->recover(1) == 2);
    REQUIRE(calls == 2);
    REQUIRE(session->transact(kRead, options()).outcome == Outcome::kResponse);
    REQUIRE_THROWS_AS(session->recover(2), serial::IOError);
    REQUIRE(session->health().faulted);
    REQUIRE_FALSE(session->health().recovering);
    REQUIRE_THROWS_AS(session->recover(2), std::invalid_argument);
    auto replacement = std::make_shared<RtuWire>();
    replacement->reply = normal_reply;
    // The next stream must be newly opened rather than reuse a cancelled stream.
    next = replacement;
    REQUIRE(session->recover(2) == 3);
    REQUIRE(session->health().recoveries == 2);
    REQUIRE(session->transact(kRead, options()).generation == 3);
}
TEST_CASE("RTU lifecycle calls from backend callbacks reject reentry", "[modbus][session]") {
    auto wire = std::make_shared<RtuWire>();
    auto session = make_session(wire);
    wire->reply = [&](const Bytes &request) {
        REQUIRE_THROWS_AS(session->close(), std::logic_error);
        REQUIRE_THROWS_AS(session->recover(1), std::logic_error);
        return normal_reply(request);
    };
    REQUIRE(session->transact(kRead, options()).outcome == Outcome::kResponse);
}

TEST_CASE("RTU recovery cancels active work and invalidates queued units together",
          "[modbus][session][concurrency]") {
    auto old = std::make_shared<RtuWire>();
    old->block_drain = true;
    auto next = std::make_shared<RtuWire>();
    next->reply = normal_reply;
    unsigned opens = 0;
    auto session = RtuSession::create(rtu_config(), [&](const serial::Config &) {
        return std::make_unique<RtuStream>(++opens == 1 ? old : next);
    });
    auto active =
        std::async(std::launch::async, [&] { return session->transact(kRead, options(2s)); });
    await_writes(old);
    auto queued = std::async(std::launch::async, [&] {
        try {
            (void)session->transact({2, 3, 0, 1, {}}, options(2s));
        } catch (const FaultedError &) {
            return true;
        }
        return false;
    });
    const auto end = transport::Clock::now() + 1s;
    while (session->health().pending == 0 && transport::Clock::now() < end) {
        std::this_thread::yield();
    }
    const auto generation = session->recover(1);
    REQUIRE(active.get().delivery_uncertain);
    REQUIRE(queued.get());
    REQUIRE(generation == 2);
    REQUIRE(old->writes == 1);
    REQUIRE(next->writes == 0);
    REQUIRE(session->transact(kRead, options()).outcome == Outcome::kResponse);
}
TEST_CASE("RTU concurrent recovery callers reuse a completed generation",
          "[modbus][session][concurrency]") {
    std::atomic<unsigned> opens{0};
    auto session = RtuSession::create(rtu_config(), [&](const serial::Config &) {
        ++opens;
        auto wire = std::make_shared<RtuWire>();
        wire->reply = normal_reply;
        return std::make_unique<RtuStream>(wire);
    });
    auto first = std::async(std::launch::async, [&] { return session->recover(1); });
    auto second = std::async(std::launch::async, [&] { return session->recover(1); });
    REQUIRE(first.get() == 2);
    REQUIRE(second.get() == 2);
    REQUIRE(opens == 2);
}

TEST_CASE("RTU recovery timeout or cancellation leaves a busy stream faulted and retryable",
          "[modbus][session][concurrency][deadline]") {
    auto old = std::make_shared<RtuWire>();
    auto next = std::make_shared<RtuWire>();
    next->reply = normal_reply;
    std::promise<void> entered;
    std::promise<void> release;
    auto released = release.get_future();
    old->reply = [&](const Bytes &request) {
        entered.set_value();
        (void)released.wait_for(1s);
        return normal_reply(request);
    };
    unsigned opens = 0;
    auto session = RtuSession::create(rtu_config(), [&](const serial::Config &) {
        return std::make_unique<RtuStream>(++opens == 1 ? old : next);
    });
    auto active =
        std::async(std::launch::async, [&] { return session->transact(kRead, options(2s)); });
    REQUIRE(entered.get_future().wait_for(1s) == std::future_status::ready);
    SECTION("deadline while draining") {
        REQUIRE_THROWS_AS(session->recover_until(1, transport::Clock::now() + 30ms),
                          serial::TimeoutError);
    }
    SECTION("cancel while draining") {
        transport::CancellationSource cancellation;
        auto pending = std::async(std::launch::async, [&] {
            return session->recover_until(1, transport::Clock::now() + 500ms, cancellation.token());
        });
        {
            std::unique_lock lock(old->mutex);
            REQUIRE(old->changed.wait_for(lock, 300ms, [&] { return old->cancelled; }));
        }
        REQUIRE_THROWS_AS(session->recover_until(1, transport::Clock::now() + 15ms),
                          serial::TimeoutError);
        cancellation.cancel();
        REQUIRE_THROWS_AS(pending.get(), transport::CancelledError);
    }
    const auto faulted = session->health();
    REQUIRE(faulted.faulted);
    REQUIRE_FALSE(faulted.recovering);
    REQUIRE(faulted.generation == 1);
    REQUIRE(opens == 1);
    REQUIRE_FALSE(old->closed);
    release.set_value();
    const auto interrupted = active.get();
    REQUIRE(interrupted.delivery_uncertain);
    REQUIRE(interrupted.data.empty());
    REQUIRE_THROWS_AS(interrupted.rethrow_if_error(), serial::ClosedError);
    REQUIRE(session->recover_until(1, transport::Clock::now() + 500ms) == 2);
    REQUIRE(old->closed);
    REQUIRE(opens == 2);
    REQUIRE(next->writes == 0);
    REQUIRE(session->transact(kRead, options()).outcome == Outcome::kResponse);
}
TEST_CASE("RTU does not publish a device exception from an invalidated session",
          "[modbus][session][concurrency][deadline]") {
    auto wire = std::make_shared<RtuWire>();
    std::promise<void> entered;
    std::promise<void> release;
    auto released = release.get_future();
    wire->reply = [&](const Bytes &request) {
        entered.set_value();
        (void)released.wait_for(1s);
        return with_crc({request[0], static_cast<uint8_t>(request[1] | 0x80U), 2});
    };
    auto session = make_session(wire);
    auto active =
        std::async(std::launch::async, [&] { return session->transact(kRead, options(2s)); });
    REQUIRE(entered.get_future().wait_for(1s) == std::future_status::ready);
    REQUIRE_THROWS_AS(session->recover_until(1, transport::Clock::now() + 30ms),
                      serial::TimeoutError);
    release.set_value();
    const auto interrupted = active.get();
    REQUIRE(interrupted.outcome == Outcome::kFailed);
    REQUIRE(interrupted.delivery_uncertain);
    REQUIRE_THROWS_AS(interrupted.rethrow_if_error(), serial::ClosedError);
    REQUIRE(session->health().exceptions == 0);
}

TEST_CASE("RTU truncated and mismatched frames never become successful transactions",
          "[modbus][session]") {
    for (const auto &response :
         std::vector<Bytes>{Bytes{1, 3, 4}, with_crc({1, 4, 4, 0, 1, 0, 2}),
                            with_crc({1, 3, 2, 0, 1}), with_crc({1, 0x83, 0})}) {
        INFO("response length: " << response.size());
        auto wire = std::make_shared<RtuWire>();
        wire->idle_wakeup_delay = 30ms;
        wire->reply = [response](const Bytes &) { return response; };
        auto session = make_session(wire);
        const auto result = session->transact(kRead, options());
        INFO("bytes sent: " << result.bytes_sent << ", dispatched: " << result.request_dispatched
                            << ", uncertain: " << result.delivery_uncertain);
        REQUIRE(result.request_dispatched);
        REQUIRE(result.bytes_sent == 8);
        REQUIRE(result.error);
        REQUIRE(result.delivery_uncertain);
        REQUIRE(session->health().faulted);
        REQUIRE(wire->writes == 1);
    }
}

TEST_CASE("RTU a completed reply cannot publish success after close begins") {
    auto wire = std::make_shared<RtuWire>();
    std::promise<void> replying;
    wire->reply = [&](const modbus::Bytes &request) {
        replying.set_value();
        std::unique_lock<std::mutex> lock(wire->mutex);
        if (!wire->changed.wait_for(lock, 1s, [&] { return wire->cancelled; })) {
            throw std::runtime_error("close did not reach cancellation");
        }
        return normal_reply(request);
    };
    auto session = make_session(wire);
    auto transaction = std::async(std::launch::async,
                                  [&] { return session->transact({1, 3, 0, 1, {}}, options(2s)); });
    replying.get_future().wait();
    session->close();
    const auto result = transaction.get();
    REQUIRE(result.outcome == modbus::Outcome::kFailed);
    REQUIRE(result.delivery_uncertain);
    REQUIRE_THROWS_AS(result.rethrow_if_error(), serial::ClosedError);
}
class CloseFailureStream final : public serial::ByteStream {
  public:
    size_t read_some(uint8_t *, size_t, transport::Deadline,
                     transport::CancellationToken) override {
        return 0;
    }
    size_t write_some(const uint8_t *, size_t size, transport::Deadline,
                      transport::CancellationToken) override {
        return size;
    }
    void drain_output_until(transport::Deadline, transport::CancellationToken) override {}
    void cancel() noexcept override {}
    void close() override {
        throw serial::IOError("injected cleanup failure");
    }
};
TEST_CASE("RTU explicit close reports failure and destruction does not terminate") {
    auto session = modbus::RtuSession::create(rtu_config(), [](const serial::Config &) {
        return std::make_unique<CloseFailureStream>();
    });
    REQUIRE_THROWS_AS(session->close(), serial::IOError);
    REQUIRE_FALSE(session->health().open);
    REQUIRE_NOTHROW(session.reset());
}

namespace {
    class HealthObserverStream final : public serial::ByteStream {
      public:
        std::weak_ptr<RtuSession> owner;
        uint64_t *generation_on_release = nullptr;
        ~HealthObserverStream() override {
            if (generation_on_release != nullptr) {
                if (auto session = owner.lock()) {
                    *generation_on_release = session->health().generation;
                }
            }
        }
        bool observed = false;
        size_t read_some(uint8_t *, size_t, transport::Deadline,
                         transport::CancellationToken) override {
            return 0;
        }
        size_t write_some(const uint8_t *, size_t size, transport::Deadline,
                          transport::CancellationToken) override {
            return size;
        }
        void drain_output_until(transport::Deadline, transport::CancellationToken) override {}
        void cancel() noexcept override {
            if (auto session = owner.lock()) {
                (void)session->health();
                observed = true;
            }
        }
        void close() override {}
    };
} // namespace
TEST_CASE("RTU cancellation permits backend health diagnostics", "[modbus][regression]") {
    uint64_t generation_on_release = 0;
    HealthObserverStream *backend = nullptr;
    auto session = RtuSession::create(rtu_config(), [&](const serial::Config &) {
        auto stream = std::make_unique<HealthObserverStream>();
        backend = stream.get();
        return stream;
    });
    backend->owner = session;
    SECTION("close") {
        session->close();
        REQUIRE(backend->observed);
        REQUIRE_FALSE(session->health().open);
    }
    SECTION("recover") {
        backend->generation_on_release = &generation_on_release;
        const auto generation = session->recover(session->health().generation);
        REQUIRE(generation_on_release == generation);
        backend->owner = session;
        session->close();
        REQUIRE(backend->observed);
        REQUIRE(generation == 2);
    }
}

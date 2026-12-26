#include <catch2/catch_test_macros.hpp>
#include <linkerbot/can/fake_transport.hpp>
#include <linkerbot/transport/transaction_cycle.hpp>

#include "optional_value.hpp"
#include <future>

using namespace std::chrono_literals;
using namespace linkerbot;
using namespace linkerbot::transport::cycle;

namespace {
    can::Message packet(uint8_t value) {
        can::Message message;
        message.id = 0x28;
        message.dlc = 1;
        message.data[0] = value;
        return message;
    }

    Stage send_byte(uint8_t value) {
        Stage stage;
        stage.batch.frames.push_back(packet(value));
        return stage;
    }

    Stage range_read(uint8_t value) {
        auto stage = send_byte(value);
        stage.timeout = 1s;
        stage.consume = [](const can::Message &message, Decoded *,
                           std::optional<EncodedReply> &out) {
            out.emplace(message.id, std::string(1, static_cast<char>(message.data[0])));
            return Progress::complete;
        };
        return stage;
    }

    struct Transactions {
        can::FakeTransport *bus = nullptr;
        std::shared_ptr<transport::Session> session = [this] {
            auto backend = std::make_unique<can::FakeTransport>();
            bus = backend.get();
            return transport::Session::own(std::move(backend));
        }();
        std::shared_ptr<transport::DeviceSession> device = session->attach_device("hand");
        std::shared_ptr<transport::RouteInbox> inbox = device->subscribe_routes({{0x28, false}});
        TransactionCycle cycle{device, inbox, 0.0001};
        Transactions() {
            bus->on_request(
                0x28, [](const can::Message &frame) { return std::vector<can::Message>{frame}; });
        }
        ~Transactions() {
            bus->release_tx_gate();
            cycle.stop();
            session->close();
        }
        Event next() {
            cycle.wait(2.);
            return test_support::require_value(cycle.take());
        }
    };
} // namespace

TEST_CASE("Cycle stages reject ambiguous masks and preserve unmatched fragments", "[cycle]") {
    Stage stage;
    CHECK_THROWS_AS(stage.validate(), std::invalid_argument);
    stage = send_byte(1);
    stage.matches = {{0x28, false, "a", ""}};
    CHECK_THROWS_AS(stage.validate(), std::invalid_argument);
    stage.matches = {{0x28, false, "\xff", "a"}, {0x28, false, "\xff", "b"}};
    CHECK_THROWS_AS(stage.validate(), std::invalid_argument);
    stage.timeout = 1s;
    stage.guard = -1ms;
    CHECK_THROWS_AS(stage.validate(), std::invalid_argument);
    stage.guard = 0s;
    stage.validate();
    auto unrelated = packet('a');
    unrelated.id++;
    CHECK(stage.accept(unrelated) == Progress::unrelated);
    CHECK(stage.accept(packet('c')) == Progress::unrelated);
    CHECK(stage.accept(packet('b')) == Progress::partial);
    CHECK(stage.accept(packet('a')) == Progress::complete);
    CHECK_THROWS_AS(duration(-1.), std::invalid_argument);
    CHECK(next_command(10ms, 13ms, 5ms, 1ms) == 17ms);
}

TEST_CASE("A paused cycle coalesces commands but retains explicit queries", "[cycle]") {
    Transactions rig;
    auto &cycle = rig.cycle;
    CHECK_THROWS_AS(cycle.set_poll("", 1., {}, false), std::invalid_argument);
    CHECK_THROWS_AS(cycle.command(1, {}, false, 0), std::invalid_argument);
    CHECK_THROWS_AS(cycle.query("", {}), std::invalid_argument);
    CHECK_FALSE(cycle.yield_once({}));
    cycle.set_poll("angles", 60., {}, true);
    cycle.set_poll("angles", 60., {send_byte('a')}, true);
    cycle.query("angles", {send_byte('q')});
    CHECK_THROWS_AS(cycle.query("other", {send_byte('r')}), std::runtime_error);
    REQUIRE(cycle.command(1, {send_byte('x')}, true, 0));
    CHECK_FALSE(cycle.command(2, {send_byte('y')}, true, 12));
    REQUIRE(cycle.command(3, {send_byte('z')}, true, 1));
    CHECK(rig.next().status == "superseded");
    const auto now = std::chrono::duration<double>(Clock::now().time_since_epoch()).count();
    CHECK_FALSE(cycle.yield_once(now + 30));
    REQUIRE(cycle.yield_once({}));
    CHECK(rig.next().status == "dispatched");
    CHECK(rig.next().status == "ok");
    cycle.resume({});
    CHECK_FALSE(cycle.yield_once({}));
    CHECK_THROWS_AS(cycle.discard_pending(), std::logic_error);
    auto event = rig.next();
    while (event.status == "inbound") {
        event = rig.next();
    }
    CHECK(event.key == "angles");
    CHECK(event.token == 1);
    CHECK(event.status == "ok");
    cycle.set_poll("angles", 0, {}, false);
    cycle.pause();
    cycle.discard_pending();
    cycle.stop();
    CHECK_THROWS_AS(cycle.command(4, {send_byte(1)}, false, 0), std::runtime_error);
    cycle.resume({});
}

TEST_CASE("A continuation may use only complete verified ranges", "[cycle]") {
    Transactions rig;
    auto initial = range_read('a');
    initial.initial_delay = 100us;
    initial.prepare = [](auto &batch) { batch.frames.front().data[0] = 'b'; };
    initial.following = [](const auto &ranges) {
        if (ranges.size() != 1 || ranges.front().second != "b") {
            throw std::logic_error("missing initial payload");
        }
        return Plan{range_read('c')};
    };
    std::string status = "failed";
    SECTION("verified response") {
        status = "ok";
    }
    SECTION("reply absent") {
        initial.consume = {};
    }
    SECTION("capacity exceeded") {
        initial.following = [](const auto &) { return Plan(1024); };
    }
    SECTION("malformed continuation") {
        initial.following = [](const auto &) { return Plan(1); };
    }
    rig.cycle.query("sensor", {initial});
    rig.cycle.resume({});
    const auto event = rig.next();
    CHECK(event.expanded);
    REQUIRE(event.status == status);
    if (status == "ok") {
        CHECK(event.sent == 2);
        CHECK(event.replies.empty());
        REQUIRE(event.ranges.size() == 2);
        CHECK(event.ranges.back().second == "c");
    } else {
        CHECK(event.sent == 1);
        CHECK(event.ranges.empty());
    }
}

TEST_CASE("A failed query never publishes partially decoded bytes", "[cycle]") {
    Transactions rig;
    auto stage = send_byte('1');
    stage.timeout = 10ms;
    stage.guard = 100us;
    stage.decoded_result = true;
    stage.consume = [](const auto &, Decoded *decoded, auto &) {
        if (decoded) {
            decoded->raw = "partial";
        }
        return Progress::invalid;
    };
    std::string status = "invalid";
    SECTION("invalid decoded body") {}
    SECTION("invalid frame") {
        stage.decoded_result = false;
        status = "failed";
    }
    SECTION("prepare exception") {
        stage.prepare = [](auto &) { throw std::logic_error("broken request"); };
        status = "failed";
    }
    SECTION("irrelevant reply times out") {
        stage.consume = {};
        stage.matches = {{0x28, false, "\xff", "x"}};
        status = "timeout";
    }
    SECTION("wire error") {
        rig.bus->fail_writes("offline");
        status = "failed";
    }
    rig.cycle.query("force", {stage});
    rig.cycle.resume({});
    if (status == "timeout") {
        CHECK(rig.next().status == "inbound");
    }
    const auto event = rig.next();
    CHECK(event.status == status);
    if (stage.decoded_result) {
        CHECK(test_support::require_value(event.decoded).raw.empty());
        CHECK(event.replies.empty());
    }
}

TEST_CASE("Cycle event pressure discards idle polls before command completions", "[cycle]") {
    Transactions rig;
    rig.cycle.set_poll("angles", 60, {send_byte(1)}, true);
    rig.bus->on_request(0x28, [](const auto &) { return std::vector<can::Message>{}; });
    REQUIRE(rig.cycle.yield_once({}));
    for (unsigned i = 1; i <= 258; ++i) {
        REQUIRE(rig.cycle.command(i, {send_byte(2)}, false, 0));
    }
    rig.cycle.set_poll("angles", 1., {send_byte(3)}, true);
    REQUIRE(rig.cycle.yield_once({}));
    REQUIRE(rig.cycle.yield_once({}));
    for (unsigned i = 1; i <= 257; ++i) {
        const auto event = rig.next();
        REQUIRE(event.token == i);
        REQUIRE(event.status == "superseded");
    }
    CHECK(rig.next().status == "dispatched");
    CHECK(rig.next().status == "ok");
    CHECK_FALSE(rig.cycle.take());
    rig.cycle.wake();
    rig.cycle.wait(std::nullopt);
    rig.cycle.resume({});
    rig.inbox->close();
    rig.cycle.set_poll("angles", 0, {}, false);
    CHECK(rig.next().status == "closed");
}

TEST_CASE("Stopping a cycle resolves a queued command without releasing the physical writer",
          "[cycle]") {
    Transactions rig;
    rig.bus->arm_tx_gate();
    auto blocker = rig.device->submit({{{}}});
    REQUIRE(rig.bus->wait_until_tx_entered(1s));
    REQUIRE(rig.cycle.command(7, {send_byte(7)}, false, 0));
    rig.cycle.resume({});
    const auto end = Clock::now() + 2s;
    while (rig.session->health().pending_fifo == 0 && Clock::now() < end) {
        std::this_thread::yield();
    }
    REQUIRE(rig.session->health().pending_fifo == 1);
    rig.cycle.stop();
    auto event = rig.next();
    CHECK(event.token == 7);
    CHECK(event.status == "failed");
    CHECK(event.sent == 0);
    CHECK(test_support::require_value(event.interrupted).result().outcome ==
          transport::SendOutcome::cancelled);
    rig.bus->release_tx_gate();
    blocker.wait();
}

TEST_CASE("Stopping a cycle interrupts dispatch delay and response wait", "[cycle]") {
    std::promise<void> started;
    Transactions rig;
    auto stage = send_byte(1);
    SECTION("pending reply") {
        rig.bus->on_request(0x28, [](const auto &) { return std::vector<can::Message>{}; });
        stage.matches = {{0x28, false, "", ""}};
        stage.timeout = 10s;
        REQUIRE(rig.cycle.command(42, {stage}, false, 0));
        rig.cycle.resume({});
        REQUIRE(rig.next().status == "dispatched");
    }
    SECTION("delayed next stage") {
        auto first = range_read('x');
        first.following = [&started, stage](const auto &) mutable {
            stage.initial_delay = 10s;
            started.set_value();
            return Plan{stage};
        };
        REQUIRE(rig.cycle.command(42, {first}, false, 0));
        rig.cycle.resume({});
        REQUIRE(started.get_future().wait_for(2s) == std::future_status::ready);
    }
    rig.cycle.stop();
    CHECK(rig.next().status == "failed");
}

TEST_CASE("A long sensor poll admits a command before repeating", "[cycle]") {
    Transactions rig;
    rig.bus->on_request(0x28, [](const auto &) { return std::vector<can::Message>{}; });
    auto first = send_byte(1);
    first.timed_boundary = first.yield_after = true;
    auto second = send_byte(2);
    second.initial_delay = 10ms;
    second.timed_boundary = true;
    second.prepare = [&](auto &) { rig.cycle.command(34, {send_byte(3)}, false, 0); };
    rig.cycle.set_poll("sensor", 0.001, {first, second}, false);
    rig.cycle.resume({});
    auto event = rig.next();
    CHECK(event.key == "sensor");
    CHECK(event.sent == 2);
    event = rig.next();
    CHECK(event.token == 34);
    CHECK(event.status == "dispatched");
    rig.cycle.set_poll("sensor", 0, {}, false);
    rig.cycle.stop();
}

TEST_CASE("Non-standard callback failures cannot strand the cycle handoff", "[cycle]") {
    struct Rejected {};
    Transactions rig;
    auto stage = send_byte(1);
    stage.prepare = [](auto &) { throw Rejected{}; };
    REQUIRE(rig.cycle.command(1, {stage}, false, 0));
    SECTION("synchronous handoff propagates the original failure") {
        CHECK_THROWS_AS(rig.cycle.yield_once({}), Rejected);
        CHECK_FALSE(rig.cycle.yield_once({}));
    }
    SECTION("worker reports closure") {
        rig.cycle.resume({});
        CHECK(rig.next().status == "closed");
    }
}

TEST_CASE("A late fragment cannot rescue a timed-out query", "[cycle]") {
    Transactions rig;
    auto stage = send_byte('x');
    stage.timeout = 10ms;
    stage.consume = [&rig](const auto &, Decoded *, auto &) {
        std::this_thread::sleep_for(20ms);
        rig.bus->inject(packet('y'));
        const auto until = Clock::now() + 1s;
        while (rig.inbox->health().pending == 0 && Clock::now() < until) {
            std::this_thread::yield();
        }
        return Progress::partial;
    };
    rig.cycle.query("force", {stage});
    rig.cycle.resume({});
    auto event = rig.next();
    if (event.status == "inbound") {
        CHECK(event.replies.front().front().message.data[0] == 'y');
        event = rig.next();
    }
    REQUIRE(event.status == "timeout");
    REQUIRE(event.replies.size() == 1);
    CHECK(event.replies.front().size() == 1);
}

TEST_CASE("A manual angle write can replace the next periodic angle read", "[cycle]") {
    Transactions rig;
    rig.bus->on_request(0x28, [](const auto &) { return std::vector<can::Message>{}; });
    REQUIRE(rig.cycle.reserve_command() == 0);
    rig.cycle.set_poll("angles", 1., {send_byte(1)}, true);
    REQUIRE(rig.cycle.command(5, {send_byte(2)}, true, 0));
    std::this_thread::sleep_for(1ms);
    REQUIRE(rig.cycle.yield_once({}));
    CHECK(rig.next().status == "dispatched");
    CHECK(rig.next().status == "ok");
    REQUIRE(rig.bus->sent().size() == 1);
    CHECK(rig.bus->sent().front().data[0] == 2);
}

TEST_CASE("A timed explicit query never treats a transmit echo as a reply", "[cycle]") {
    Transactions rig;
    rig.bus->on_request(0x28, [](const auto &) {
        auto echo = packet('b');
        echo.is_rx = false;
        return std::vector<can::Message>{packet('a'), echo, packet('b')};
    });
    auto stage = send_byte('x');
    stage.timeout = 2s;
    stage.matches = {{0x28, false, "\xff", "a"}, {0x28, false, "\xff", "b"}};
    stage.timed_boundary = true;
    stage.yield_after = true;
    rig.cycle.query("explicit", {stage});
    rig.cycle.resume({});
    const auto event = rig.next();
    REQUIRE(event.status == "ok");
    REQUIRE(event.replies.size() == 1);
    REQUIRE(event.replies.front().size() == 2);
    CHECK(event.replies.front().back().message.is_rx.value_or(true));
}

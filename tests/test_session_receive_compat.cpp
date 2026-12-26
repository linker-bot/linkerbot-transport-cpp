#include "optional_value.hpp"

#include <array>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <future>
#include <linkerbot/can/fake_transport.hpp>
#include <linkerbot/transport/session.hpp>
#include <linkerbot/transport/transaction_cycle.hpp>
#include <memory>
#include <stdexcept>
#include <thread>

using namespace std::chrono_literals;
using namespace linkerbot;
using linkerbot::test_support::require_value;

namespace {
    struct ReceiveRig {
        can::FakeTransport *fake;
        std::shared_ptr<transport::Session> session;
        ReceiveRig() {
            auto backend = std::make_unique<can::FakeTransport>();
            fake = backend.get();
            session = transport::Session::own(std::move(backend));
        }
        ~ReceiveRig() {
            session->close();
        }
    };

    can::Message received_frame(uint32_t id, bool extended = false) {
        can::Message message;
        message.id = id;
        message.is_extended = extended;
        message.dlc = 1;
        message.data[0] = 0xc0;
        return message;
    }

    template <typename Predicate>
    bool await_state(const std::shared_ptr<transport::ChangeSignal> &signal, Predicate ready) {
        const auto deadline = transport::Clock::now() + 2s;
        for (;;) {
            const auto observed = signal->revision();
            if (ready()) {
                return true;
            }
            if (!signal->wait_until(observed, deadline)) {
                return ready();
            }
        }
    }
} // namespace

TEST_CASE("An observer may explicitly opt into RX, overflow and close wakeups", "[session]") {
    ReceiveRig rig;
    auto device = rig.session->attach_device("watcher");
    auto wake = std::make_shared<transport::ChangeSignal>();
    auto tap = device->observe_rules({{0x33, 0x7ff, false}}, 1);
    tap->set_device_notification(wake);
    for (int i = 0; i < 2; ++i) {
        const auto before = wake->revision();
        rig.fake->inject(received_frame(0x33));
        REQUIRE(wake->wait_until(before, transport::Clock::now() + 2s));
    }
    REQUIRE(tap->health().delivered == 1);
    REQUIRE(tap->health().overflow == 1);
    const auto before_close = wake->revision();
    tap->close();
    REQUIRE(wake->revision() != before_close);
}

TEST_CASE("Device bridge wakeups exclude peer traffic and observer copies", "[session]") {
    ReceiveRig rig;
    auto arm = rig.session->attach_device("arm");
    auto hand = rig.session->attach_device("hand");
    auto shared = rig.session->notification();
    REQUIRE(arm->device_notification() == shared);
    REQUIRE_THROWS_AS(arm->set_device_notification(nullptr), can::ValidationError);
    REQUIRE_THROWS_AS(arm->set_device_notification(shared), can::ValidationError);
    auto a = std::make_shared<transport::ChangeSignal>();
    auto b = std::make_shared<transport::ChangeSignal>();
    arm->set_device_notification(a);
    hand->set_device_notification(b);
    REQUIRE(arm->device_notification() == a);
    REQUIRE_THROWS_AS(arm->set_device_notification(b), can::ValidationError);
    auto owner = arm->subscribe_routes({{0x33, false}}, 1);
    auto peer = hand->subscribe_rules({{0x28, 0x7ff, false}}, 1);
    auto tap = hand->observe_rules({{0x33, 0x7ff, false}}, 1);
    REQUIRE(arm->notification() == shared);
    REQUIRE(owner->notification() == shared);
    REQUIRE(tap->notification() == shared);
    const auto idle = b->revision();
    for (int i = 0; i < 2; ++i) {
        const auto before = a->revision();
        rig.fake->inject(received_frame(0x33));
        REQUIRE(a->wait_until(before, transport::Clock::now() + 2s));
    }
    REQUIRE(owner->health().overflow == 1);
    REQUIRE(tap->health().overflow == 1);
    tap->close();
    REQUIRE(b->revision() == idle);
    const auto arm_idle = a->revision();
    rig.fake->inject(received_frame(0x28));
    REQUIRE(b->wait_until(idle, transport::Clock::now() + 2s));
    REQUIRE(peer->health().pending == 1);
    const auto before_send = b->revision();
    auto sent = hand->submit({{received_frame(0x28)}});
    REQUIRE(sent.notification() == shared);
    REQUIRE(b->wait_until(before_send, transport::Clock::now() + 2s));
    REQUIRE(sent.completed());
    REQUIRE(a->revision() == arm_idle);
    const auto before_close = b->revision();
    hand->close_until(transport::Clock::now() + 2s);
    REQUIRE(b->revision() != before_close);
    REQUIRE(a->revision() == arm_idle);
    REQUIRE_THROWS_AS(hand->set_device_notification(a), can::ClosedError);
    auto replacement = rig.session->attach_device("hand");
    replacement->set_device_notification(b);
    REQUIRE(replacement->device_notification() == b);
    auto late = rig.session->attach_device("late");
    auto late_route = late->subscribe_routes({{0x29, false}});
    REQUIRE_THROWS_AS(late->set_device_notification(a), can::ValidationError);
    REQUIRE(late_route->notification() == shared);
}

TEST_CASE("A transaction cycle requires its device's open primary inbox", "[session][cycle]") {
    using transport::cycle::TransactionCycle;
    ReceiveRig rig;
    auto hand = rig.session->attach_device("hand");
    auto arm = rig.session->attach_device("arm");
    auto peer = arm->subscribe_routes({{0x33, false}});
    auto tap = hand->observe_rules({{0x33, 0x7ff, false}}, 1);
    auto inbox = hand->subscribe_rules({{0x28, 0x7ff, false}});
    REQUIRE_THROWS_AS(TransactionCycle(hand, peer, 0.01), std::invalid_argument);
    REQUIRE_THROWS_AS(TransactionCycle(hand, tap, 0.01), std::invalid_argument);
    {
        TransactionCycle cycle(hand, inbox, 0.01);
        cycle.resume(std::nullopt);
        rig.fake->inject(received_frame(0x28));
        cycle.wait(2.0);
        REQUIRE(require_value(cycle.take()).status == "inbound");
    }
    inbox->close();
    REQUIRE_THROWS_AS(TransactionCycle(hand, inbox, 0.01), std::invalid_argument);
}

TEST_CASE("A closed handoff settles the selected poll or command", "[session][cycle]") {
    ReceiveRig rig;
    auto hand = rig.session->attach_device("hand");
    auto inbox = hand->subscribe_routes({{0x28, false}});
    transport::cycle::TransactionCycle cycle(hand, inbox, 0.01);
    transport::cycle::Stage stage;
    stage.batch.frames.push_back(received_frame(0x28));
    SECTION("poll") {
        cycle.set_poll("angles", 0.01, {stage}, true);
        inbox->close();
        REQUIRE_THROWS_AS(cycle.yield_once(std::nullopt), can::ClosedError);
        REQUIRE(cycle.wait_polls(0));
    }
    SECTION("command") {
        REQUIRE(cycle.command(42, {stage}, false, 0));
        inbox->close();
        REQUIRE_THROWS_AS(cycle.yield_once(std::nullopt), can::ClosedError);
        auto event = require_value(cycle.take());
        REQUIRE(event.token == 42);
        REQUIRE(event.status == "failed");
        REQUIRE(event.sent == 0);
    }
    REQUIRE(rig.session->health().accepted == 0);
}

TEST_CASE("A native consumer can take primary wakeups without hiding faults or peer receipts",
          "[session]") {
    ReceiveRig rig;
    auto hand = rig.session->attach_device("hand");
    auto bridge = std::make_shared<transport::ChangeSignal>();
    auto worker = std::make_shared<transport::ChangeSignal>();
    hand->set_device_notification(bridge);
    auto inbox = hand->subscribe_routes({{0x28, false}}, 1);
    inbox->set_device_notification(worker);
    auto idle = bridge->revision();
    auto before = worker->revision();
    rig.fake->inject(received_frame(0x28));
    REQUIRE(worker->wait_until(before, transport::Clock::now() + 2s));
    REQUIRE(bridge->revision() == idle);
    before = worker->revision();
    transport::SendOptions options;
    options.completion_signal = worker;
    auto native = hand->submit({{received_frame(0x28)}}, options);
    REQUIRE(worker->wait_until(before, transport::Clock::now() + 2s));
    REQUIRE(native.completed());
    REQUIRE(bridge->revision() == idle);
    hand->submit({{received_frame(0x28)}}).wait();
    REQUIRE(bridge->revision() != idle);
    idle = bridge->revision();
    before = worker->revision();
    rig.fake->inject(received_frame(0x28));
    REQUIRE(bridge->wait_until(idle, transport::Clock::now() + 2s));
    REQUIRE(worker->wait_until(before, transport::Clock::now() + 2s));
    REQUIRE(inbox->health().overflow == 1);
    idle = bridge->revision();
    inbox->set_device_notification(nullptr);
    REQUIRE(bridge->revision() != idle);
    REQUIRE(inbox->try_receive().has_value());
    inbox->set_device_notification(worker);
    idle = bridge->revision();
    before = worker->revision();
    inbox->close();
    REQUIRE(bridge->revision() != idle);
    REQUIRE(worker->revision() != before);
    inbox->set_device_notification(nullptr);
}

TEST_CASE("Discovery observation cannot consume an owner's route or receive budget", "[session]") {
    ReceiveRig rig;
    auto config = rig.session->options();
    config.max_route_keys = 4;
    config.max_pending_rx = 1;
    rig.session->configure(config);
    auto device = rig.session->attach_device("hand");
    auto discovery = rig.session->attach_device("discovery");
    auto owner = device->subscribe_routes({{0x28, false}}, 2);
    auto tap = discovery->observe_rules({{0x20, 0x7f0, false}}, 1);
    REQUIRE(rig.session->health().route_count == 2);
    rig.fake->inject(received_frame(0x28));
    const auto normal = require_value(owner->receive_until(transport::Clock::now() + 2s));
    // Receiving from the primary route must also make the observation visible.
    REQUIRE(tap->health().pending == 1);
    REQUIRE(rig.session->health().pending_rx == 0);
    rig.fake->inject(received_frame(0x28));
    const auto second = require_value(owner->receive_until(transport::Clock::now() + 2s));
    REQUIRE(tap->health().overflow == 1);
    const auto observed = require_value(tap->try_receive());
    REQUIRE(observed.compatibility_sequence == normal.compatibility_sequence);
    REQUIRE(observed.received_order == normal.received_order);
    REQUIRE(second.received_order > normal.received_order);
    tap->close();
    rig.fake->inject(received_frame(0x28));
    REQUIRE(require_value(owner->receive_until(transport::Clock::now() + 2s)).message.id == 0x28);
    auto replacement = discovery->observe_rules({{0x20, 0x7f0, false}}, 1);
    rig.fake->inject(received_frame(0x21));
    REQUIRE(require_value(replacement->receive_until(transport::Clock::now() + 2s)).message.id ==
            0x21);
    discovery->close_until(transport::Deadline::max());
    REQUIRE_FALSE(owner->health().closed);
    REQUIRE_THROWS_AS(discovery->observe_rules({{0, 0, false}}, 1), can::ClosedError);
    auto terminal = device->observe_rules({{0, 0, false}}, 1);
    rig.session->close();
    REQUIRE_THROWS_AS(terminal->try_receive(), can::ClosedError);
}

TEST_CASE("Masked device routes reject legacy extractors and physical closure", "[session]") {
    ReceiveRig rig;
    rig.session->set_route_key_extractor([](const can::Message &message) {
        return transport::RouteKey{message.id, message.is_extended};
    });
    auto device = rig.session->attach_device("masked");
    REQUIRE_THROWS_AS(device->subscribe_rules({{0, 0x7ff, false}}), can::ValidationError);
    rig.session->close();
    REQUIRE_THROWS_AS(device->subscribe_rules({{0, 0x7ff, false}}), can::ClosedError);
}

TEST_CASE("Device masked routes compose with exact routes and reject wire overlap", "[session]") {
    ReceiveRig rig;
    auto arm = rig.session->attach_device("arm");
    auto hand = rig.session->attach_device("hand");
    auto masked = arm->subscribe_rules({{0x3d00, 0xff00, true}}, 2);
    auto exact = hand->subscribe_routes({{0x28, false}}, 2);
    REQUIRE(rig.session->health().route_count == 2);
    REQUIRE_THROWS_AS(hand->subscribe_routes({{0x123d01, true}}), can::ValidationError);
    REQUIRE_THROWS_AS(hand->subscribe_rules({{0x3d00, 0xff00, true}}), can::ValidationError);
    REQUIRE_THROWS_AS(hand->subscribe_rules({{0x28, 0x7ff, false}}), can::ValidationError);
    REQUIRE_THROWS_AS(hand->subscribe_rules({}), can::ValidationError);
    REQUIRE_THROWS_AS(hand->subscribe_rules({{0, 0x800, false}}), can::ValidationError);
    REQUIRE_THROWS_AS(hand->subscribe_rules({{1, 0, false}}), can::ValidationError);
    REQUIRE_THROWS_AS(hand->subscribe_rules({{0, 0, false}, {1, 0x7ff, false}}),
                      can::ValidationError);
    rig.fake->inject(received_frame(0x123d01, true));
    const auto routed = require_value(masked->receive_until(transport::Clock::now() + 2s));
    REQUIRE(routed.message.id == 0x123d01);
    REQUIRE(routed.route_key == transport::RouteKey{0x3d00, true});
    REQUIRE(routed.channel_instance == arm->health().channel_instance);
    rig.fake->inject(received_frame(0x28));
    const auto other = require_value(exact->receive_until(transport::Clock::now() + 2s));
    REQUIRE(other.compatibility_sequence > routed.compatibility_sequence);
    arm->close_until(transport::Deadline::max());
    REQUIRE(rig.session->health().route_count == 1);
    auto replacement = hand->subscribe_rules({{0x3d00, 0xff00, true}});
    REQUIRE(rig.session->health().route_count == 2);
    replacement->close();
    REQUIRE(rig.session->health().route_count == 1);
}

TEST_CASE("Channel receive budget spans device inboxes and overflow leaves sequence gaps",
          "[session]") {
    ReceiveRig rig;
    auto options = rig.session->options();
    options.max_route_keys = 2;
    options.max_pending_rx = 1;
    rig.session->configure(options);
    auto first = rig.session->attach_device("first");
    auto second = rig.session->attach_device("second");
    auto a = first->subscribe_routes({{1, false}}, 4);
    auto b = second->subscribe_rules({{2, 0x7ff, false}}, 4);
    REQUIRE_THROWS_AS(first->subscribe_routes({{3, false}}), can::QueueFullError);
    REQUIRE_THROWS_AS(second->subscribe_rules({{3, 0x7ff, false}}), can::QueueFullError);
    REQUIRE(rig.session->health().route_registration_rejections == 2);
    rig.fake->inject(received_frame(1));
    REQUIRE(await_state(a->notification(), [&] { return a->health().pending == 1; }));
    rig.fake->inject(received_frame(2));
    REQUIRE(await_state(b->notification(), [&] { return b->health().overflow == 1; }));
    const auto initial = require_value(a->try_receive());
    REQUIRE(rig.session->health().pending_rx == 0);
    REQUIRE(rig.session->health().max_pending_rx == 1);
    rig.fake->inject(received_frame(2));
    const auto following = require_value(b->receive_until(transport::Clock::now() + 2s));
    REQUIRE(following.compatibility_sequence == initial.compatibility_sequence + 2);
    rig.fake->inject(received_frame(2));
    REQUIRE(await_state(b->notification(), [&] { return b->health().pending == 1; }));
    b->close();
    REQUIRE(rig.session->health().pending_rx == 0);
    REQUIRE(rig.session->health().dropped_rx_on_close == 1);
    REQUIRE(rig.session->health().routed_rx_frames == 3);
}

TEST_CASE("Session change signals coalesce without losing a pre-wait notification", "[session]") {
    transport::ChangeSignal signal;
    const auto initial = signal.revision();
    REQUIRE_FALSE(signal.wait_until(initial, transport::Clock::now()));
    signal.notify();
    signal.notify();
    REQUIRE(signal.revision() == initial + 2);
    REQUIRE(signal.wait_until(initial, transport::Clock::now()));
    const auto observed = signal.revision();
    auto waiter = std::async(std::launch::async, [&] {
        return signal.wait_until(observed, transport::Deadline::max());
    });
    signal.notify();
    REQUIRE(waiter.wait_for(2s) == std::future_status::ready);
    REQUIRE(waiter.get());
}

TEST_CASE("Session route extractor retains original frame and records the logical key",
          "[session]") {
    ReceiveRig rig;
    rig.session->set_route_key_extractor([](const can::Message &message) {
        return transport::RouteKey{message.id & 0xff00u, message.is_extended};
    });
    auto inbox = rig.session->subscribe_routes({{0x3d00, true}}, 1);
    REQUIRE(inbox->notification() == rig.session->notification());
    REQUIRE(inbox->health().capacity == 1);
    const auto original = received_frame(0x123d01, true);
    rig.fake->inject(original);
    auto first = require_value(inbox->receive_until(transport::Clock::now() + 2s));
    REQUIRE(first.message.id == original.id);
    REQUIRE(first.message.data == original.data);
    REQUIRE(first.route_key == transport::RouteKey{0x3d00, true});
    REQUIRE(first.received_order != 0);
    REQUIRE(inbox->health().delivered == 1);
    REQUIRE_THROWS_AS(rig.session->set_route_key_extractor({}), can::ValidationError);

    rig.fake->inject(original);
    REQUIRE(await_state(inbox->notification(), [&] { return inbox->health().pending == 1; }));
    rig.fake->inject(original);
    REQUIRE(await_state(inbox->notification(), [&] { return inbox->health().overflow == 1; }));
    REQUIRE(inbox->health().delivered == 2);
    inbox->close();
    REQUIRE(inbox->health().closed);
    REQUIRE(inbox->health().dropped_on_close == 1);
    inbox->close();
    REQUIRE(inbox->health().dropped_on_close == 1);
}

TEST_CASE("Session extractor failures drop a frame without terminating the route", "[session]") {
    ReceiveRig rig;
    rig.session->set_route_key_extractor([](const can::Message &message) {
        if (message.id == 1) {
            throw std::runtime_error("extractor failure");
        }
        if (message.id == 2) {
            throw 1;
        }
        return transport::RouteKey{message.id == 3 ? 0x800u : message.id, false};
    });
    auto inbox = rig.session->subscribe_routes({{4, false}});
    for (uint32_t id = 1; id <= 3; ++id) {
        rig.fake->inject(received_frame(id));
    }
    REQUIRE(await_state(rig.session->notification(),
                        [&] { return rig.session->health().route_key_errors == 3; }));
    REQUIRE(rig.session->health().open);
    rig.fake->inject(received_frame(4));
    REQUIRE(require_value(inbox->receive_until(transport::Clock::now() + 2s)).message.id == 4);
    rig.session->close();
    REQUIRE_THROWS_AS(rig.session->set_route_key_extractor({}), can::ClosedError);
}

TEST_CASE("Session receipt claim and receive events share one order domain", "[session]") {
    ReceiveRig rig;
    auto inbox = rig.session->subscribe_routes({{0x28, false}});
    rig.fake->inject(received_frame(0x28));
    const auto stale = require_value(inbox->receive_until(transport::Clock::now() + 2s));
    rig.fake->on_request(
        0x28, [](const can::Message &request) { return std::vector<can::Message>{request}; });
    const auto receipt = rig.session->submit({{received_frame(0x28)}});
    REQUIRE(receipt.notification() == rig.session->notification());
    receipt.wait();
    const auto fresh = require_value(inbox->receive_until(transport::Clock::now() + 2s));
    REQUIRE(stale.received_order < receipt.result().claimed_order);
    REQUIRE(receipt.result().claimed_order < fresh.received_order);
    transport::SendReceipt empty;
    REQUIRE_THROWS_AS(empty.notification(), can::ValidationError);
}

TEST_CASE("Session notification wakes route consumers on close and recovery", "[session]") {
    can::FakeTransport *backend = nullptr;
    auto session = transport::Session::create([&] {
        auto fresh = std::make_unique<can::FakeTransport>();
        backend = fresh.get();
        return fresh;
    });
    // An empty extractor explicitly selects the original exact-key behavior.
    session->set_route_key_extractor({});
    auto inbox = session->subscribe_routes({{0x28, false}});
    auto signal = inbox->notification();
    backend->inject(received_frame(0x28));
    REQUIRE(await_state(signal, [&] { return inbox->health().pending == 1; }));
    const auto before_recover = signal->revision();
    const auto generation = session->health().generation;
    REQUIRE(session->recover(generation) != generation);
    REQUIRE(signal->wait_until(before_recover, transport::Clock::now()));
    REQUIRE(inbox->health().closed);
    REQUIRE(inbox->health().dropped_on_close == 1);
    REQUIRE_THROWS_AS(inbox->try_receive(), can::ClosedError);
    auto replacement = session->subscribe_routes({{0x28, false}});
    const auto before_close = signal->revision();
    session->close();
    REQUIRE(signal->wait_until(before_close, transport::Clock::now()));
    REQUIRE(replacement->health().closed);
    REQUIRE_THROWS_AS(replacement->try_receive(), can::ClosedError);
}

TEST_CASE("Session preserves native timestamps separately from receive deadlines", "[session]") {
    ReceiveRig rig;
    auto route = rig.session->subscribe_routes({{0x123, false}});
    auto frame = received_frame(0x123);
    frame.timestamp =
        can::ReceiveTimestamp{0xffffffff, can::TimestampUnit::kRawTicks,
                              can::TimestampClock::kVendorRaw, can::TimestampSource::kDriver, 32};
    frame.is_rx = false;
    rig.fake->inject(frame);
    const auto received = require_value(route->receive_until(transport::Clock::now() + 2s));
    const auto timestamp = require_value(received.message.timestamp);
    CHECK(timestamp.value == 0xffffffff);
    CHECK(timestamp.clock == can::TimestampClock::kVendorRaw);
    CHECK(timestamp.counter_bits == 32);
    CHECK_FALSE(require_value(received.message.is_rx));
    CHECK(received.received_at != transport::Deadline{});
}

TEST_CASE("A short command inside a matrix boundary preserves its remaining wire gap",
          "[session][cycle]") {
    using transport::cycle::Stage;
    using transport::cycle::TransactionCycle;
    using Timestamp = transport::Clock::time_point;
    constexpr uint32_t hand_id = 0x28;
    constexpr uint32_t arm_id = 0x33;
    const auto frame = [=](uint8_t byte) {
        auto message = received_frame(hand_id);
        message.data[0] = byte;
        return message;
    };
    const auto stage = [&](uint8_t byte) {
        Stage result;
        result.batch.frames.push_back(frame(byte));
        return result;
    };

    ReceiveRig rig;
    auto hand = rig.session->attach_device("hand");
    auto arm = rig.session->attach_device("arm");
    auto inbox = hand->subscribe_routes({{hand_id, false}});
    auto peer = arm->subscribe_routes({{arm_id, false}});
    auto sent = std::make_shared<std::array<std::promise<Timestamp>, 3>>();
    auto finger_start = (*sent)[0].get_future();
    auto command_start = (*sent)[1].get_future();
    auto next_finger = (*sent)[2].get_future();
    rig.fake->on_request(hand_id, [sent, frame](const can::Message &request) {
        if (request.data[0] == 0xb1) {
            (*sent)[0].set_value(transport::Clock::now());
        } else if (request.data[0] == 0x01) {
            (*sent)[1].set_value(transport::Clock::now());
            return std::vector<can::Message>{frame(0x11)};
        } else if (request.data[0] == 0xb2) {
            (*sent)[2].set_value(transport::Clock::now());
        }
        return std::vector<can::Message>{};
    });
    auto finger = stage(0xb1);
    finger.matches = {{hand_id, false, {char(0xff)}, {char(0xa0)}},
                      {hand_id, false, {char(0xff)}, {char(0xa1)}}};
    finger.timeout = 1s;
    finger.timed_boundary = finger.yield_after = true;
    auto angle = stage(0x01);
    angle.matches = {{hand_id, false, {char(0xff)}, {char(0x11)}}};
    angle.timeout = 1s;
    TransactionCycle cycle(hand, inbox, 0.01);
    cycle.set_poll("force", 1.0, {finger, stage(0xb2)}, false);
    cycle.resume(std::nullopt);
    REQUIRE(finger_start.wait_for(2s) == std::future_status::ready);
    rig.fake->inject(frame(0xa0));
    rig.fake->inject(received_frame(arm_id));
    REQUIRE(peer->receive_until(transport::Clock::now() + 2s).has_value());
    // Shared-bus activity separates the rows. Use a generous observed span
    // so the reserved half-span stays well above the unit test's tolerance.
    std::this_thread::sleep_for(80ms);
    REQUIRE(cycle.command(42, {angle}, true, 0));
    const auto end_of_finger = transport::Clock::now();
    rig.fake->inject(frame(0xa1));
    REQUIRE(command_start.wait_for(2s) == std::future_status::ready);
    REQUIRE(next_finger.wait_for(2s) == std::future_status::ready);
    const auto command_at = command_start.get();
    const auto next_at = next_finger.get();
    REQUIRE(command_at < next_at);
    REQUIRE(next_at - end_of_finger >= 30ms);
    cycle.stop();
}

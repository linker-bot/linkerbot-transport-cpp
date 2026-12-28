#include "optional_value.hpp"
#include <catch2/catch_test_macros.hpp>
#include <linkerbot/can/fake_transport.hpp>
#include <linkerbot/transport/axis_cycle.hpp>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <timeapi.h>
#endif

using namespace std::chrono_literals;
using namespace linkerbot;

namespace {
    using namespace transport::axis;
    constexpr auto kNoHold = +[](int) noexcept { return false; };
    constexpr Protocol kFakeRegisters{0x7ff,
                                      false,
                                      false,
                                      +[](const Frame &m) noexcept -> Feedback { return {static_cast<int>(m.id), {}, true}; },
                                      kNoHold,
                                      0};
    constexpr Protocol kFakeExtended{
        0xff00,
        true,
        true,
        +[](const Frame &m) noexcept -> Feedback {
            const bool feedback = m.dlc == 8 && ((m.id >> 24) == 24 || (m.id >> 24) == 2);
            return {static_cast<int>((m.id >> 8) & 0xff),
                    feedback ? std::optional<bool>{((m.id >> 16) & 0xff) != 0x80} : std::nullopt,
                    feedback && (m.id >> 24) == 2};
        },
        kNoHold,
        0};
    template <bool (*Held)(int) noexcept>
    constexpr Protocol kFakeMixed{0x7ff,
                                  false,
                                  false,
                                  +[](const Frame &m) noexcept -> Feedback {
                                      const auto id = static_cast<int>(m.id);
                                      if (Held(id) && m.dlc == 8 && m.data[0] <= 5) {
                                          return {id, m.data[0] == 0 || m.data[6] != 0, true};
                                      }
                                      return {id, {}, false};
                                  },
                                  Held,
                                  2};

    bool test_hold(int id) noexcept {
        return id == 57;
    }
#if defined(_WIN32)
    // A default Windows timer tick can exceed the entire 10 ms polling round.
    struct CycleTimer {
        CycleTimer() {
            if (timeBeginPeriod(1) != TIMERR_NOERROR) {
                throw std::runtime_error("A millisecond timer is required for axis tests");
            }
        }
        CycleTimer(const CycleTimer &) = delete;
        CycleTimer &operator=(const CycleTimer &) = delete;
        ~CycleTimer() {
            static_cast<void>(timeEndPeriod(1));
        }
    };
#endif
    struct CycleRig {
#if defined(_WIN32)
        CycleTimer timer;
#endif
        transport::TransportRuntime runtime;
        can::FakeTransport *bus = nullptr;
        can::CANBusKey key;
        std::shared_ptr<transport::DeviceSession> device;
        CycleRig() {
            transport::ChannelSpec spec;
            spec.key.backend = "fake";
            spec.key.endpoint = "cycle-test";
            key = spec.key;
            spec.configuration_fingerprint = "fake/default";
            device = runtime.open_device(spec, {"arm", {}}, [&] {
                auto backend = std::make_unique<can::FakeTransport>();
                bus = backend.get();
                return backend;
            });
        }
        ~CycleRig() {
            if (bus != nullptr) {
                bus->release_tx_gate();
            }
        }
    };

    double now() {
        return std::chrono::duration<double>(transport::Clock::now().time_since_epoch()).count();
    }
    bool cancelled_before_claim(CycleRig &rig, const std::function<bool()> &guard) {
        // The motion guard must be evaluated by Session under the RX/TX lock.
        transport::SendOptions options;
        options.cancel_before_claim = guard;
        auto receipt = rig.device->submit({{{}}}, options);
        return receipt.wait_result_until(transport::Clock::now() + 1s).outcome ==
               transport::SendOutcome::cancelled;
    }
} // namespace

TEST_CASE("Cancelling a queued last point preserves the previous wrist hold", "[cycle]") {
    CycleRig rig;
    transport::axis::AxisCycle cycle(rig.device, kFakeMixed<test_hold>, {57});
    can::Message hold;
    hold.id = 57;
    hold.dlc = 8;
    hold.data[0] = 10;
    cycle.watchdog(57, false, true, true, hold);
    rig.bus->arm_tx_gate();
    auto blocker = rig.device->submit({{{}}});
    REQUIRE(rig.bus->wait_until_tx_entered(1s));

    auto candidate = hold;
    candidate.data[0] = 42;
    bool slotted = false;
    SECTION("single batch") {}
    SECTION("slotted point") {
        slotted = true;
        // Give the worker lead time without changing the 10 ms axis slots.
        cycle.grid(now() + .1, .01, {57}, false);
    }
    const auto signal = rig.device->device_notification();
    cycle.stream(33, {{{57, candidate}}}, .001, {{0.02}}, {}, true);
    std::optional<transport::SendReceipt> ticket;
    bool done = false;
    const auto deadline = transport::Clock::now() + 1s;
    while (!done && transport::Clock::now() < deadline) {
        const auto observed = signal->revision();
        for (const auto &[key, index, id, receipt, status] : cycle.drain()) {
            CAPTURE(status);
            REQUIRE(key == 33);
            if (receipt) {
                REQUIRE(status == (slotted ? "axis" : "batch"));
                REQUIRE(id == (slotted ? 57 : 0));
                ticket = receipt;
            } else {
                REQUIRE(status == "done");
                done = true;
            }
        }
        if (!done) {
            REQUIRE(signal->wait_until(observed, deadline));
        }
    }
    REQUIRE(done);
    const auto queued = test_support::require_value(ticket);
    REQUIRE_FALSE(queued.result().claimed_at.has_value());
    cycle.cancel_stream(32);
    REQUIRE_FALSE(queued.completed());
    cycle.cancel_stream(33);
    rig.bus->release_tx_gate();
    REQUIRE(queued.wait_result_until(transport::Clock::now() + 1s).outcome ==
            transport::SendOutcome::cancelled);
    cycle.replace(1, {{57, .2, now(), {}, Poll::watchdog, false}});
    for (const auto until = now() + 1; rig.bus->sent().size() < 2 && now() < until;) {
        std::this_thread::sleep_for(1ms);
    }
    cycle.stop();
    const auto sent = rig.bus->sent();
    REQUIRE(sent.size() >= 2);
    for (size_t i = 1; i < sent.size(); ++i) {
        REQUIRE(sent[i].data == hold.data);
    }
}

TEST_CASE("P7 enable seeds the wrist from measurement or a newer dispatched command", "[cycle]") {
    CycleRig rig;
    transport::axis::AxisCycle cycle(rig.device, kFakeMixed<test_hold>, {57});
    can::Message measured;
    measured.id = 57;
    measured.dlc = 8;
    measured.data[0] = 10;
    rig.bus->arm_tx_gate();
    auto blocker = rig.device->submit({{{}}});
    REQUIRE(rig.bus->wait_until_tx_entered(1s));

    std::vector<transport::SendReceipt> targets;
    const auto submit = [&](uint8_t reference, bool latest = false) {
        auto frame = measured;
        frame.data[0] = reference;
        transport::SendOptions options;
        if (latest) {
            options.policy = transport::SendPolicy::latest;
            options.family = "angle";
            options.priority = 100;
        }
        cycle.before_direct();
        auto &ticket = targets.emplace_back();
        REQUIRE(cycle.submit_direct({57}, false, ticket, {{frame}}, options));
        cycle.after_direct({{57, frame}}, ticket);
    };

    uint8_t expected = measured.data[0];
    SECTION("the older command completes during enable") {
        submit(42);
        cycle.watchdog(57, true, false, true, {});
    }
    SECTION("a new command overrides the measurement") {
        cycle.watchdog(57, true, false, true, {});
        submit(42);
        expected = 42;
    }
    SECTION("a newer latest command overtakes a FIFO command") {
        cycle.watchdog(57, true, false, true, {});
        submit(42);
        submit(55, true);
        expected = 42; // 55 is physically sent first.
    }
    rig.bus->release_tx_gate();
    for (const auto &ticket : targets) {
        REQUIRE(ticket.wait_until(transport::Clock::now() + 1s).outcome ==
                transport::SendOutcome::dispatched);
    }
    cycle.watchdog(57, false, true, true, measured);
    cycle.replace(1, {{57, .2, now(), {}, Poll::watchdog, false}});
    const auto first_hold = 1 + targets.size();
    for (const auto until = now() + 1; rig.bus->sent().size() <= first_hold && now() < until;) {
        std::this_thread::sleep_for(1ms);
    }
    cycle.stop();
    const auto sent = rig.bus->sent();
    REQUIRE(sent.size() > first_hold);
    REQUIRE(sent[first_hold].data[0] == expected);
}

TEST_CASE("A stalled consumer gets all accepted receipts and a bounded terminal failure",
          "[cycle]") {
    CycleRig rig;
    transport::axis::AxisCycle cycle(rig.device, kFakeRegisters, {51});
    std::atomic<size_t> sampled{0};
    cycle.stream_source(11, 5000,
                        [&](size_t) {
                            ++sampled;
                            return transport::axis::Waypoint{{{51, {}}}, {0.}};
                        },
                        .0001, {});
    for (const auto until = now() + 15; sampled < 511 && now() < until;) {
        std::this_thread::sleep_for(1ms);
    }
    REQUIRE(sampled == 511);
    cycle.stop();
    const auto events = cycle.drain();
    REQUIRE(events.size() == 511);
    REQUIRE(std::get<4>(events.back()) != "done");
    for (size_t i = 0; i + 1 < events.size(); ++i) {
        REQUIRE(std::get<1>(events[i]) == i);
        const auto ticket = test_support::require_value(std::get<3>(events[i]));
        REQUIRE(ticket.wait_result_until(transport::Clock::now() + 1s).outcome !=
                transport::SendOutcome::pending);
    }
}

TEST_CASE("An overdue Lite probe expires in the queue and polling resumes", "[cycle]") {
    CycleRig rig;
    transport::axis::AxisCycle cycle(rig.device, kFakeExtended, {51u << 8});
    rig.bus->arm_tx_gate();
    auto blocker = rig.device->submit({{{}}});
    REQUIRE(rig.bus->wait_until_tx_entered(1s));
    can::Message query;
    query.id = 51;
    cycle.replace(1, {{51, .01, now(), query, Poll::credited, false}});
    const auto until = now() + 1;
    while (cycle.poll_stats().at(51).at("busy") == 0 && now() < until) {
        std::this_thread::sleep_for(1ms);
    }
    rig.bus->release_tx_gate();
    blocker.wait();
    while (rig.bus->sent().size() < 2 && now() < until) {
        std::this_thread::sleep_for(1ms);
    }
    cycle.stop();
    const auto health = rig.runtime.channel_health(rig.key);
    REQUIRE(health.expired >= 1);
    REQUIRE(health.last_error.empty());
    REQUIRE(cycle.poll_stats().at(51).at("expired") >= 1);
    REQUIRE(rig.bus->sent().size() >= 2);
}

TEST_CASE("A full round of lost replies does not stop any credited probe", "[cycle]") {
    CycleRig rig;
    std::vector<uint32_t> routes;
    std::vector<int> ids;
    std::vector<transport::axis::Request> requests;
    for (int id = 51; id <= 57; ++id) {
        ids.push_back(id);
        routes.push_back(static_cast<uint32_t>(id) << 8);
        can::Message query;
        query.is_extended = true;
        query.id = 0x1800fd00U | id;
        query.dlc = 8;
        requests.emplace_back(id, .010, 0., query, Poll::credited, true);
        // Learn a healthy peer, then lose all of its replies at once.
        rig.bus->on_request(query.id, [id, first = true](const can::Message &) mutable {
            if (!std::exchange(first, false)) {
                return std::vector<can::Message>{};
            }
            can::Message reply;
            reply.id = 0x028000fdU | (id << 8);
            reply.is_extended = true;
            reply.dlc = 8;
            return std::vector<can::Message>{reply};
        });
    }
    transport::axis::AxisCycle cycle(rig.device, kFakeExtended, routes);
    cycle.grid(now() + .01, .010, ids, false);
    cycle.replace(1, requests);
    const auto end = now() + 1;
    std::array<int, 7> counts{};
    while (*std::min_element(counts.begin(), counts.end()) < 5 && now() < end) {
        std::this_thread::sleep_for(5ms);
        counts.fill(0);
        for (const auto &frame : rig.bus->sent()) {
            ++counts.at((frame.id & 255) - 51);
        }
    }
    cycle.stop();
    CHECK(*std::min_element(counts.begin(), counts.end()) >= 5);
    uint64_t yielded = 0;
    for (const auto &[id, stats] : cycle.poll_stats()) {
        yielded += stats.at("reply_yields");
    }
    CHECK(yielded > 0);
}

namespace {
    template <class Check> bool eventually(Check check) {
        const auto end = transport::Clock::now() + 2s;
        while (transport::Clock::now() < end) {
            if (check()) {
                return true;
            }
            std::this_thread::sleep_for(1ms);
        }
        return false;
    }

    bool emitted(AxisCycle &cycle, uint64_t key, const std::string &text) {
        return eventually([&] {
            const auto events = cycle.drain();
            return std::any_of(events.begin(), events.end(), [&](const auto &event) {
                return std::get<0>(event) == key &&
                       std::get<4>(event).find(text) != std::string::npos;
            });
        });
    }
} // namespace

TEST_CASE("Invalid and stale slots are rejected before any arm frames leave", "[cycle]") {
    CycleRig rig;
    CHECK_THROWS_AS(AxisCycle(rig.device, kFakeRegisters, {}), can::ValidationError);
    AxisCycle cycle(rig.device, kFakeRegisters, {51, 52});
    CHECK_THROWS_AS(cycle.grid(now(), 0, {51}, false), can::ValidationError);
    CHECK_THROWS_AS(cycle.submit(1, {}), can::ValidationError);
    CHECK_THROWS_AS(cycle.submit(1, {{51, {}}, {51, {}}}), can::ValidationError);
    CHECK_THROWS_AS(cycle.stream_source(1, 0, {}, 0.01, {}), can::ValidationError);
    CHECK_THROWS_AS(cycle.stream(1, {}, 0.01, {}, {}, true), can::ValidationError);
    cycle.pause(true, {});
    CHECK_THROWS_AS(cycle.stream(1, {{{51, {}}}}, 0.01, {{1}}, {}, true), can::ValidationError);
    cycle.pause(false, {});

    const Input point{{52, {}}, {51, {}}};
    cycle.grid(now() + 30., 0.01, {51, 52}, true);
    cycle.age(1000);
    CHECK_THROWS_AS(cycle.submit(1, point), can::TimeoutError);
    cycle.age({});
    cycle.submit(2, {{52, {}}});
    cycle.submit(3, point);
    CHECK(emitted(cycle, 2, "superseded"));
    cycle.grid(now() + 1., 0.2, {51, 52}, false);
    CHECK(emitted(cycle, 3, "cancel"));

    cycle.stream(4, {point}, 1., {{1}}, {}, false);
    cycle.cancel_stream(4);
    CHECK(emitted(cycle, 4, "cancel"));
    CHECK_FALSE(cycle.extend_stream(4, {point}, {{2}}, true));
    cycle.stop();
    cycle.replace(1, {});
    cycle.grid(0, 0, {}, false);
    CHECK_THROWS_AS(cycle.before_direct(), can::ClosedError);
    CHECK(rig.bus->sent().empty());
}

TEST_CASE("The last pending direct motion is replaceable and respects caller guards", "[cycle]") {
    CycleRig rig;
    AxisCycle cycle(rig.device, kFakeRegisters, {51});
    Ticket ticket;
    Frame frame;
    frame.id = 51;
    transport::SendOptions opts;
    opts.family = "angles";
    opts.policy = transport::SendPolicy::latest;
    CHECK_THROWS_AS(cycle.submit_direct({51}, false, ticket, {{frame}}, opts),
                    can::ValidationError);
    cycle.before_direct();
    cycle.pause(true, {});
    CHECK_THROWS_AS(cycle.submit_direct({51}, false, ticket, {{frame}}, opts), MotionBlocked);
    cycle.pause(false, {});
    CHECK_FALSE(cycle.submit_direct({51}, false, ticket, {{frame}}, opts, true));
    rig.bus->arm_tx_gate();
    auto blocker = rig.device->submit({{{}}});
    REQUIRE(rig.bus->wait_until_tx_entered(2s));
    REQUIRE(cycle.submit_direct({51}, false, ticket, {{frame}}, opts));
    Ticket replacement;
    opts.cancel_before_claim = [] { return true; };
    REQUIRE(cycle.submit_direct({51}, false, replacement, {{frame}}, opts, true));
    cycle.after_direct({}, {});
    rig.bus->release_tx_gate();
    blocker.wait();
    CHECK(ticket.wait_result_until(transport::Clock::now() + 1s).outcome ==
          transport::SendOutcome::superseded);
    CHECK(replacement.wait_result_until(transport::Clock::now() + 1s).outcome ==
          transport::SendOutcome::cancelled);
    CHECK(rig.bus->sent().size() == 1);
}

TEST_CASE("A wrist fault invalidates motion guards and cancels pending stream dispatch",
          "[cycle]") {
    CycleRig rig;
    AxisCycle cycle(rig.device, kFakeMixed<test_hold>, {51, 57});
    auto guard = cycle.motion_guard(1U << (57 & 7));
    cycle.stream(41, {{{57, {}}}}, 30., {{1}}, {}, true);
    Frame report;
    report.id = 51;
    report.dlc = 8;
    rig.bus->inject(report);
    report.id = 57;
    rig.bus->inject(report);
    REQUIRE(emitted(cycle, 41, "faulted axis 57"));
    CHECK(cancelled_before_claim(rig, guard));
    CHECK_THROWS_AS(cycle.stream(42, {{{57, {}}}}, 30., {{1}}, {}, true), MotionBlocked);
    report.data[0] = 1;
    rig.bus->inject(report);
    REQUIRE(eventually([&] {
        try {
            cycle.stream(43, {{{57, {}}}}, 30., {{1}}, {}, true);
            return true;
        } catch (const MotionBlocked &) {
            return false;
        }
    }));
    CHECK(cancelled_before_claim(rig, guard));
    cycle.cancel_targets();
    CHECK(rig.bus->sent().empty());
}

TEST_CASE("Motion guards detect a drive mode change even after the original mode returns",
          "[cycle]") {
    CycleRig rig;
    auto protocol = kFakeRegisters;
    protocol.decode = [](const Frame &frame) noexcept -> Feedback {
        return {static_cast<int>(frame.id), {}, false, frame.data[0]};
    };
    AxisCycle cycle(rig.device, protocol, {51, 52});
    auto report = [&](uint32_t id, uint8_t mode) {
        Frame frame;
        frame.id = id;
        frame.dlc = 1;
        frame.data[0] = mode;
        rig.bus->inject(frame);
    };
    report(51, 1);
    REQUIRE(eventually([&] { return cycle.mode_stamp(51) != 0; }));
    const auto original = cycle.mode_snapshot();
    const auto guard = cycle.motion_guard(1U << (51 & 7), original);
    report(51, 1);
    report(52, 3);
    REQUIRE(eventually([&] { return cycle.mode_stamp(52) != 0; }));
    CHECK_FALSE(cancelled_before_claim(rig, guard));
    report(51, 3);
    report(51, 1);
    REQUIRE(eventually([&] {
        const auto stamp = cycle.mode_stamp(51);
        return stamp != original->at(51 & 7) && static_cast<uint8_t>(stamp) == 1;
    }));
    CHECK(cancelled_before_claim(rig, guard));
    CHECK_FALSE(
        cancelled_before_claim(rig, cycle.motion_guard(1U << (51 & 7), cycle.mode_snapshot())));
    CHECK(rig.bus->sent().size() == 2);
}

TEST_CASE("A lazy stream retimes a braking gap without changing the commanded axes", "[cycle]") {
    CycleRig rig;
    AxisCycle cycle(rig.device, kFakeRegisters, {51, 52});
    // A very short second step after a fast first one would brake too abruptly.
    // The distant third point leaves room for a replacement but cannot itself
    // be reached in one tick at the configured speed.
    auto source = [](size_t index) {
        constexpr std::array<double, 3> angles{1., 1.0001, 1e6};
        return Waypoint{{{51, {}}}, {angles.at(index)}};
    };
    StreamPolicy policy;
    policy.max_extra_wait = 0us;
    int axis = 51;
    SECTION("an exact path cannot be resampled") {
        axis = 0;
    }
    SECTION("a replacement for an unrelated axis is refused") {
        axis = 52;
    }
    SECTION("the updated frame is sent instead of the original") {}
    if (axis != 0) {
        policy.reencode = [axis](const auto &, const auto &) {
            Frame adjusted;
            adjusted.id = 51;
            adjusted.dlc = 1;
            adjusted.data[0] = 42;
            return Input{{axis, adjusted}};
        };
    }
    cycle.stream_source(44, 3, source, .01, {{0}, {1e4}, {1e9}, {.001}}, policy);
    REQUIRE(emitted(cycle, 44,
                    axis == 52 ? "Retiming changed the trajectory axes"
                               : "Missed trajectory braking window"));
    const auto sent = rig.bus->sent();
    if (axis == 51) {
        REQUIRE(sent.size() == 2);
        CHECK(sent.back().data[0] == 42);
    } else {
        CHECK(sent.size() == 1);
    }
}

TEST_CASE("Observer shutdown faults existing motion instead of accepting a stale target",
          "[cycle]") {
    CycleRig rig;
    AxisCycle cycle(rig.device, kFakeRegisters, {51});
    cycle.stream(70, {{{51, {}}}}, 30., {{1}}, {}, true);
    rig.bus = nullptr;
    rig.device->close_until(transport::Clock::now() + 2s);
    REQUIRE(emitted(cycle, 70, "observer closed"));
    CHECK_THROWS_AS(cycle.before_direct(), can::FaultedError);
}

TEST_CASE("A partial stream waits for an extension and honors the first point ramp", "[cycle]") {
    CycleRig rig;
    AxisCycle cycle(rig.device, kFakeRegisters, {51});
    const Input point{{51, {}}};
    cycle.stream(10, {point}, 0.001, {{1}}, {{0}, {20}, {1000}, {1000}}, false);
    REQUIRE(emitted(cycle, 10, "batch"));
    CHECK(cycle.extend_stream(10, {point}, {{1}}, true));
    REQUIRE(emitted(cycle, 10, "done"));
    CHECK(eventually([&] { return rig.bus->sent().size() == 2; }));
    CHECK(cycle.rest() == 0);
}

TEST_CASE("Axis cancellation retires a queued probe or wrist heartbeat", "[cycle]") {
    CycleRig rig;
    AxisCycle cycle(rig.device, kFakeMixed<test_hold>, {57});
    Frame hold;
    hold.id = 57;
    cycle.watchdog(57, false, true, true, hold);
    rig.bus->arm_tx_gate();
    auto blocker = rig.device->submit({{{}}});
    REQUIRE(rig.bus->wait_until_tx_entered(1s));
    const auto pending = [&] { return rig.runtime.channel_health(rig.key).pending_fifo == 1; };
    SECTION("removing a poll removes its pending send") {
        cycle.replace(10, {{57, 1., now(), hold, Poll::regular, false}});
        REQUIRE(eventually(pending));
        cycle.replace(10, {});
    }
    SECTION("removing an owner drops its queued heartbeat") {
        cycle.replace(10, {{57, 1., now(), hold, Poll::watchdog, false}});
        REQUIRE(eventually(pending));
        cycle.replace(10, {});
    }
    SECTION("starting an enable sequence revokes the previous hold") {
        cycle.replace(10, {{57, 1., now(), hold, Poll::watchdog, false}});
        REQUIRE(eventually(pending));
        cycle.watchdog(57, true, false, false, {});
    }
    SECTION("cancelling motion also cancels the pending hold") {
        cycle.replace(10, {{57, 1., now(), hold, Poll::watchdog, false}});
        REQUIRE(eventually(pending));
        cycle.cancel_targets();
    }
    CHECK(rig.runtime.channel_health(rig.key).pending_fifo == 0);
    rig.bus->release_tx_gate();
    blocker.wait();
}

TEST_CASE("An idle observer still records feedback and inhibits commands after a fault",
          "[cycle]") {
    CycleRig rig;
    AxisCycle cycle(rig.device, kFakeExtended, {51U << 8});
    Frame reply;
    reply.is_extended = true;
    reply.dlc = 8;
    reply.id = 0x028000fdU | (51U << 8);
    rig.bus->inject(reply);
    rig.bus->inject(reply);
    REQUIRE(eventually([&] { return cycle.poll_stats().count(51) != 0; }));
    cycle.replace(1, {{51, 1., now(), {}, Poll::sample, false}});
    REQUIRE(eventually([&] { return cycle.poll_stats().at(51).at("max_wake_us") > 0; }));
    CHECK(rig.bus->sent().empty());
    auto guard = cycle.motion_guard(1U << (51 & 7));
    reply.id = 0x020000fdU | (51U << 8);
    const auto reader = rig.device->subscribe_routes({{reply.id, true}});
    rig.bus->inject(reply);
    REQUIRE(reader->receive_until(transport::Clock::now() + 1s));
    REQUIRE(cancelled_before_claim(rig, guard));
    CHECK_THROWS_AS(cycle.stream(1, {{{51, {}}}}, 1., {{0}}, {}, true), MotionBlocked);
}

TEST_CASE("External feedback satisfies a credited read after a direct command", "[cycle]") {
    CycleRig rig;
    AxisCycle cycle(rig.device, kFakeRegisters, {51});
    Frame frame;
    frame.id = 51;
    Ticket ticket;
    cycle.before_direct();
    REQUIRE(cycle.submit_direct({51}, false, ticket, {{frame}}, {}));
    cycle.after_direct({{51, frame}}, ticket);
    REQUIRE(ticket.wait_result_until(transport::Clock::now() + 1s).outcome ==
            transport::SendOutcome::dispatched);
    auto reader = rig.device->subscribe_routes({{51, false}});
    rig.bus->inject(frame);
    REQUIRE(reader->receive_until(transport::Clock::now() + 1s));
    cycle.replace(1, {{51, 1., now() + .03, frame, Poll::credited, false}});
    REQUIRE(eventually([&] { return cycle.poll_stats().at(51).at("max_wake_us") > 0; }));
    cycle.stop();
    CHECK(rig.bus->sent().size() == 1);
}

TEST_CASE("Unsent waypoints stop a stream and block later submissions", "[cycle]") {
    CycleRig rig;
    AxisCycle cycle(rig.device, kFakeRegisters, {51});
    const Input point{{51, {}}};
    CHECK_THROWS_AS(cycle.submit(1, point), can::ValidationError);
    CHECK_THROWS_AS(cycle.extend_stream(1, {}, {{1}}, true), can::ValidationError);
    rig.bus->arm_tx_gate();
    auto blocker = rig.device->submit({{{}}});
    REQUIRE(rig.bus->wait_until_tx_entered(1s));
    cycle.stream(1, {point, point}, .001, {{0}, {1}}, {}, true);
    REQUIRE(emitted(cycle, 1, "batch"));
    SECTION("cancellation revokes pending motion") {
        cycle.cancel_targets();
        CHECK(emitted(cycle, 1, "cancel"));
        CHECK(rig.runtime.channel_health(rig.key).pending_fifo == 0);
    }
    SECTION("an error while sending cancels the next point") {
        std::this_thread::sleep_for(10ms);
        rig.bus->fail_writes("offline");
        rig.bus->release_tx_gate();
        CHECK(emitted(cycle, 1, "Previous waypoint was not dispatched"));
    }
    rig.bus->release_tx_gate();
    CHECK(blocker.wait_result_until(transport::Clock::now() + 1s).outcome !=
          transport::SendOutcome::pending);
}

TEST_CASE("A late credit probe skips its slot and a disarmed watchdog sends nothing", "[cycle]") {
    CycleRig rig;
    AxisCycle cycle(rig.device, kFakeMixed<test_hold>, {51, 57});
    cycle.replace(4, {{51, 2., now() - 1.6, {}, Poll::credited, false},
                      {57, 2., now(), {}, Poll::watchdog, false}});
    REQUIRE(eventually([&] { return cycle.poll_stats().at(51).at("late") == 1; }));
    cycle.stop();
    CHECK(rig.bus->sent().empty());
}

TEST_CASE("Replacing a separated axis point respects an outstanding first slot", "[cycle]") {
    CycleRig rig;
    AxisCycle cycle(rig.device, kFakeRegisters, {51, 52});
    const Input point{{51, {}}, {52, {}}};
    cycle.grid(now() + .01, .01, {51, 52}, true);
    SECTION("failure of the first frame stops the rest of the point") {
        rig.bus->fail_writes("reject first axis");
        cycle.submit(1, point);
        CHECK(emitted(cycle, 1, "Position target dispatch failed"));
    }
    SECTION("the next target waits while the active point drains") {
        cycle.submit(1, point);
        REQUIRE(emitted(cycle, 1, "axis"));
        cycle.submit(2, point);
        cycle.cancel_targets();
        REQUIRE(emitted(cycle, 2, "cancel"));
    }
}

TEST_CASE("A held wrist polls with a measured position until re-enabled", "[cycle]") {
    CycleRig rig;
    AxisCycle cycle(rig.device, kFakeMixed<test_hold>, {57});
    Frame hold;
    hold.id = 57;
    hold.dlc = 8;
    hold.data[0] = 1;
    cycle.watchdog(57, false, true, true, hold);
    cycle.replace(2, {{57, .5, now(), hold, Poll::watchdog, false}});
    REQUIRE(eventually([&] { return rig.bus->sent().size() == 1; }));
    auto reader = rig.device->subscribe_routes({{57, false}});
    rig.bus->inject(hold);
    REQUIRE(reader->receive_until(transport::Clock::now() + 1s));
    cycle.replace(2, {{57, .5, now() + .03, hold, Poll::held, false}});
    const auto accepted = rig.runtime.channel_health(rig.key).accepted;
    std::this_thread::sleep_for(60ms);
    cycle.stop();
    CHECK(rig.runtime.channel_health(rig.key).accepted == accepted);
}

TEST_CASE("Credited polls never compress a delayed probe into the next tick", "[cycle]") {
    CycleRig rig;
    AxisCycle cycle(rig.device, kFakeExtended, {51U << 8});
    Frame probe;
    probe.id = 51;
    bool grid = false;
    SECTION("grid defers the retry") {
        grid = true;
    }
    SECTION("unslotted polling skips the tick") {}
    const auto epoch = now() - .1;
    cycle.grid(epoch, .01, {51}, false);
    cycle.replace(3, {{51, .2, epoch, probe, Poll::credited, grid}});
    const std::string counter = grid ? "deferred" : "too_close";
    REQUIRE(eventually([&] { return cycle.poll_stats().at(51).at(counter) > 0; }));
    cycle.stop();
    CHECK_FALSE(rig.bus->sent().empty());
}

TEST_CASE("A rejected poll is counted without starving the next axis", "[cycle]") {
    CycleRig rig;
    AxisCycle cycle(rig.device, kFakeRegisters, {51, 52});
    Frame invalid;
    invalid.id = 0x800; // outside the standard arbitration range
    Frame valid;
    valid.id = 52;
    const auto due = now();
    cycle.replace(1, {{51, 1., due, invalid, Poll::regular, false},
                      {52, 1., due, valid, Poll::regular, false}});
    REQUIRE(eventually([&] { return !rig.bus->sent().empty(); }));
    cycle.stop();
    const auto stats = cycle.poll_stats();
    CHECK(stats.at(51).at("enqueue_failed") == 1);
    CHECK(stats.at(52).at("enqueue_failed") == 0);
    const auto sent = rig.bus->sent();
    REQUIRE(sent.size() == 1);
    CHECK(sent.front().id == 52);
}

TEST_CASE("A scheduled motion consumes its matching sample slot", "[cycle]") {
    CycleRig rig;
    AxisCycle cycle(rig.device, kFakeRegisters, {51});
    Frame sample;
    sample.id = 51;
    Frame move;
    move.id = 52;
    const auto epoch = now() + .05;
    cycle.grid(epoch, .01, {51}, false);
    cycle.replace(1, {{51, .2, epoch, sample, Poll::sample, true}});
    cycle.submit(1, {{51, move}});
    REQUIRE(emitted(cycle, 1, "done"));
    REQUIRE(eventually([&] { return !rig.bus->sent().empty(); }));
    cycle.stop();
    const auto sent = rig.bus->sent();
    REQUIRE(sent.size() == 1);
    CHECK(sent.front().id == 52);
}

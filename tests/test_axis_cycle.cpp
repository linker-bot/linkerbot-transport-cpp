#include <catch2/catch_test_macros.hpp>
#include <linkerbot/can/fake_transport.hpp>
#include <linkerbot/transport/axis_cycle.hpp>

using namespace std::chrono_literals;
using namespace linkerbot;

namespace {
    using namespace transport::axis;
    constexpr auto no_hold = +[](int) noexcept { return false; };
    constexpr Protocol fake_registers{0x7ff, false, false,
        +[](const Frame &m) noexcept -> Feedback { return {static_cast<int>(m.id), {}, true}; }, no_hold, 0};
    constexpr Protocol fake_extended{0xff00, true, true,
        +[](const Frame &m) noexcept -> Feedback {
            const bool feedback = m.dlc == 8 && ((m.id >> 24) == 24 || (m.id >> 24) == 2);
            return {static_cast<int>((m.id >> 8) & 0xff),
                    feedback ? std::optional<bool>{((m.id >> 16) & 0xff) != 0x80} : std::nullopt,
                    feedback && (m.id >> 24) == 2};
        }, no_hold, 0};
    template<bool (*Held)(int) noexcept>
    constexpr Protocol fake_mixed{0x7ff, false, false,
        +[](const Frame &m) noexcept -> Feedback {
            const auto id = static_cast<int>(m.id);
            if (Held(id) && m.dlc == 8 && m.data[0] <= 5)
                return {id, m.data[0] == 0 || m.data[6] != 0, true};
            return {id, {}, false};
        }, Held, 2};

    bool test_hold(int id) noexcept { return id == 57; }
    struct CycleRig {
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
            bus->release_tx_gate();
        }
    };

    double now() {
        return std::chrono::duration<double>(transport::Clock::now().time_since_epoch()).count();
    }
} // namespace

TEST_CASE("Cancelling a queued last point preserves the previous wrist hold", "[cycle]") {
    CycleRig rig;
    transport::axis::AxisCycle cycle(rig.device, fake_mixed<test_hold>, {57});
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
    SECTION("single batch") {}
    SECTION("slotted point") {
        cycle.grid(now(), .01, {57}, false);
    }
    cycle.stream(33, {{{57, candidate}}}, .001, {{0.02}}, {}, true);
    std::optional<transport::SendReceipt> ticket;
    bool done = false;
    for (const auto until = now() + 1; !done && now() < until;) {
        for (const auto &[key, index, id, receipt, status] : cycle.drain()) {
            REQUIRE(key == 33);
            if (receipt)
                ticket = receipt;
            done |= status == "done";
        }
        std::this_thread::yield();
    }
    REQUIRE(done);
    REQUIRE(ticket.has_value());
    REQUIRE_FALSE(ticket->result().claimed_at.has_value());
    cycle.cancel_stream(32);
    REQUIRE_FALSE(ticket->completed());
    cycle.cancel_stream(33);
    rig.bus->release_tx_gate();
    REQUIRE(ticket->wait_result_until(transport::Clock::now() + 1s).outcome ==
            transport::SendOutcome::cancelled);
    cycle.replace(1, {{57, .2, now(), {}, Poll::watchdog, false}});
    for (const auto until = now() + 1; rig.bus->sent().size() < 2 && now() < until;)
        std::this_thread::sleep_for(1ms);
    cycle.stop();
    const auto sent = rig.bus->sent();
    REQUIRE(sent.size() >= 2);
    for (size_t i = 1; i < sent.size(); ++i)
        REQUIRE(sent[i].data == hold.data);
}

TEST_CASE("P7 enable seeds the wrist from measurement or a newer dispatched command", "[cycle]") {
    CycleRig rig;
    transport::axis::AxisCycle cycle(rig.device, fake_mixed<test_hold>, {57});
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
    for (const auto &ticket : targets)
        REQUIRE(ticket.wait_until(transport::Clock::now() + 1s).outcome ==
                transport::SendOutcome::dispatched);
    cycle.watchdog(57, false, true, true, measured);
    cycle.replace(1, {{57, .2, now(), {}, Poll::watchdog, false}});
    const auto first_hold = 1 + targets.size();
    for (const auto until = now() + 1; rig.bus->sent().size() <= first_hold && now() < until;)
        std::this_thread::sleep_for(1ms);
    cycle.stop();
    const auto sent = rig.bus->sent();
    REQUIRE(sent.size() > first_hold);
    REQUIRE(sent[first_hold].data[0] == expected);
}

TEST_CASE("A stalled consumer gets all accepted receipts and a bounded terminal failure", "[cycle]") {
    CycleRig rig;
    transport::axis::AxisCycle cycle(rig.device, fake_registers, {51});
    std::atomic<size_t> sampled{0};
    cycle.stream_source(11, 5000, [&](size_t) {
        ++sampled;
        return transport::axis::Waypoint{{{51, {}}}, {0.}};
    }, .0001, {});
    for (const auto until = now() + 3; sampled < 511 && now() < until;)
        std::this_thread::sleep_for(1ms);
    REQUIRE(sampled == 511);
    cycle.stop();
    const auto events = cycle.drain();
    REQUIRE(events.size() == 511);
    REQUIRE(std::get<4>(events.back()) != "done");
    for (size_t i = 0; i + 1 < events.size(); ++i) {
        REQUIRE(std::get<1>(events[i]) == i);
        const auto &ticket = std::get<3>(events[i]);
        REQUIRE(ticket.has_value());
        REQUIRE(ticket->wait_result_until(transport::Clock::now() + 1s).outcome !=
                transport::SendOutcome::pending);
    }
}

TEST_CASE("An overdue Lite probe expires in the queue and polling resumes", "[cycle]") {
    CycleRig rig;
    transport::axis::AxisCycle cycle(rig.device, fake_extended, {51u << 8});
    rig.bus->arm_tx_gate();
    auto blocker = rig.device->submit({{{}}});
    REQUIRE(rig.bus->wait_until_tx_entered(1s));
    can::Message query;
    query.id = 51;
    cycle.replace(1, {{51, .01, now(), query, Poll::credited, false}});
    const auto until = now() + 1;
    while (cycle.poll_stats().at(51).at("busy") == 0 && now() < until)
        std::this_thread::sleep_for(1ms);
    rig.bus->release_tx_gate();
    blocker.wait();
    while (rig.bus->sent().size() < 2 && now() < until)
        std::this_thread::sleep_for(1ms);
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
            if (!std::exchange(first, false))
                return std::vector<can::Message>{};
            can::Message reply;
            reply.id = 0x028000fdU | (id << 8);
            reply.is_extended = true;
            reply.dlc = 8;
            return std::vector<can::Message>{reply};
        });
    }
    transport::axis::AxisCycle cycle(rig.device, fake_extended, routes);
    cycle.grid(now() + .01, .010, ids, false);
    cycle.replace(1, requests);
    const auto end = now() + 1;
    std::array<int, 7> counts{};
    do {
        std::this_thread::sleep_for(5ms);
        counts.fill(0);
        for (const auto &frame : rig.bus->sent())
            ++counts.at((frame.id & 255) - 51);
    } while (*std::min_element(counts.begin(), counts.end()) < 5 && now() < end);
    cycle.stop();
    CHECK(*std::min_element(counts.begin(), counts.end()) >= 5);
    uint64_t yielded = 0;
    for (const auto &[id, stats] : cycle.poll_stats())
        yielded += stats.at("reply_yields");
    CHECK(yielded > 0);
}

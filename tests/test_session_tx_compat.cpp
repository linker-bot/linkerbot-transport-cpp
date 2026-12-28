#include "optional_value.hpp"

#include <array>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <future>
#include <linkerbot/can/fake_transport.hpp>
#include <linkerbot/transport/session.hpp>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
using namespace linkerbot;

namespace {
    struct TxRig {
        can::FakeTransport *fake;
        std::shared_ptr<transport::Session> session;
        TxRig() {
            auto backend = std::make_unique<can::FakeTransport>();
            fake = backend.get();
            session = transport::Session::own(std::move(backend));
        }
        ~TxRig() {
            fake->release_tx_gate();
            session->close();
        }
        [[nodiscard]] transport::SendReceipt
        block_writer(const std::string &endpoint = "blocker") const {
            fake->arm_tx_gate();
            transport::SendOptions options;
            options.endpoint = endpoint;
            auto receipt = session->submit({{{}}}, options);
            REQUIRE(fake->wait_until_tx_entered(2s));
            return receipt;
        }
    };
    struct ReleaseTxGate {
        can::FakeTransport *backend;
        ~ReleaseTxGate() {
            backend->release_tx_gate();
        }
    };
    struct DomainOwner {
        transport::AdmissionDomain domain{transport::AdmissionLimits{}};
        std::shared_ptr<transport::DeviceSession> peer;
    };
    transport::MessageBatch batch(size_t count) {
        transport::MessageBatch result;
        result.frames.resize(count);
        for (auto &frame : result.frames) {
            frame.id = 0x28;
        }
        return result;
    }
    transport::MessageBatch with_id(transport::MessageBatch result, uint32_t id) {
        for (auto &frame : result.frames) {
            frame.id = id;
        }
        return result;
    }
    transport::SendOptions endpoint(const std::string &name) {
        transport::SendOptions options;
        options.endpoint = name;
        return options;
    }
    transport::SendOptions latest(const std::string &name) {
        auto options = endpoint(name);
        options.policy = transport::SendPolicy::latest;
        options.family = "angles";
        return options;
    }
    std::array<transport::SendOptions, 3> unrecognized_send_options(int value) {
        auto policy = latest("target");
        auto deadline = latest("target");
        // Model unrecognized external configuration values deliberately.
        // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
        policy.policy = static_cast<transport::SendPolicy>(value);
        // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
        deadline.deadline_policy = static_cast<transport::DeadlinePolicy>(value);
        auto fifo = deadline;
        fifo.policy = transport::SendPolicy::fifo;
        return {policy, deadline, fifo};
    }
} // namespace

TEST_CASE("Invalid FIFO units leave every scheduling option unchanged", "[session]") {
    TxRig rig;
    transport::SessionOptions original;
    original.tx_capacity = 17;
    original.separate_policy_capacity = true;
    original.fifo_capacity = 13;
    original.latest_capacity = 7;
    original.fifo_unit = transport::CapacityUnit::kFrames;
    original.endpoint_fifo = true;
    original.aging_quantum = 23ms;
    original.send_period = 5us;
    original.max_consecutive_send_errors = 4;
    original.domain_round_robin = true;
    original.max_route_keys = 19;
    original.max_pending_rx = 29;
    original.max_batch_frames = 5;
    rig.session->configure(original);
    for (const int value : {-1, 99}) {
        transport::SessionOptions invalid;
        // Intentionally exercise a value outside the supported configuration set.
        // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
        invalid.fifo_unit = static_cast<transport::CapacityUnit>(value);
        REQUIRE_THROWS_AS(rig.session->configure(invalid), can::ValidationError);
        const auto after = rig.session->options();
        REQUIRE(after.tx_capacity == original.tx_capacity);
        REQUIRE(after.separate_policy_capacity == original.separate_policy_capacity);
        REQUIRE(after.fifo_capacity == original.fifo_capacity);
        REQUIRE(after.latest_capacity == original.latest_capacity);
        REQUIRE(after.fifo_unit == original.fifo_unit);
        REQUIRE(after.endpoint_fifo == original.endpoint_fifo);
        REQUIRE(after.aging_quantum == original.aging_quantum);
        REQUIRE(after.send_period == original.send_period);
        REQUIRE(after.max_consecutive_send_errors == original.max_consecutive_send_errors);
        REQUIRE(after.domain_round_robin == original.domain_round_robin);
        REQUIRE(after.max_route_keys == original.max_route_keys);
        REQUIRE(after.max_pending_rx == original.max_pending_rx);
        REQUIRE(after.max_batch_frames == original.max_batch_frames);
    }
    REQUIRE(rig.session->health().accepted == 0);
    REQUIRE(rig.fake->sent().empty());
    // A valid configuration is still accepted before the first send.
    rig.session->configure(transport::SessionOptions{});
    rig.session->submit(batch(1)).wait();
}

TEST_CASE("Invalid send enums fail before the first admission", "[session]") {
    TxRig rig;
    for (const int value : {-1, 99}) {
        for (const auto &options : unrecognized_send_options(value)) {
            REQUIRE_THROWS_AS(rig.session->submit(batch(1), options), can::ValidationError);
            REQUIRE_THROWS_AS(rig.session->send(batch(1), options), can::ValidationError);
            REQUIRE_THROWS_AS(rig.session->replace_latest_if_pending(batch(1), options),
                              can::ValidationError);
        }
    }
    const auto health = rig.session->health();
    REQUIRE(health.accepted == 0);
    REQUIRE(health.pending_tx == 0);
    REQUIRE(health.queue_high_water == 0);
    REQUIRE(rig.fake->sent().empty());
    rig.session->configure(transport::SessionOptions{});
    rig.session->submit(batch(1)).wait();
}

TEST_CASE("Invalid send enums preserve queued latest work and admission state", "[session]") {
    TxRig rig;
    const ReleaseTxGate release{rig.fake};
    auto active = rig.block_writer();
    auto old = rig.session->submit(batch(1), latest("target"));
    const auto before = rig.session->health();
    for (const int value : {-1, 99}) {
        for (const auto &options : unrecognized_send_options(value)) {
            REQUIRE_THROWS_AS(rig.session->submit(batch(2), options), can::ValidationError);
            REQUIRE_THROWS_AS(rig.session->replace_latest_if_pending(batch(2), options),
                              can::ValidationError);
            const auto after = rig.session->health();
            REQUIRE(after.accepted == before.accepted);
            REQUIRE(after.pending_tx == before.pending_tx);
            REQUIRE(after.pending_fifo == before.pending_fifo);
            REQUIRE(after.pending_latest == before.pending_latest);
            REQUIRE(after.queue_high_water == before.queue_high_water);
            REQUIRE(old.result().outcome == transport::SendOutcome::pending);
            REQUIRE(rig.fake->sent().empty());
        }
    }
    rig.fake->release_tx_gate();
    active.wait();
    old.wait();
    REQUIRE(old.result().outcome == transport::SendOutcome::dispatched);
    REQUIRE(rig.fake->sent().size() == 2);
}

TEST_CASE("Device and owned submissions reject send enums without replacing latest", "[session]") {
    TxRig rig;
    auto device = rig.session->attach_device("target");
    const ReleaseTxGate release{rig.fake};
    auto operation = device->begin_operation();
    rig.fake->arm_tx_gate();
    auto active = device->submit(batch(1));
    REQUIRE(rig.fake->wait_until_tx_entered(2s));
    auto old = device->submit(batch(1), latest("ignored"));
    const auto before = rig.session->health();
    for (const int value : {-1, 99}) {
        for (const auto &options : unrecognized_send_options(value)) {
            REQUIRE_THROWS_AS(device->submit(batch(2), options), can::ValidationError);
            REQUIRE_THROWS_AS(operation.submit(batch(2), options), can::ValidationError);
            REQUIRE_THROWS_AS(device->replace_latest_if_pending(batch(2), options),
                              can::ValidationError);
            REQUIRE(rig.session->health().accepted == before.accepted);
            REQUIRE(rig.session->health().pending_tx == before.pending_tx);
            REQUIRE(rig.session->health().queue_high_water == before.queue_high_water);
            REQUIRE(old.result().outcome == transport::SendOutcome::pending);
            REQUIRE(rig.fake->sent().empty());
        }
    }
    rig.fake->release_tx_gate();
    active.wait();
    old.wait();
    REQUIRE(old.result().outcome == transport::SendOutcome::dispatched);
    REQUIRE(rig.fake->sent().size() == 2);
}

TEST_CASE("Every supported send enum retains valid dispatch", "[session]") {
    TxRig rig;
    for (const auto policy : {transport::SendPolicy::fifo, transport::SendPolicy::latest}) {
        for (const auto deadline :
             {transport::DeadlinePolicy::kExecution, transport::DeadlinePolicy::kStartOnly,
              transport::DeadlinePolicy::kDispatchStart}) {
            auto options = latest("target");
            options.policy = policy;
            options.deadline_policy = deadline;
            rig.session->submit(batch(1), options).wait();
        }
    }
    REQUIRE(rig.fake->sent().size() == 6);
}

TEST_CASE("Rejected device submissions release callback leases outside the gate",
          "[session][regression]") {
    TxRig rig;
    auto config = rig.session->options();
    config.tx_capacity = 1;
    rig.session->configure(config);
    auto device = rig.session->attach_device("arm");
    const auto with_lease = [&] {
        auto options = latest("arm");
        auto lease = std::make_shared<transport::DeviceOperation>(device->begin_operation());
        options.cancel_before_claim = [lease = std::move(lease)] { return !lease; };
        return options;
    };

    REQUIRE_FALSE(device->replace_latest_if_pending(batch(1), with_lease()).has_value());
    REQUIRE(device->health().owned_operations == 0);
    REQUIRE_THROWS_AS(device->submit(batch(0), with_lease()), can::ValidationError);
    REQUIRE(device->health().owned_operations == 0);
    transport::CancellationSource source;
    source.cancel();
    {
        // A moved-from std::function may still own a copy of its capture
        // (libc++ small objects). Drop the caller's copy before checking the device.
        auto cancelled = with_lease();
        cancelled.cancellation = source.token();
        REQUIRE_THROWS_AS(device->submit(batch(1), std::move(cancelled)),
                          transport::CancelledError);
    }
    REQUIRE(device->health().owned_operations == 0);

    const ReleaseTxGate release{rig.fake};
    rig.fake->arm_tx_gate();
    auto active = device->submit(batch(1));
    REQUIRE(rig.fake->wait_until_tx_entered(2s));
    auto waiting = device->submit(batch(1));
    REQUIRE_THROWS_AS(device->submit(batch(1), with_lease()), can::QueueFullError);
    REQUIRE(device->health().owned_operations == 0);
    rig.fake->release_tx_gate();
    active.wait();
    waiting.wait();
    device->submit(batch(1), with_lease()).wait();
    // A successful receipt can wake the caller just before the writer drops
    // its last capture. The lease release notifies independently.
    const auto signal = device->notification();
    const auto until = transport::Clock::now() + 2s;
    while (device->health().owned_operations != 0) {
        const auto revision = signal->revision();
        if (device->health().owned_operations != 0) {
            REQUIRE(signal->wait_until(revision, until));
        }
    }
    device->close_until(until);
}

TEST_CASE("Observer captures can read device health during rejection and retirement",
          "[session][regression]") {
    struct Probe {
        std::weak_ptr<transport::DeviceSession> owner;
        ~Probe() {
            if (auto device = owner.lock()) {
                (void)device->health();
            }
        }
    };
    TxRig rig;
    auto config = rig.session->options();
    config.max_route_keys = 1;
    rig.session->configure(config);
    auto device = rig.session->attach_device("arm");
    std::weak_ptr<Probe> probe;
    const auto make_hook = [&] {
        auto capture = std::make_shared<Probe>();
        capture->owner = device;
        probe = capture;
        return [capture = std::move(capture)](const can::Message &) { (void)capture; };
    };
    const std::vector<transport::RouteRule> rules{{2, 0x7ff, false}};
    SECTION("invalid arguments") {
        REQUIRE_THROWS_AS(device->observe_rules(rules, 0, make_hook()), can::ValidationError);
    }
    SECTION("full registry") {
        device->subscribe_rules(rules);
        REQUIRE_THROWS_AS(device->observe_rules(rules, 1, make_hook()), can::QueueFullError);
    }
    SECTION("retired during another registration") {
        device->observe_rules(rules, 1, make_hook())->close();
        device->subscribe_rules(rules);
    }
    SECTION("retired during device close") {
        device->observe_rules(rules, 1, make_hook());
        device->close_until(transport::Clock::now() + 1s);
    }
    REQUIRE(probe.expired());
}

TEST_CASE("Partially accepted batches preserve device pacing on cancel or expiry",
          "[session][regression]") {
    TxRig rig;
    transport::DeviceOptions profile;
    profile.send_period = 150ms;
    auto device = rig.session->attach_device("arm", profile);
    auto peer = rig.session->attach_device("hand");
    transport::CancellationSource source;
    transport::SendOptions options;
    auto expected = transport::SendOutcome::cancelled;
    SECTION("cancel after the first successful frame") {
        options.cancellation = source.token();
        rig.fake->on_request(0x28, [source](const can::Message &) mutable {
            source.cancel();
            return std::vector<can::Message>{};
        });
    }
    SECTION("deadline expires during the first frame's cooldown") {
        options.deadline = transport::Clock::now() + 70ms;
        expected = transport::SendOutcome::expired;
    }
    auto first = device->submit(batch(2), options);
    auto next = device->submit(with_id(batch(1), 0x29));
    auto other = peer->submit(with_id(batch(1), 0x30));
    const auto limit = transport::Clock::now() + 2s;
    const auto prefix = first.wait_result_until(limit);
    REQUIRE(prefix.outcome == expected);
    REQUIRE(prefix.sent_frames == 1);
    const auto resumed = next.wait_until(limit);
    REQUIRE(test_support::require_value(resumed.claimed_at) -
                test_support::require_value(prefix.claimed_at) >=
            profile.send_period);
    REQUIRE(test_support::require_value(other.wait_until(limit).claimed_order) <
            test_support::require_value(resumed.claimed_order));
    REQUIRE(rig.fake->sent().size() == 3);
}

TEST_CASE("Device pacing delays only its next batch and cancellation ends final cooldown",
          "[session]") {
    TxRig rig;
    transport::DeviceOptions profile;
    profile.send_period = 40ms;
    auto device = rig.session->attach_device("paced", profile);
    auto first = device->submit(batch(1));
    auto second = device->submit(batch(1));
    REQUIRE_THROWS_AS(second.wait_result_until(transport::Clock::now() + 5ms), can::TimeoutError);
    first.wait();
    second.wait();
    REQUIRE(rig.fake->sent().size() == 2);
}

TEST_CASE("An external cancellation ends idle receipt cooldown but preserves device pacing",
          "[session][regression]") {
    TxRig rig;
    transport::DeviceOptions profile;
    profile.send_period = 1s;
    auto device = rig.session->attach_device("paced", profile);
    transport::CancellationSource source;
    transport::SendOptions options;
    options.cancellation = source.token();
    auto receipt = device->submit(batch(1), options);
    const auto signal = device->notification();
    const auto deadline = transport::Clock::now() + 2s;
    while (receipt.result().sent_frames == 0) {
        const auto revision = signal->revision();
        if (receipt.result().sent_frames == 0) {
            REQUIRE(signal->wait_until(revision, deadline));
        }
    }
    // Let the sole writer go idle with nothing except this cooling job.
    std::this_thread::sleep_for(10ms);
    REQUIRE_FALSE(receipt.completed());
    source.cancel();
    const auto result = receipt.wait_result_until(transport::Clock::now() + 200ms);
    REQUIRE(result.outcome == transport::SendOutcome::dispatched);
    REQUIRE(result.sent_frames == 1);
    REQUIRE(result.dispatch_completed_frames == 1);

    auto first = device->submit(batch(1));
    options = {};
    options.deadline = transport::Clock::now() + 20ms;
    options.priority = 100;
    auto later = device->submit(batch(1), options);
    transport::CancellationSource waiting;
    options = {};
    options.cancellation = waiting.token();
    auto withdrawn = device->submit(batch(1), options);
    waiting.cancel();
    // Neither a cancellation nor an ordinary expiry requires a claim.
    const auto limit = transport::Clock::now() + 200ms;
    const auto expired = later.wait_result_until(limit);
    const auto cancelled = withdrawn.wait_result_until(limit);
    REQUIRE(expired.outcome == transport::SendOutcome::expired);
    REQUIRE_FALSE(expired.claimed_at.has_value());
    REQUIRE(cancelled.outcome == transport::SendOutcome::cancelled);
    REQUIRE_FALSE(cancelled.claimed_at.has_value());
    REQUIRE(device->health().pending_fifo == 1);
    REQUIRE_FALSE(first.completed());

    // Dispatch-start deadlines still require the FIFO turn and record a claim.
    options = {};
    options.deadline_policy = transport::DeadlinePolicy::kDispatchStart;
    options.deadline = transport::Clock::now() + 10ms;
    auto dispatch = device->submit(batch(1), options);
    REQUIRE_THROWS_AS(dispatch.wait_result_until(transport::Clock::now() + 30ms),
                      can::TimeoutError);
    REQUIRE(device->cancel_pending({first}) == 1);
    const auto missed = dispatch.wait_result_until(transport::Clock::now() + 200ms);
    REQUIRE(missed.outcome == transport::SendOutcome::expired);
    REQUIRE(missed.claimed_at.has_value());
    REQUIRE(rig.fake->sent().size() == 1);
}

TEST_CASE("Dispatch-start deadlines record claim and stop applying after dispatch entry",
          "[session]") {
    TxRig rig;
    auto blocker = rig.block_writer();
    auto options = endpoint("expired");
    options.deadline_policy = transport::DeadlinePolicy::kDispatchStart;
    options.deadline = transport::Clock::now() + 5ms;
    auto expired = rig.session->submit(batch(1), options);
    std::this_thread::sleep_for(10ms);
    rig.fake->release_tx_gate();
    blocker.wait();
    auto result = expired.wait_result_until(transport::Clock::now() + 2s);
    REQUIRE(result.outcome == transport::SendOutcome::expired);
    REQUIRE(result.claimed_order.has_value());
    REQUIRE(test_support::require_value(result.claimed_order) > 0);
    REQUIRE(result.sent_frames == 0);
    options.deadline = transport::Clock::now() + 5ms;
    auto delayed = batch(2);
    delayed.initial_delay = 10ms;
    auto accepted = rig.session->submit(delayed, options);
    accepted.wait();
    REQUIRE(accepted.result().sent_frames == 2);
}

TEST_CASE("Owned operation moves retain registration and reject foreign-thread submission",
          "[session]") {
    TxRig rig;
    auto device = rig.session->attach_device("owned");
    transport::DeviceOperation empty;
    REQUIRE_THROWS_AS(empty.submit(batch(1)), can::ValidationError);
    auto operation = device->begin_operation();
    auto moved = std::move(operation);
    // A moved-from operation is specified to be empty and reject submission.
    // NOLINTNEXTLINE(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
    REQUIRE_THROWS_AS(operation.submit(batch(1)), can::ValidationError);
    auto foreign = std::async(std::launch::async, [&] {
        REQUIRE_THROWS_AS(moved.submit(batch(1)), can::ValidationError);
    });
    foreign.get();
    empty = std::move(moved);
    empty.submit(batch(1)).wait();
    REQUIRE(device->health().owned_operations == 1);
    REQUIRE_THROWS_AS(device->close_until(transport::Clock::now()), can::ValidationError);
    empty = transport::DeviceOperation{};
    REQUIRE(device->health().owned_operations == 0);
    device->close_until(transport::Deadline::max());
}

TEST_CASE("Session SDK capacity atomically admits frame groups separately from latest slots",
          "[session]") {
    TxRig rig;
    transport::SessionOptions options;
    options.separate_policy_capacity = true;
    options.fifo_unit = transport::CapacityUnit::kFrames;
    options.fifo_capacity = 7;
    options.latest_capacity = 1;
    rig.session->configure(options);
    auto blocker = rig.block_writer();
    auto group = rig.session->submit(batch(7), endpoint("arm"));
    REQUIRE_THROWS_AS(rig.session->submit(batch(1), endpoint("arm")), can::QueueFullError);
    auto target = rig.session->submit(batch(2), latest("hand"));
    REQUIRE_THROWS_AS(rig.session->submit(batch(1), latest("other")), can::QueueFullError);
    auto replacement = rig.session->replace_latest_if_pending(batch(3), latest("hand"));
    REQUIRE(replacement.has_value());
    REQUIRE(target.wait_result_until(transport::Clock::now()).outcome ==
            transport::SendOutcome::superseded);
    REQUIRE_THROWS_AS(target.wait(), transport::CancelledError);
    auto health = rig.session->health();
    REQUIRE(health.pending_fifo == 7);
    REQUIRE(health.pending_latest == 1);
    REQUIRE(health.in_flight);
    REQUIRE(health.in_flight_frames == 1);
    REQUIRE(health.accepted == 4);
    REQUIRE(health.superseded == 1);
    REQUIRE(health.rejected_full == 2);
    REQUIRE(health.oldest_pending_age.has_value());
    rig.fake->release_tx_gate();
    blocker.wait();
    group.wait();
    test_support::require_value(replacement).wait();
    REQUIRE(rig.fake->sent().size() == 11);
    REQUIRE(rig.session->health().pending_fifo == 0);
    REQUIRE(rig.session->health().dispatched == 3);
}

TEST_CASE("Session SDK batch capacity charges one unit for a multi-frame request", "[session]") {
    TxRig rig;
    transport::SessionOptions options;
    options.separate_policy_capacity = true;
    options.fifo_capacity = 1;
    rig.session->configure(options);
    auto blocker = rig.block_writer();
    auto group = rig.session->submit(batch(7));
    REQUIRE(rig.session->health().pending_fifo == 1);
    REQUIRE_THROWS_AS(rig.session->submit(batch(1)), can::QueueFullError);
    rig.fake->release_tx_gate();
    blocker.wait();
    group.wait();
}

TEST_CASE("Plain FIFO sessions retire idle endpoint history without losing active turns",
          "[session][regression]") {
    TxRig rig;
    auto config = rig.session->options();
    config.endpoint_fifo = true;
    config.aging_quantum = 1h;
    rig.session->configure(config);
    rig.session->submit(batch(1), endpoint("a")).wait();
    auto gate = rig.block_writer();
    // After draining, A and B start even. Once A runs, B gets its turn
    // before A's second request because the still-active A keeps its history.
    auto first = rig.session->submit(batch(1), endpoint("a"));
    auto next = rig.session->submit(batch(1), endpoint("a"));
    auto peer = rig.session->submit(batch(1), endpoint("b"));
    rig.fake->release_tx_gate();
    gate.wait();
    first.wait();
    next.wait();
    peer.wait();
    const auto peer_order = test_support::require_value(peer.result().claimed_order);
    REQUIRE(test_support::require_value(first.result().claimed_order) < peer_order);
    REQUIRE(peer_order < test_support::require_value(next.result().claimed_order));
}

TEST_CASE("Session conditional latest replacement never queues behind a claimed request",
          "[session]") {
    TxRig rig;
    rig.fake->arm_tx_gate();
    auto claimed = rig.session->submit(batch(1), latest("hand"));
    REQUIRE(rig.fake->wait_until_tx_entered(2s));
    const auto before = rig.session->health().accepted;
    REQUIRE_FALSE(rig.session->replace_latest_if_pending(batch(1), latest("hand")));
    REQUIRE(rig.session->health().accepted == before);
    REQUIRE_THROWS_AS(rig.session->replace_latest_if_pending(batch(1), endpoint("hand")),
                      can::ValidationError);
    const auto revision = claimed.notification()->revision();
    REQUIRE(claimed.result().claimed_order.has_value());
    rig.fake->release_tx_gate();
    claimed.wait();
    REQUIRE(claimed.notification()->wait_until(revision, transport::Clock::now()));
    REQUIRE(rig.fake->sent().size() == 1);
}

TEST_CASE("An observed fault cancels queued motion before claim even on observer overflow",
          "[session]") {
    TxRig rig;
    auto arm = rig.session->attach_device("arm");
    auto peer = rig.session->attach_device("peer");
    auto owner = arm->subscribe_routes({{0x21, false}});
    auto revision = std::make_shared<std::atomic<unsigned>>(0);
    auto tap = arm->observe_rules({{0x21, 0x7ff, false}}, 1, [revision](const can::Message &m) {
        if (m.dlc == 1 && m.data[0] != 0) {
            ++*revision;
        }
    });
    const ReleaseTxGate release{rig.fake};
    rig.fake->arm_tx_gate();
    auto active = peer->submit(batch(1));
    REQUIRE(rig.fake->wait_until_tx_entered(2s));
    transport::SendOptions options;
    options.cancel_before_claim = [revision] { return revision->load() != 0; };
    auto target = arm->submit(batch(1), options);
    can::Message status;
    status.id = 0x21;
    status.dlc = 1;
    rig.fake->inject(status);
    status.data[0] = 1;
    rig.fake->inject(status);
    REQUIRE(owner->receive_until(transport::Clock::now() + 2s).has_value());
    REQUIRE(owner->receive_until(transport::Clock::now() + 2s).has_value());
    REQUIRE(revision->load() == 1);
    rig.fake->release_tx_gate();
    active.wait();
    const auto result = target.wait_result_until(transport::Clock::now() + 2s);
    REQUIRE(result.outcome == transport::SendOutcome::cancelled);
    REQUIRE_FALSE(result.claimed_order.has_value());
    REQUIRE(tap->health().overflow == 1);
    arm->submit(batch(1)).wait();
    REQUIRE(rig.fake->sent().size() == 2);
}

TEST_CASE("Device cancellation selects queued receipts and preserves claimed and peer work",
          "[session]") {
    TxRig rig;
    auto arm = rig.session->attach_device("arm");
    auto hand = rig.session->attach_device("hand");
    auto bridge = std::make_shared<transport::ChangeSignal>();
    arm->set_device_notification(bridge);
    const auto idle = bridge->revision();
    const ReleaseTxGate release{rig.fake};
    rig.fake->arm_tx_gate();
    auto active = arm->submit(with_id(batch(3), 0x30));
    REQUIRE(rig.fake->wait_until_tx_entered(2s));
    auto motion = arm->submit(batch(2));
    auto peer = hand->submit(with_id(batch(1), 0x31));
    auto target = arm->submit(batch(1), latest("ignored"));
    auto read = arm->submit(with_id(batch(1), 0x32));
    const auto signal = motion.notification();
    const auto revision = signal->revision();
    REQUIRE(bridge->revision() == idle);
    REQUIRE(arm->cancel_pending({motion, active, target, peer, motion, {}}) == 2);
    REQUIRE(signal->wait_until(revision, transport::Clock::now()));
    REQUIRE(bridge->wait_until(idle, transport::Clock::now()));
    REQUIRE(arm->cancel_pending({motion, target, peer}) == 0);
    REQUIRE(arm->cancel_pending({}) == 0);
    for (const auto &receipt : {motion, target}) {
        const auto result = receipt.wait_result_until(transport::Clock::now());
        REQUIRE(result.outcome == transport::SendOutcome::cancelled);
        REQUIRE_FALSE(result.claimed_at.has_value());
        REQUIRE(result.completed_at.has_value());
        REQUIRE(result.sent_frames == 0);
        REQUIRE(result.dispatch_completed_frames == 0);
        REQUIRE_THROWS_AS(receipt.wait(), transport::CancelledError);
    }
    REQUIRE(rig.session->health().cancelled == 2);
    REQUIRE_FALSE(active.completed());
    REQUIRE_FALSE(peer.completed());
    REQUIRE_FALSE(read.completed());
    rig.fake->release_tx_gate();
    active.wait();
    peer.wait();
    read.wait();
    REQUIRE(active.result().sent_frames == 3);
    const auto sent = rig.fake->sent();
    REQUIRE(sent.size() == 5);
    REQUIRE(sent[3].id == 0x31);
    REQUIRE(sent[4].id == 0x32);
    arm->close_until(transport::Deadline::max());
    REQUIRE(arm->cancel_pending({active, read}) == 0);
}

TEST_CASE("Device cancellation frees admission and age without cancelling a replacement",
          "[session]") {
    TxRig rig;
    transport::DeviceOptions profile;
    profile.admission_domain = std::make_shared<transport::AdmissionDomain>(
        transport::AdmissionLimits{2, 1, transport::CapacityUnit::kFrames});
    auto arm = rig.session->attach_device("arm", profile);
    auto hand = rig.session->attach_device("hand");
    const ReleaseTxGate release{rig.fake};
    rig.fake->arm_tx_gate();
    auto active = hand->submit(batch(1));
    REQUIRE(rig.fake->wait_until_tx_entered(2s));
    auto operation = arm->begin_operation();
    auto queued = operation.submit(batch(2));
    REQUIRE_THROWS_AS(arm->submit(batch(1)), can::QueueFullError);
    auto old = arm->submit(batch(1), latest("ignored"));
    auto replacement = arm->submit(batch(1), latest("ignored"));
    REQUIRE(arm->cancel_pending({old, queued}) == 1);
    REQUIRE(old.result().outcome == transport::SendOutcome::superseded);
    REQUIRE_FALSE(replacement.completed());
    REQUIRE(arm->health().oldest_pending == replacement.result().accepted_at);
    REQUIRE(arm->cancel_pending({replacement}) == 1);
    REQUIRE_FALSE(arm->health().oldest_pending.has_value());
    auto admitted = operation.submit(batch(2));
    rig.fake->release_tx_gate();
    active.wait();
    admitted.wait();
}

TEST_CASE("Session receipt result waits retain failure without changing legacy throwing waits",
          "[session]") {
    TxRig rig;
    rig.fake->fail_writes("expected failure");
    auto failed = rig.session->submit(batch(1));
    auto result = failed.wait_result_until(transport::Deadline::max());
    REQUIRE(result.outcome == transport::SendOutcome::failed);
    REQUIRE(result.error != nullptr);
    REQUIRE_THROWS_AS(failed.wait(), can::TransportIOError);
    transport::SendReceipt empty;
    REQUIRE_THROWS_AS(empty.wait_result_until(transport::Clock::now()), can::ValidationError);
}

TEST_CASE(
    "Session endpoint stop removes waiting work and drains a claimed batch without truncation",
    "[session]") {
    TxRig rig;
    rig.fake->arm_tx_gate();
    auto active = rig.session->submit(with_id(batch(3), 0x30), endpoint("left"));
    REQUIRE(rig.fake->wait_until_tx_entered(2s));
    auto dropped = rig.session->submit(with_id(batch(1), 0x31), endpoint("left"));
    auto retained = rig.session->submit(with_id(batch(1), 0x32), endpoint("right"));
    // A bounded timeout leaves the admission gate closed, retaining drain ownership.
    REQUIRE_THROWS_AS(rig.session->stop_endpoint("left", transport::Clock::now()),
                      can::TimeoutError);
    REQUIRE(dropped.wait_result_until(transport::Clock::now()).outcome ==
            transport::SendOutcome::cancelled);
    REQUIRE_THROWS_AS(rig.session->submit(batch(1), endpoint("left")), can::ClosedError);
    REQUIRE_THROWS_AS(rig.session->resume_endpoint("left"), can::ValidationError);
    rig.fake->release_tx_gate();
    active.wait();
    REQUIRE(rig.session->stop_endpoint("left", transport::Deadline::max()) == 0);
    retained.wait();
    REQUIRE(rig.fake->sent().size() == 4);
    REQUIRE(active.result().sent_frames == 3);
    rig.session->resume_endpoint("left");
    rig.session->submit(batch(1), endpoint("left")).wait();
    REQUIRE(rig.session->stop_endpoint("unused", transport::Deadline::max()) == 0);
    rig.session->close();
    REQUIRE_THROWS_AS(rig.session->resume_endpoint("left"), can::ClosedError);
}

TEST_CASE("Session endpoint stop releases the queue lock while awaiting a claimed send",
          "[session]") {
    TxRig rig;
    auto active = rig.block_writer("left");
    auto dropped = rig.session->submit(batch(1), endpoint("left"));
    auto stopper = std::async(std::launch::async, [&] {
        return rig.session->stop_endpoint("left", transport::Clock::now() + 2s);
    });
    const auto cancelled = dropped.wait_result_until(transport::Clock::now() + 1s);
    auto other = rig.session->submit(batch(1), endpoint("right"));
    rig.fake->release_tx_gate();
    REQUIRE(cancelled.outcome == transport::SendOutcome::cancelled);
    REQUIRE(stopper.wait_for(2s) == std::future_status::ready);
    REQUIRE(stopper.get() == 1);
    active.wait();
    other.wait();
}

TEST_CASE("Session generation and oldest in-flight age are checked during admission", "[session]") {
    TxRig rig;
    auto stale = endpoint("arm");
    stale.expected_generation = rig.session->health().generation + 1;
    REQUIRE_THROWS_AS(rig.session->submit(batch(1), stale), can::ClosedError);
    stale.expected_generation = rig.session->health().generation;
    stale.max_pending_age = 0us;
    REQUIRE_THROWS_AS(rig.session->submit(batch(1), stale), can::ValidationError);
    auto active = rig.block_writer();
    stale.max_pending_age = 1us;
    // Gate entry proves the existing request is in flight, and its age remains
    // part of admission even though it no longer occupies waiting FIFO capacity.
    std::this_thread::sleep_for(1ms);
    REQUIRE_THROWS_AS(rig.session->submit(batch(7), stale), can::TimeoutError);
    REQUIRE(rig.session->health().rejected_stale == 1);
    rig.fake->release_tx_gate();
    active.wait();
    rig.session->submit(batch(1), stale).wait();
}

TEST_CASE("Session endpoint age excludes unrelated claimed and queued work", "[session]") {
    TxRig rig;
    auto active = rig.block_writer("hand");
    auto waiting = rig.session->submit(batch(1), endpoint("hand"));
    auto arm = endpoint("arm");
    arm.max_pending_age = 1us;
    std::this_thread::sleep_for(1ms);
    REQUIRE_THROWS_AS(rig.session->submit(batch(1), arm), can::TimeoutError);
    arm.pending_age_scope = transport::PendingAgeScope::kEndpoint;
    auto accepted = rig.session->submit(batch(7), arm);
    std::this_thread::sleep_for(1ms);
    REQUIRE_THROWS_AS(rig.session->submit(batch(1), arm), can::TimeoutError);
    REQUIRE(rig.session->health().rejected_stale == 2);
    rig.fake->release_tx_gate();
    active.wait();
    waiting.wait();
    accepted.wait();
}

TEST_CASE("Session endpoint age includes its own claimed work", "[session]") {
    TxRig rig;
    auto active = rig.block_writer("arm");
    auto arm = endpoint("arm");
    arm.max_pending_age = 1us;
    arm.pending_age_scope = transport::PendingAgeScope::kEndpoint;
    std::this_thread::sleep_for(1ms);
    REQUIRE_THROWS_AS(rig.session->submit(batch(1), arm), can::TimeoutError);
    auto hand = arm;
    hand.endpoint = "hand";
    auto accepted = rig.session->submit(batch(1), hand);
    rig.fake->release_tx_gate();
    active.wait();
    accepted.wait();
}

TEST_CASE("Device pending age distinguishes its default from explicit Session scope", "[session]") {
    TxRig rig;
    auto peer = rig.session->attach_device("peer");
    auto device = rig.session->attach_device("device");
    const ReleaseTxGate release{rig.fake};
    rig.fake->arm_tx_gate();
    auto active = peer->submit(batch(1));
    REQUIRE(rig.fake->wait_until_tx_entered(2s));
    auto queued = peer->submit(batch(1));
    std::this_thread::sleep_for(2ms);
    transport::SendOptions options;
    options.max_pending_age = 1us;
    SECTION("omitted scope retains the device default") {
        auto accepted = device->submit(batch(1), options);
        REQUIRE_FALSE(accepted.completed());
        // The default still includes this device's own waiting work.
        std::this_thread::sleep_for(2ms);
        REQUIRE_THROWS_AS(device->submit(batch(1), options), can::TimeoutError);
    }
    SECTION("explicit default resolves to the device endpoint") {
        options.pending_age_scope = transport::PendingAgeScope::kDefault;
        auto accepted = device->submit(batch(1), options);
        REQUIRE_FALSE(accepted.completed());
    }
    SECTION("explicit endpoint excludes the peer") {
        options.pending_age_scope = transport::PendingAgeScope::kEndpoint;
        auto accepted = device->submit(batch(1), options);
        REQUIRE_FALSE(accepted.completed());
    }
    SECTION("explicit Session includes the peer") {
        options.pending_age_scope = transport::PendingAgeScope::kSession;
        REQUIRE_THROWS_AS(device->submit(batch(1), options), can::TimeoutError);
        REQUIRE(rig.session->health().accepted == 2);
    }
    rig.fake->release_tx_gate();
    active.wait();
    queued.wait();
}

TEST_CASE("Explicit device domain age includes only the selected domain", "[session]") {
    TxRig rig;
    transport::DeviceOptions shared;
    shared.admission_domain =
        std::make_shared<transport::AdmissionDomain>(transport::AdmissionLimits{});
    auto peer = rig.session->attach_device("peer", shared);
    auto same_domain = rig.session->attach_device("same", shared);
    transport::DeviceOptions separate;
    separate.admission_domain =
        std::make_shared<transport::AdmissionDomain>(transport::AdmissionLimits{});
    auto other_domain = rig.session->attach_device("other", separate);
    const ReleaseTxGate release{rig.fake};
    rig.fake->arm_tx_gate();
    auto active = peer->submit(batch(1));
    REQUIRE(rig.fake->wait_until_tx_entered(2s));
    std::this_thread::sleep_for(2ms);
    transport::SendOptions options;
    options.max_pending_age = 1us;
    options.pending_age_scope = transport::PendingAgeScope::kAdmissionDomain;
    REQUIRE_THROWS_AS(same_domain->submit(batch(1), options), can::TimeoutError);
    auto accepted = other_domain->submit(batch(1), options);
    REQUIRE_FALSE(accepted.completed());
    rig.fake->release_tx_gate();
    active.wait();
    accepted.wait();
}

TEST_CASE("Device scope selection applies to owned work and conditional replacement", "[session]") {
    TxRig rig;
    auto peer = rig.session->attach_device("peer");
    auto device = rig.session->attach_device("device");
    const ReleaseTxGate release{rig.fake};
    rig.fake->arm_tx_gate();
    auto active = peer->submit(batch(1));
    REQUIRE(rig.fake->wait_until_tx_entered(2s));
    // Leave room for local submissions while making the peer older than the budget.
    std::this_thread::sleep_for(200ms);
    auto options = latest("ignored");
    options.max_pending_age = 100ms;
    auto old = device->submit(batch(1), options);
    options.pending_age_scope = transport::PendingAgeScope::kSession;
    REQUIRE_THROWS_AS(device->replace_latest_if_pending(batch(2), options), can::TimeoutError);
    REQUIRE_FALSE(old.completed());
    auto operation = device->begin_operation();
    REQUIRE_THROWS_AS(operation.submit(batch(1), options), can::TimeoutError);
    options.pending_age_scope = transport::PendingAgeScope::kDefault;
    auto replacement = device->replace_latest_if_pending(batch(2), options);
    REQUIRE(replacement.has_value());
    REQUIRE(old.result().outcome == transport::SendOutcome::superseded);
    options.policy = transport::SendPolicy::fifo;
    auto owned = operation.submit(batch(1), options);
    rig.fake->release_tx_gate();
    active.wait();
    test_support::require_value(replacement).wait();
    owned.wait();
}

TEST_CASE("Explicit device Session age includes a peer's final cooldown", "[session]") {
    TxRig rig;
    transport::DeviceOptions paced;
    paced.send_period = 1h;
    auto peer = rig.session->attach_device("peer", paced);
    auto device = rig.session->attach_device("device");
    auto cooling = peer->submit(batch(1));
    const auto signal = peer->notification();
    const auto deadline = transport::Clock::now() + 2s;
    while (cooling.result().sent_frames == 0) {
        const auto revision = signal->revision();
        if (cooling.result().sent_frames != 0) {
            break;
        }
        REQUIRE(signal->wait_until(revision, deadline));
    }
    REQUIRE_FALSE(cooling.completed());
    std::this_thread::sleep_for(2ms);
    transport::SendOptions options;
    options.max_pending_age = 1us;
    options.pending_age_scope = transport::PendingAgeScope::kSession;
    REQUIRE_THROWS_AS(device->submit(batch(1), options), can::TimeoutError);
    options.pending_age_scope = transport::PendingAgeScope::kDefault;
    device->submit(batch(1), options).wait();
    REQUIRE(peer->cancel_pending({cooling}) == 0);
    REQUIRE_FALSE(cooling.completed());
    peer->close_until(deadline);
    cooling.wait();
}

TEST_CASE("Session default age remains whole Session with stable explicit scope values",
          "[session]") {
    static_assert(static_cast<int>(transport::PendingAgeScope::kSession) == 0);
    static_assert(static_cast<int>(transport::PendingAgeScope::kEndpoint) == 1);
    static_assert(static_cast<int>(transport::PendingAgeScope::kAdmissionDomain) == 2);
    TxRig rig;
    const ReleaseTxGate release{rig.fake};
    auto active = rig.block_writer("peer");
    std::this_thread::sleep_for(2ms);
    auto options = endpoint("device");
    options.max_pending_age = 1us;
    SECTION("default options") {
        REQUIRE_THROWS_AS(rig.session->submit(batch(1), options), can::TimeoutError);
    }
    SECTION("explicit default") {
        options.pending_age_scope = transport::PendingAgeScope::kDefault;
        REQUIRE_THROWS_AS(rig.session->submit(batch(1), options), can::TimeoutError);
    }
    SECTION("explicit Session") {
        options.pending_age_scope = transport::PendingAgeScope::kSession;
        REQUIRE_THROWS_AS(rig.session->submit(batch(1), options), can::TimeoutError);
    }
    rig.fake->release_tx_gate();
    active.wait();
}

TEST_CASE("Session admission domains share request limits and isolate frame budgets", "[session]") {
    TxRig rig;
    auto blocker = rig.block_writer();
    auto hands = std::make_shared<transport::AdmissionDomain>(
        transport::AdmissionLimits{1, 1, transport::CapacityUnit::kBatches});
    auto arms = std::make_shared<transport::AdmissionDomain>(
        transport::AdmissionLimits{7, 1, transport::CapacityUnit::kFrames});
    auto left = endpoint("left");
    left.admission_domain = hands;
    auto right = endpoint("right");
    right.admission_domain = hands;
    auto arm = endpoint("arm");
    arm.admission_domain = arms;
    auto hand_request = rig.session->submit(batch(3), left);
    REQUIRE_THROWS_AS(rig.session->submit(batch(1), right), can::QueueFullError);
    auto targets = rig.session->submit(batch(7), arm);
    REQUIRE_THROWS_AS(rig.session->submit(batch(1), arm), can::QueueFullError);
    auto replaceable = latest("left");
    replaceable.admission_domain = hands;
    auto old = rig.session->submit(batch(1), replaceable);
    auto replacement = rig.session->replace_latest_if_pending(batch(2), replaceable);
    REQUIRE(replacement.has_value());
    REQUIRE(old.wait_result_until(transport::Clock::now()).outcome ==
            transport::SendOutcome::superseded);
    replaceable.endpoint = "right";
    REQUIRE_THROWS_AS(rig.session->submit(batch(1), replaceable), can::QueueFullError);
    rig.session->cancel_endpoint("left");
    auto released = rig.session->submit(batch(1), right);
    rig.fake->release_tx_gate();
    blocker.wait();
    targets.wait();
    released.wait();
    REQUIRE(hand_request.completed());
    REQUIRE(rig.session->health().rejected_full == 3);
}

TEST_CASE("Session global capacity still limits independent admission domains", "[session]") {
    TxRig rig;
    transport::SessionOptions settings;
    settings.tx_capacity = 1;
    rig.session->configure(settings);
    auto blocker = rig.block_writer();
    auto first = endpoint("first");
    first.admission_domain =
        std::make_shared<transport::AdmissionDomain>(transport::AdmissionLimits{});
    auto second = endpoint("second");
    second.admission_domain =
        std::make_shared<transport::AdmissionDomain>(transport::AdmissionLimits{});
    auto queued = rig.session->submit(batch(1), first);
    REQUIRE_THROWS_AS(rig.session->submit(batch(1), second), can::QueueFullError);
    rig.fake->release_tx_gate();
    blocker.wait();
    queued.wait();
}

TEST_CASE("Admission domains validate immutable limits", "[session]") {
    // Model an enum received from a runtime configuration boundary.
    volatile int invalid_enum = 99;
    // Intentionally exercise validation of an unrecognized configuration value.
    // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
    const auto invalid_unit = static_cast<transport::CapacityUnit>(invalid_enum);
    REQUIRE_THROWS_AS(transport::AdmissionDomain(transport::AdmissionLimits{0, 1}),
                      can::ValidationError);
    REQUIRE_THROWS_AS(transport::AdmissionDomain(transport::AdmissionLimits{1, 0}),
                      can::ValidationError);
    REQUIRE_THROWS_AS(transport::AdmissionDomain(transport::AdmissionLimits{1, 1, invalid_unit}),
                      can::ValidationError);
    const transport::AdmissionDomain domain({7, 2, transport::CapacityUnit::kFrames});
    REQUIRE(domain.limits().fifo_capacity == 7);
    REQUIRE(domain.limits().latest_capacity == 2);
    REQUIRE(domain.limits().fifo_unit == transport::CapacityUnit::kFrames);
    TxRig rig;
    auto invalid = endpoint("arm");
    // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
    invalid.pending_age_scope = static_cast<transport::PendingAgeScope>(invalid_enum);
    REQUIRE_THROWS_AS(rig.session->submit(batch(1), invalid), can::ValidationError);
}

TEST_CASE("Device sessions isolate admission routes and retryable drain", "[session]") {
    TxRig rig;
    REQUIRE_THROWS_AS(rig.session->attach_device(""), can::ValidationError);
    auto left = rig.session->attach_device("left");
    auto right = rig.session->attach_device("right");
    REQUIRE_THROWS_AS(rig.session->submit(batch(1)), can::ValidationError);
    REQUIRE(left->generation() == rig.session->health().generation);
    REQUIRE_FALSE(left->closed());
    REQUIRE_THROWS_AS(rig.session->attach_device("left"), can::ValidationError);
    auto left_inbox = left->subscribe_routes({{0x28, false}});
    auto right_inbox = right->subscribe_routes({{0x29, false}});
    rig.fake->arm_tx_gate();
    auto active = left->submit(batch(3));
    REQUIRE(rig.fake->wait_until_tx_entered(2s));
    auto pending = left->submit(batch(1));
    auto retained = right->submit(batch(1));
    REQUIRE_THROWS_AS(left->close_until(transport::Clock::now()), can::TimeoutError);
    REQUIRE_FALSE(left->closed());
    REQUIRE_THROWS_AS(left->submit(batch(1)), can::ClosedError);
    REQUIRE_THROWS_AS(left->subscribe_routes({{0x30, false}}), can::ClosedError);
    REQUIRE_THROWS_AS(rig.session->attach_device("left"), can::ValidationError);
    REQUIRE(pending.completed());
    rig.fake->release_tx_gate();
    active.wait();
    retained.wait();
    left->close_until(transport::Deadline::max());
    left->close_until(transport::Clock::now());
    REQUIRE(left->closed());
    REQUIRE(left_inbox->health().closed);
    REQUIRE_FALSE(right_inbox->health().closed);
    REQUIRE(rig.session->health().open);
    auto replacement = rig.session->attach_device("left");
    replacement->subscribe_routes({{0x28, false}});
    replacement->submit(batch(1)).wait();
    right->submit(batch(1)).wait();
}

TEST_CASE("Device resubscription releases closed inboxes while preserving live routes",
          "[session]") {
    TxRig rig;
    auto arm = rig.session->attach_device("arm");
    auto hand = rig.session->attach_device("hand");
    auto peer = hand->subscribe_routes({{0x29, false}});
    auto live = arm->subscribe_routes({{0x30, false}});
    std::weak_ptr<transport::RouteInbox> previous;
    for (int cycle = 0; cycle < 3; ++cycle) {
        auto inbox = arm->subscribe_routes({{0x28, false}});
        REQUIRE(previous.expired());
        previous = inbox;
        inbox->close();
        inbox.reset();
        auto masked = arm->subscribe_rules({{0x28, 0x7ff, false}});
        REQUIRE(previous.expired());
        previous = masked;
        masked->close();
        masked.reset();
        auto tap = arm->observe_rules({{0x20, 0x7f0, false}}, 1);
        REQUIRE(previous.expired());
        previous = tap;
        tap->close();
        REQUIRE(rig.session->health().route_count == 2);
    }
    arm->close_until(transport::Deadline::max());
    REQUIRE(previous.expired());
    REQUIRE(live->health().closed);
    REQUIRE_FALSE(peer->health().closed);
}

TEST_CASE("Device sessions retain native latest and generation checks", "[session]") {
    can::FakeTransport *backend = nullptr;
    auto session = transport::Session::create([&] {
        auto fresh = std::make_unique<can::FakeTransport>();
        backend = fresh.get();
        return fresh;
    });
    auto device = session->attach_device("arm");
    auto options = latest("ignored");
    REQUIRE_FALSE(device->replace_latest_if_pending(batch(1), options));
    REQUIRE_THROWS_AS(device->replace_latest_if_pending(batch(1), {}), can::ValidationError);
    backend->arm_tx_gate();
    auto active = device->submit(batch(1));
    REQUIRE(backend->wait_until_tx_entered(2s));
    auto old = device->submit(batch(1), options);
    auto replacement = device->replace_latest_if_pending(batch(2), options);
    REQUIRE(replacement.has_value());
    REQUIRE(old.wait_result_until(transport::Clock::now()).outcome ==
            transport::SendOutcome::superseded);
    backend->release_tx_gate();
    active.wait();
    test_support::require_value(replacement).wait();
    const auto generation = session->health().generation;
    REQUIRE(session->recover(generation) != generation);
    REQUIRE_THROWS_AS(device->submit(batch(1)), can::ClosedError);
    REQUIRE_THROWS_AS(device->subscribe_routes({{0x28, false}}), can::ClosedError);
    device->close_until(transport::Deadline::max());
    session->close();
    REQUIRE_THROWS_AS(session->attach_device("closed"), can::ClosedError);
}

TEST_CASE("Legacy route history survives registry cleanup", "[session]") {
    TxRig rig;
    auto inbox = rig.session->subscribe_routes({{0x28, false}});
    inbox->close();
    REQUIRE(rig.session->health().route_count == 0);
    REQUIRE_THROWS_AS(rig.session->attach_device("arm"), can::ValidationError);
}

TEST_CASE("Device attachment cannot reinterpret an active legacy Session", "[session]") {
    TxRig rig;
    rig.session->submit(batch(1)).wait();
    REQUIRE_THROWS_AS(rig.session->attach_device("arm"), can::ValidationError);
    rig.session->submit(batch(1)).wait();
}

TEST_CASE("Device close rejects writer callbacks before changing admission", "[session]") {
    TxRig rig;
    auto device = rig.session->attach_device("arm");
    bool rejected = false;
    rig.fake->on_request(0x28, [&](const can::Message &) {
        try {
            device->close_until(transport::Clock::now());
        } catch (const can::ValidationError &) {
            rejected = true;
        }
        return std::vector<can::Message>{};
    });
    device->submit(batch(1)).wait();
    REQUIRE(rejected);
    REQUIRE_FALSE(device->closed());
    device->submit(batch(1)).wait();
}

TEST_CASE("Concurrent device close observes its own waiting deadline", "[session]") {
    TxRig rig;
    auto device = rig.session->attach_device("arm");
    rig.fake->arm_tx_gate();
    auto active = device->submit(batch(1));
    REQUIRE(rig.fake->wait_until_tx_entered(2s));
    auto queued = device->submit(batch(1));
    auto closer =
        std::async(std::launch::async, [&] { device->close_until(transport::Deadline::max()); });
    struct ReleaseGate {
        can::FakeTransport *backend;
        ~ReleaseGate() {
            backend->release_tx_gate();
        }
    } release{rig.fake};
    REQUIRE(queued.wait_result_until(transport::Clock::now() + 2s).outcome ==
            transport::SendOutcome::cancelled);
    REQUIRE_THROWS_AS(device->close_until(transport::Clock::now()), can::TimeoutError);
    rig.fake->release_tx_gate();
    closer.get();
    active.wait();
    REQUIRE(device->closed());
}

TEST_CASE("Owned device work completes restoration after public close begins", "[session]") {
    TxRig rig;
    auto device = rig.session->attach_device("arm");
    auto peer = rig.session->attach_device("hand");
    auto operation = device->begin_operation();
    auto nested = device->begin_operation();
    REQUIRE(device->health().owned_operations == 2);
    REQUIRE_THROWS_AS(device->close_until(transport::Clock::now()), can::ValidationError);
    auto timed = std::async(std::launch::async, [&] {
        REQUIRE_THROWS_AS(device->close_until(transport::Clock::now()), can::TimeoutError);
    });
    timed.get();
    REQUIRE_FALSE(device->health().accepting);
    REQUIRE_THROWS_AS(device->begin_operation(), can::ClosedError);
    REQUIRE_THROWS_AS(device->submit(batch(1)), can::ClosedError);
    operation.submit(batch(1)).wait();
    nested.submit(batch(1)).wait();
    peer->submit(batch(1)).wait();
    auto foreign = std::async(std::launch::async, [&] {
        REQUIRE_THROWS_AS(operation.submit(batch(1)), can::ValidationError);
    });
    foreign.get();
    nested = {};
    operation = {};
    REQUIRE(device->health().owned_operations == 0);
    auto signal = device->notification();
    const auto revision = signal->revision();
    device->close_until(transport::Deadline::max());
    REQUIRE(signal->wait_until(revision, transport::Clock::now()));
    REQUIRE(device->health().closed);
    transport::DeviceOperation empty;
    REQUIRE_THROWS_AS(empty.submit(batch(1)), can::ValidationError);
}

TEST_CASE("Device final cooldown releases the writer and remains drain owned", "[session]") {
    TxRig rig;
    transport::DeviceOptions options;
    options.send_period = 200ms;
    auto arm = rig.session->attach_device("arm", options);
    auto hand = rig.session->attach_device("hand");
    auto sent = arm->submit(batch(1));
    const auto signal = arm->notification();
    const auto deadline = transport::Clock::now() + 2s;
    while (sent.result().sent_frames == 0) {
        const auto revision = signal->revision();
        if (sent.result().sent_frames != 0) {
            break;
        }
        REQUIRE(signal->wait_until(revision, deadline));
    }
    REQUIRE_FALSE(sent.completed());
    REQUIRE(sent.result().dispatch_completed_frames == 0);
    (void)hand->submit(batch(1)).wait_until(transport::Clock::now() + 100ms);
    REQUIRE(rig.session->health().in_flight_frames == 1);
    REQUIRE(arm->health().oldest_pending.has_value());
    REQUIRE(arm->health().in_flight == 1);
    REQUIRE(arm->health().in_flight_frames == 1);
    REQUIRE(hand->health().in_flight_frames == 0);
    rig.session->resume_endpoint("unrelated");
    rig.session->cancel_endpoint("unrelated");
    REQUIRE_FALSE(sent.completed());
    REQUIRE_FALSE(sent.completed());
    arm->close_until(transport::Clock::now() + 1s);
    REQUIRE(sent.completed());
    REQUIRE(sent.result().outcome == transport::SendOutcome::dispatched);
    REQUIRE(sent.result().dispatch_completed_frames == 1);
    REQUIRE(rig.session->health().open);
}

TEST_CASE("A waiting peer does not own another device's final cooldown", "[session][regression]") {
    TxRig rig;
    transport::DeviceOptions profile;
    profile.send_period = 2s;
    auto hand = rig.session->attach_device("hand", profile);
    profile.send_period = 100us;
    auto arm = rig.session->attach_device("arm", profile);
    auto cooling = hand->submit(batch(1));
    auto queued = hand->submit(batch(1));
    const auto until = transport::Clock::now() + 1s;
    for (int i = 0; i < 8; ++i) {
        const auto result = arm->submit(batch(1)).wait_until(until);
        REQUIRE(result.dispatch_completed_frames == 1);
    }
    REQUIRE(cooling.result().sent_frames == 1);
    REQUIRE_FALSE(cooling.completed());
    // With only the slow peer left, still check link health before its
    // next slot. No Session::health() calls should be needed to wake it.
    rig.fake->fail_reads("link lost");
    const auto lost = queued.wait_result_until(until);
    REQUIRE(lost.outcome == transport::SendOutcome::cancelled);
    REQUIRE_FALSE(lost.claimed_at.has_value());
    REQUIRE(cooling.completed());
}

TEST_CASE("Concurrent progress snapshots never complete more frames than accepted",
          "[session][regression]") {
    TxRig rig;
    auto device = rig.session->attach_device("arm");
    const auto until = transport::Clock::now() + 2s;
    for (int i = 0; i < 128; ++i) {
        auto receipt = device->submit(batch(7));
        auto result = receipt.result();
        while (result.outcome == transport::SendOutcome::pending) {
            if (result.dispatch_completed_frames > result.sent_frames ||
                result.sent_frames > result.total_frames || transport::Clock::now() >= until) {
                FAIL("inconsistent or stalled progress snapshot");
            }
            result = receipt.result();
        }
        REQUIRE(result.dispatch_completed_frames == 7);
    }
}

TEST_CASE("Device pacing applies inside batches without native merge", "[session]") {
    TxRig rig;
    rig.fake->set_prefer_batch(true);
    transport::DeviceOptions options;
    options.send_period = 5ms;
    auto arm = rig.session->attach_device("arm", options);
    auto receipt = arm->submit(batch(3));
    const auto result = receipt.wait_until(transport::Clock::now() + 2s);
    REQUIRE(result.completed_at.has_value());
    REQUIRE(result.claimed_at.has_value());
    REQUIRE(test_support::require_value(result.completed_at) -
                test_support::require_value(result.claimed_at) >=
            15ms);
    REQUIRE(result.dispatch_completed_frames == 3);
    REQUIRE(rig.fake->batch_writes().empty());
    REQUIRE(rig.fake->sent().size() == 3);
}

TEST_CASE("Device send failure thresholds do not reset or fault peers", "[session]") {
    TxRig rig;
    transport::DeviceOptions options;
    options.max_consecutive_send_errors = 2;
    auto arm = rig.session->attach_device("arm", options);
    auto peer = rig.session->attach_device("hand");
    auto inbox = arm->subscribe_routes({{0x28, false}});
    auto peer_inbox = peer->subscribe_routes({{0x29, false}});
    rig.fake->on_request(0x28, [](const can::Message &) -> std::vector<can::Message> {
        throw can::TransportIOError("scripted arm failure");
    });
    REQUIRE_THROWS_AS(arm->submit(batch(1)).wait(), can::TransportIOError);
    peer->submit(with_id(batch(1), 0x29)).wait();
    REQUIRE(arm->health().consecutive_send_errors == 1);
    REQUIRE_THROWS_AS(arm->submit(batch(1)).wait(), can::TransportIOError);
    REQUIRE(arm->health().faulted);
    REQUIRE_FALSE(arm->health().accepting);
    REQUIRE_THROWS_AS(arm->submit(batch(1)), can::FaultedError);
    REQUIRE_THROWS_AS(arm->begin_operation(), can::FaultedError);
    REQUIRE_THROWS_AS(arm->subscribe_routes({{0x30, false}}), can::FaultedError);
    REQUIRE_THROWS_AS(arm->subscribe_rules({{0x30, 0x7ff, false}}), can::FaultedError);
    REQUIRE_THROWS_AS(inbox->try_receive(), can::FaultedError);
    REQUIRE_FALSE(peer_inbox->health().closed);
    peer->submit(with_id(batch(1), 0x29)).wait();
    REQUIRE(rig.session->health().open);
}

TEST_CASE("Failure closes affected inboxes before publishing send results", "[session]") {
    TxRig rig;
    auto config = rig.session->options();
    transport::DeviceOptions profile;
    SECTION("only the failing device reaches its limit") {
        profile.max_consecutive_send_errors = 1;
    }
    SECTION("only the Session reaches its limit") {
        config.max_consecutive_send_errors = 1;
    }
    SECTION("the device and Session reach their limits together") {
        profile.max_consecutive_send_errors = 1;
        config.max_consecutive_send_errors = 1;
    }
    rig.session->configure(config);
    auto device = rig.session->attach_device("faulted", profile);
    auto peer = rig.session->attach_device("peer");
    // Multi-key routes are visited before masked routes and observers.
    std::vector<transport::RouteKey> keys;
    for (uint32_t id = 0x100; id < 0x130; ++id) {
        keys.push_back({id, false});
    }
    auto group = device->subscribe_routes(keys);
    auto inbox = device->subscribe_rules({{0x28, 0x7ff, false}});
    auto tap = device->observe_rules({{0x20, 0x7f0, false}}, 1);
    auto peer_tap = peer->observe_rules({{0x20, 0x7f0, false}}, 1);
    rig.fake->on_request(0x28, [](const can::Message &) -> std::vector<can::Message> {
        throw can::TransportIOError("injected write failure");
    });
    const ReleaseTxGate release{rig.fake};
    rig.fake->arm_tx_gate();
    auto active = device->submit(batch(1));
    REQUIRE(rig.fake->wait_until_tx_entered(2s));
    auto queued = device->submit(batch(1));
    auto other = peer->submit(with_id(batch(1), 0x29));
    rig.fake->release_tx_gate();
    // Do not synchronize with the writer via Session::health() before this check.
    const auto result = active.wait_result_until(transport::Clock::now() + 2s);
    const auto observer_closed = tap->health().closed;
    const auto peer_closed = peer_tap->health().closed;
    const auto masked_closed = inbox->health().closed;
    REQUIRE(result.outcome == transport::SendOutcome::failed);
    REQUIRE(observer_closed);
    REQUIRE(masked_closed);
    REQUIRE(peer_closed == (config.max_consecutive_send_errors != 0));
    REQUIRE_THROWS_AS(active.wait(), can::TransportIOError);
    REQUIRE_THROWS_AS(queued.wait(), can::FaultedError);
    REQUIRE(queued.result().outcome == (profile.max_consecutive_send_errors != 0
                                            ? transport::SendOutcome::failed
                                            : transport::SendOutcome::cancelled));
    REQUIRE_THROWS_AS(inbox->try_receive(), can::FaultedError);
    REQUIRE_THROWS_AS(tap->try_receive(), can::FaultedError);
    if (profile.max_consecutive_send_errors != 0) {
        REQUIRE_THROWS_AS(device->observe_rules({{0, 0, false}}, 1), can::FaultedError);
    }
    const auto peer_result = other.wait_result_until(transport::Clock::now() + 2s);
    REQUIRE(peer_result.outcome ==
            (peer_closed ? transport::SendOutcome::cancelled : transport::SendOutcome::dispatched));
    REQUIRE(rig.session->health().pending_tx == 0);
    const auto revision = group->notification()->revision();
    group->close();
    REQUIRE(group->notification()->revision() == revision);
    REQUIRE_THROWS_AS(group->try_receive(), can::FaultedError);
}

TEST_CASE("Domain age and device diagnostics include native owned work", "[session]") {
    TxRig rig;
    auto config = rig.session->options();
    config.max_batch_frames = 2;
    rig.session->configure(config);
    auto domain = std::make_shared<transport::AdmissionDomain>(transport::AdmissionLimits{});
    transport::DeviceOptions profile;
    profile.admission_domain = domain;
    auto first = rig.session->attach_device("first", profile);
    auto second = rig.session->attach_device("second", profile);
    REQUIRE_THROWS_AS(rig.session->configure(config), can::ValidationError);
    REQUIRE_THROWS_AS(first->submit(batch(3)), can::ValidationError);
    rig.fake->arm_tx_gate();
    auto active = first->submit(batch(2));
    REQUIRE(rig.fake->wait_until_tx_entered(2s));
    auto queued = first->submit(batch(2));
    auto fresh = latest("ignored");
    auto replaceable = first->submit(batch(1), fresh);
    const auto health = first->health();
    REQUIRE(health.pending_fifo == 2);
    REQUIRE(health.pending_latest == 1);
    REQUIRE(health.in_flight == 1);
    REQUIRE(health.in_flight_frames == 2);
    REQUIRE(second->health().in_flight_frames == 0);
    REQUIRE(health.oldest_pending.has_value());
    std::this_thread::sleep_for(2ms);
    transport::SendOptions aged;
    aged.pending_age_scope = transport::PendingAgeScope::kAdmissionDomain;
    aged.max_pending_age = 1ms;
    REQUIRE_THROWS_AS(second->submit(batch(1), aged), can::TimeoutError);
    rig.fake->release_tx_gate();
    active.wait();
    queued.wait();
    replaceable.wait();
    REQUIRE_FALSE(first->health().oldest_pending.has_value());
    REQUIRE(first->health().in_flight == 0);
    REQUIRE(first->health().in_flight_frames == 0);
}

TEST_CASE("Completion revisions advance once per terminal receipt and only for its owner",
          "[session][regression]") {
    TxRig rig;
    auto arm = rig.session->attach_device("arm");
    auto hand = rig.session->attach_device("hand");
    auto route = arm->subscribe_rules({{0x28, 0x7ff, false}});
    const auto initial = arm->completion_revision();
    const auto peer = hand->completion_revision();
    can::Message feedback{};
    feedback.id = 0x28;
    rig.fake->inject(feedback);
    REQUIRE(route->receive_until(transport::Clock::now() + 1s).has_value());
    REQUIRE(arm->completion_revision() == initial);

    rig.fake->arm_tx_gate();
    ReleaseTxGate release{rig.fake};
    auto active = hand->submit(batch(1));
    REQUIRE(rig.fake->wait_until_tx_entered(2s));
    auto old = arm->submit(batch(3), latest("ignored"));
    REQUIRE(arm->completion_revision() == initial);
    auto replacement = arm->submit(batch(2), latest("ignored"));
    REQUIRE(old.result().outcome == transport::SendOutcome::superseded);
    REQUIRE(arm->completion_revision() == initial + 1);
    REQUIRE(arm->cancel_pending({replacement}) == 1);
    REQUIRE(arm->completion_revision() == initial + 2);
    REQUIRE(hand->completion_revision() == peer);
    rig.fake->release_tx_gate();
    active.wait();
    REQUIRE(hand->completion_revision() == peer + 1);
    REQUIRE(arm->completion_revision() == initial + 2);
}

TEST_CASE("Device profile validation preserves the legacy pacing boundary", "[session]") {
    TxRig rig;
    transport::DeviceOptions invalid;
    invalid.send_period = -1us;
    REQUIRE_THROWS_AS(rig.session->attach_device("bad", invalid), can::ValidationError);
    auto config = rig.session->options();
    config.send_period = 1us;
    rig.session->configure(config);
    invalid.send_period = 1us;
    REQUIRE_THROWS_AS(rig.session->attach_device("conflict", invalid), can::ValidationError);
    transport::SendOptions age;
    age.pending_age_scope = transport::PendingAgeScope::kAdmissionDomain;
    REQUIRE_THROWS_AS(rig.session->submit(batch(1), age), can::ValidationError);
}

TEST_CASE("Successful device close retires private domains while the channel stays open",
          "[session]") {
    TxRig rig;
    transport::SessionOptions config;
    config.domain_round_robin = true;
    rig.session->configure(config);
    auto hand = rig.session->attach_device("hand");
    for (int cycle = 0; cycle < 3; ++cycle) {
        transport::DeviceOptions profile;
        profile.admission_domain =
            std::make_shared<transport::AdmissionDomain>(transport::AdmissionLimits{});
        std::weak_ptr<const transport::AdmissionDomain> domain = profile.admission_domain;
        auto arm = rig.session->attach_device("arm", std::move(profile));
        const ReleaseTxGate release{rig.fake};
        rig.fake->arm_tx_gate();
        auto active = arm->submit(batch(1));
        REQUIRE(rig.fake->wait_until_tx_entered(2s));
        REQUIRE_THROWS_AS(arm->close_until(transport::Clock::now()), can::TimeoutError);
        REQUIRE_FALSE(domain.expired());
        REQUIRE_THROWS_AS(rig.session->attach_device("arm"), can::ValidationError);
        rig.fake->release_tx_gate();
        active.wait();
        arm->close_until(transport::Deadline::max());
        // Let the writer drop its local reference to the previous batch.
        hand->submit(batch(1)).wait();
        REQUIRE(domain.expired());
        REQUIRE(arm->closed());
    }
}

TEST_CASE("Closing one hand preserves its peer's scheduling history", "[session]") {
    TxRig rig;
    transport::SessionOptions config;
    config.domain_round_robin = true;
    rig.session->configure(config);
    transport::DeviceOptions hands;
    hands.admission_domain =
        std::make_shared<transport::AdmissionDomain>(transport::AdmissionLimits{});
    std::weak_ptr<const transport::AdmissionDomain> domain = hands.admission_domain;
    auto left = rig.session->attach_device("left", hands);
    auto right = rig.session->attach_device("right", std::move(hands));
    transport::DeviceOptions arm_profile;
    arm_profile.admission_domain =
        std::make_shared<transport::AdmissionDomain>(transport::AdmissionLimits{});
    auto arm = rig.session->attach_device("arm", arm_profile);
    auto blocker = rig.session->attach_device("blocker");
    arm->submit(batch(1)).wait();
    left->submit(batch(1)).wait();
    const ReleaseTxGate release{rig.fake};
    rig.fake->arm_tx_gate();
    auto active = blocker->submit(batch(1));
    REQUIRE(rig.fake->wait_until_tx_entered(2s));
    left->close_until(transport::Deadline::max());
    REQUIRE_FALSE(domain.expired());
    auto first = right->submit(with_id(batch(1), 0x31));
    auto second = arm->submit(with_id(batch(1), 0x32));
    rig.fake->release_tx_gate();
    active.wait();
    first.wait();
    second.wait();
    REQUIRE(second.result().claimed_order < first.result().claimed_order);
    right->close_until(transport::Deadline::max());
    arm->submit(batch(1)).wait();
    REQUIRE(domain.expired());
}

TEST_CASE("Closing a device preserves an explicit admission domain on queued peer work",
          "[session]") {
    TxRig rig;
    transport::SessionOptions config;
    config.domain_round_robin = true;
    rig.session->configure(config);
    transport::DeviceOptions profile;
    profile.admission_domain =
        std::make_shared<transport::AdmissionDomain>(transport::AdmissionLimits{});
    auto device = rig.session->attach_device("device", profile);
    auto peer = rig.session->attach_device("peer");
    const ReleaseTxGate release{rig.fake};
    rig.fake->arm_tx_gate();
    auto active = peer->submit(batch(1));
    REQUIRE(rig.fake->wait_until_tx_entered(2s));
    transport::SendOptions options;
    options.admission_domain = profile.admission_domain;
    auto queued = peer->submit(batch(1), options);
    std::weak_ptr<const transport::AdmissionDomain> domain = profile.admission_domain;
    profile.admission_domain.reset();
    options.admission_domain.reset();
    device->close_until(transport::Deadline::max());
    rig.fake->release_tx_gate();
    active.wait();
    queued.wait();
    REQUIRE(queued.result().sent_frames == 1);
    peer->submit(batch(1)).wait(); // The writer has dropped the previous job.
    REQUIRE(domain.expired());
}

TEST_CASE("Queued jobs keep their turn when another domain is introduced", "[session]") {
    transport::AdmissionDomain borrowed{transport::AdmissionLimits{}};
    TxRig rig;
    transport::SessionOptions config;
    config.domain_round_robin = true;
    rig.session->configure(config);
    auto arm = rig.session->attach_device("arm");
    auto hand = rig.session->attach_device("hand");
    const ReleaseTxGate release{rig.fake};
    rig.fake->arm_tx_gate();
    auto active = arm->submit(batch(1));
    REQUIRE(rig.fake->wait_until_tx_entered(2s));
    // An alias of an empty shared_ptr borrows a caller-owned domain.
    transport::SendOptions options;
    options.admission_domain = {std::shared_ptr<void>{}, &borrowed};
    auto pending = arm->submit(batch(1), options);
    options.admission_domain =
        std::make_shared<transport::AdmissionDomain>(transport::AdmissionLimits{});
    auto peer = hand->submit(batch(1), options);
    rig.fake->release_tx_gate();
    active.wait();
    REQUIRE(pending.wait_until(transport::Clock::now() + 2s).sent_frames == 1);
    REQUIRE(peer.wait_until(transport::Clock::now() + 2s).sent_frames == 1);
    REQUIRE(rig.session->health().open);
}

TEST_CASE("A new domain at a retired address does not inherit its previous service turn",
          "[session]") {
    std::optional<transport::AdmissionDomain> slot;
    TxRig rig;
    transport::SessionOptions config;
    config.domain_round_robin = true;
    rig.session->configure(config);
    auto peer = endpoint("peer");
    peer.admission_domain =
        std::make_shared<transport::AdmissionDomain>(transport::AdmissionLimits{});
    auto request = endpoint("hand");
    const auto borrow = [&] {
        request.admission_domain = {std::shared_ptr<void>{},
                                    &slot.emplace(transport::AdmissionLimits{})};
    };
    borrow();
    rig.session->submit(batch(1), peer).wait();
    rig.session->submit(batch(1), request).wait();
    auto blocker = rig.block_writer();
    // Both previous jobs have left the writer. The newly constructed domain has
    // never been served, so it should take precedence over the waiting peer.
    borrow();
    auto waiting = rig.session->submit(batch(1), peer);
    auto fresh = rig.session->submit(batch(1), request);
    rig.fake->release_tx_gate();
    blocker.wait();
    waiting.wait();
    fresh.wait();
    REQUIRE(fresh.result().claimed_order < waiting.result().claimed_order);
}

TEST_CASE("Joining a shared domain can retire a peer on the same Session",
          "[session][regression]") {
    TxRig rig;
    transport::DeviceOptions profile;
    profile.share_admission_domain = true;
    profile.admission_domain =
        std::make_shared<transport::AdmissionDomain>(transport::AdmissionLimits{});
    auto first = rig.session->attach_device("first", profile);
    auto owner = std::make_shared<DomainOwner>();
    owner->peer = rig.session->attach_device("peer");
    std::weak_ptr<DomainOwner> weak = owner;
    profile.admission_domain = {owner, &owner->domain};
    owner.reset();
    auto second = rig.session->attach_device("second", std::move(profile));
    REQUIRE(weak.expired());
    REQUIRE(first->health().accepting);
    REQUIRE(second->health().accepting);
    REQUIRE(rig.session->attach_device("peer")->health().accepting);
}

TEST_CASE("Retiring a queued alias domain can release a peer on the same Session", "[session]") {
    TxRig rig;
    transport::SessionOptions config;
    config.domain_round_robin = true;
    rig.session->configure(config);
    auto blocker = rig.session->attach_device("blocker");
    auto arm = rig.session->attach_device("arm");
    auto owner = std::make_shared<DomainOwner>();
    owner->peer = rig.session->attach_device("hand");
    std::weak_ptr<DomainOwner> weak = owner;
    const ReleaseTxGate release{rig.fake};
    rig.fake->arm_tx_gate();
    auto active = blocker->submit(batch(1));
    REQUIRE(rig.fake->wait_until_tx_entered(2s));
    auto options = latest("pose");
    options.admission_domain = {owner, &owner->domain};
    auto queued = arm->submit(batch(1), std::move(options));
    owner.reset();
    REQUIRE_FALSE(weak.expired());
    SECTION("selective cancellation") {
        REQUIRE(arm->cancel_pending({queued}) == 1);
    }
    SECTION("replacement") {
        arm->submit(batch(1), latest("pose"));
        REQUIRE(queued.result().outcome == transport::SendOutcome::superseded);
    }
    SECTION("endpoint drain") {
        arm->close_until(transport::Clock::now() + 500ms);
    }
    REQUIRE(weak.expired());
    REQUIRE(queued.completed());
    auto replacement = rig.session->attach_device("hand");
    REQUIRE(replacement->health().accepting);
    rig.fake->release_tx_gate();
    active.wait();
}

TEST_CASE("Refilling a claimed borrowed domain cannot skip a waiting peer", "[session]") {
    transport::AdmissionDomain borrowed(transport::AdmissionLimits{});
    TxRig rig;
    transport::SessionOptions config;
    config.domain_round_robin = true;
    rig.session->configure(config);
    transport::DeviceOptions arm_options;
    arm_options.admission_domain = {std::shared_ptr<void>{}, &borrowed};
    transport::DeviceOptions hand_options;
    hand_options.admission_domain =
        std::make_shared<transport::AdmissionDomain>(transport::AdmissionLimits{});
    auto arm = rig.session->attach_device("arm", arm_options);
    auto hand = rig.session->attach_device("hand", hand_options);
    hand->submit(batch(1)).wait();
    const ReleaseTxGate release{rig.fake};
    rig.fake->arm_tx_gate();
    auto active = arm->submit(batch(1));
    REQUIRE(rig.fake->wait_until_tx_entered(2s));
    auto waiting = hand->submit(batch(1));
    auto refill = arm->submit(batch(1));
    rig.fake->release_tx_gate();
    active.wait();
    waiting.wait();
    refill.wait();
    REQUIRE(waiting.result().claimed_order < refill.result().claimed_order);
}

TEST_CASE("Admission domains receive turns independently of their priorities", "[session]") {
    TxRig rig;
    transport::SessionOptions config;
    config.domain_round_robin = true;
    rig.session->configure(config);
    transport::DeviceOptions left_config;
    transport::DeviceOptions right_config;
    SECTION("separate allocations") {
        left_config.admission_domain =
            std::make_shared<transport::AdmissionDomain>(transport::AdmissionLimits{});
        right_config.admission_domain =
            std::make_shared<transport::AdmissionDomain>(transport::AdmissionLimits{});
    }
    SECTION("two domains with a shared lifetime") {
        struct Domains {
            transport::AdmissionDomain left{transport::AdmissionLimits{}};
            transport::AdmissionDomain right{transport::AdmissionLimits{}};
        };
        auto owner = std::make_shared<Domains>();
        left_config.admission_domain = {owner, &owner->left};
        right_config.admission_domain = {owner, &owner->right};
    }
    auto left = rig.session->attach_device("left", left_config);
    auto right = rig.session->attach_device("right", right_config);
    rig.fake->arm_tx_gate();
    auto blocked = left->submit(with_id(batch(1), 1));
    REQUIRE(rig.fake->wait_until_tx_entered(2s));
    auto high = endpoint("ignored");
    high.priority = 100;
    auto a = left->submit(batch(1), high);
    auto b = left->submit(batch(1), high);
    auto c = right->submit(with_id(batch(1), 0x29));
    auto d = right->submit(with_id(batch(1), 0x29));
    rig.fake->release_tx_gate();
    blocked.wait();
    a.wait();
    b.wait();
    c.wait();
    d.wait();
    const auto frames = rig.fake->sent();
    REQUIRE(frames.size() == 5);
    REQUIRE(frames[1].id == 0x29);
    REQUIRE(frames[2].id == 0x28);
    REQUIRE(frames[3].id == 0x29);
    REQUIRE(frames[4].id == 0x28);
}

TEST_CASE("Session optional endpoint FIFO prevents priority from overtaking an earlier request",
          "[session]") {
    TxRig rig;
    transport::SessionOptions options;
    options.endpoint_fifo = true;
    options.aging_quantum = 50ms;
    rig.session->configure(options);
    auto blocker = rig.block_writer();
    auto first = endpoint("arm");
    first.priority = -10;
    auto later = endpoint("arm");
    later.priority = 100;
    auto unrelated = endpoint("hand");
    unrelated.priority = 1;
    auto a = rig.session->submit(with_id(batch(1), 0x11), first);
    auto b = rig.session->submit(with_id(batch(1), 0x12), later);
    auto c = rig.session->submit(with_id(batch(1), 0x13), unrelated);
    rig.fake->release_tx_gate();
    blocker.wait();
    a.wait();
    b.wait();
    c.wait();
    const auto sent = rig.fake->sent();
    REQUIRE(sent.size() == 4);
    REQUIRE(sent[1].id == 0x13);
    REQUIRE(sent[2].id == 0x11);
    REQUIRE(sent[3].id == 0x12);
}

TEST_CASE("Session SDK configuration rejects invalid options before use", "[session]") {
    TxRig rig;
    const auto defaults = rig.session->options();
    REQUIRE(defaults.tx_capacity == 2000);
    REQUIRE_FALSE(defaults.separate_policy_capacity);
    REQUIRE_FALSE(defaults.endpoint_fifo);
    for (int invalid = 0; invalid < 5; ++invalid) {
        auto options = defaults;
        switch (invalid) {
        case 0:
            options.tx_capacity = 0;
            break;
        case 1:
            options.fifo_capacity = 0;
            break;
        case 2:
            options.latest_capacity = 0;
            break;
        case 3:
            options.aging_quantum = 0ms;
            break;
        default:
            options.send_period = -1us;
            break;
        }
        REQUIRE_THROWS_AS(rig.session->configure(options), can::ValidationError);
    }
    rig.session->submit(batch(1)).wait();
    REQUIRE_THROWS_AS(rig.session->configure(defaults), can::ValidationError);
}

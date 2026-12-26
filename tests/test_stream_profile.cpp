#include <catch2/catch_test_macros.hpp>
#include <limits>
#include <linkerbot/transport/stream_profile.hpp>

using linkerbot::transport::Clock;
using linkerbot::transport::axis::StreamProfile;
using namespace std::chrono_literals;

TEST_CASE("Stream admission respects velocity, braking and joint synchronization", "[cycle]") {
    // At zero displacement changing from negative velocity to rest uses braking, not the ramp.
    CHECK(StreamProfile::interval({0}, {0}, {-6}, {0}, {1}, {3}, 0.25) == 2);
    CHECK(StreamProfile::interval({0}, {4}, {0}, {2}, {10}, {1}, 3) == 3);
    CHECK(StreamProfile::interval({0}, {1}, {-3}, {4}, {4}, {1}, 0) > 3);
    // The second joint needs a second. That sits in the first joint's braking
    // gap: speed must drop from 5 to 1/t without exceeding 1 unit/s².
    const auto together =
        StreamProfile::interval({0, 0}, {1, 1}, {5, 0}, {5, 1}, {10, 10}, {1, 1}, 0);
    CHECK(together > 4.79);
    CHECK(together < 4.8);
    // At a high speed limit the earlier side of the braking gap is reachable.
    CHECK(StreamProfile::interval({0}, {1}, {5}, {50}, {1}, {1}, 0) < 0.2);
    CHECK(StreamProfile::interval({0}, {1}, {5}, {3}, {10}, {1}, 5) == 5);
}

TEST_CASE("A stream extension keeps the preceding position and velocity", "[cycle]") {
    StreamProfile profile({{4}, {8}}, {{0}, {2}, {4}, {1}});
    const auto now = Clock::now();
    const auto first = profile.earliest(0, now);
    CHECK(first > now);
    profile.admit(0, first);
    CHECK(profile.rest() == 2s);
    const auto second = profile.earliest(1, first);
    CHECK(second == first + 2s);
    profile.extend(1, {{8}});
    CHECK(profile.earliest(0, first) == second);
    CHECK(profile.earliest(0, second + 1s) == second + 1s);
    profile.admit(0, second);
    CHECK(profile.earliest(1, second) == second + 2s);
    profile.admit(1, second + 2s);
    CHECK(profile.rest() == 0s);
    REQUIRE_THROWS_AS(profile.extend(3, {}), std::invalid_argument);
    REQUIRE_THROWS_AS(profile.extend(1, {{1, 2}}), std::invalid_argument);
    CHECK(profile.earliest(1, second + 3s) == second + 3s);
}

TEST_CASE("Stream validation rejects nonphysical waypoints and impossible schedules", "[cycle]") {
    const double inf = std::numeric_limits<double>::infinity();
    const double big = std::numeric_limits<double>::max();
    CHECK_THROWS_AS(StreamProfile({}, {{1}}), std::invalid_argument);
    CHECK_THROWS_AS(StreamProfile({}, {{0}, {}, {1}, {1}}), std::invalid_argument);
    CHECK_THROWS_AS(StreamProfile({}, {{0}, {1}, {0}, {1}}), std::invalid_argument);
    CHECK_THROWS_AS(StreamProfile({{inf}}, {{0}, {1}, {1}, {1}}), std::invalid_argument);
    CHECK_THROWS_AS(StreamProfile::interval({}, {1}, {}, {}, {}, {}, 0), std::invalid_argument);
    CHECK_THROWS_AS(StreamProfile::interval({}, {}, {}, {}, {}, {}, -1), std::invalid_argument);
    CHECK_THROWS_AS(StreamProfile::interval({1}, {1}, {0}, {1}, {1}, {0}, 1),
                    std::invalid_argument);
    CHECK_THROWS_AS(StreamProfile::interval({1}, {2}, {0}, {0}, {1}, {1}, 1),
                    std::invalid_argument);
    CHECK_THROWS_AS(StreamProfile::interval({-big}, {big}, {0}, {1}, {1}, {1}, 1),
                    std::invalid_argument);
    StreamProfile huge({{1e12}}, {{0}, {1}, {1}, {1}});
    CHECK_THROWS_AS(huge.earliest(0, Clock::now()), std::invalid_argument);

    StreamProfile free;
    free.check_points({{}});
    free.extend(1, {});
    const auto now = Clock::now();
    CHECK(free.earliest(0, now) == now);
    free.admit(0, now);
    CHECK(free.rest() == 0s);
}

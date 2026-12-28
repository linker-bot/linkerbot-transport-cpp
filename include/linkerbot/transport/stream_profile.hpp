#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <linkerbot/transport/session.hpp>
#include <stdexcept>
#include <vector>

// Shared by native streams and custom synchronous dispatchers. Use actual
// scheduling delays, never assume a nominal waypoint interval.
namespace linkerbot::transport::axis {
    class StreamProfile {
        using Clock = linkerbot::transport::Clock;
        using Time = linkerbot::transport::Deadline;
        using JointValues = std::vector<double>;
        std::vector<JointValues> points_, limits_;
        JointValues velocity_;
        Time last_{};

      public:
        StreamProfile() = default;
        StreamProfile(std::vector<JointValues> points, std::vector<JointValues> limits)
            : points_(std::move(points)), limits_(std::move(limits)), last_(Clock::now()) {
            if (limits_.empty()) {
                return;
            }
            if (limits_.size() != 4 || limits_[0].empty()) {
                throw std::invalid_argument("missing stream profile");
            }
            auto check = [&](const JointValues &v, bool positive) {
                if (v.size() != limits_[0].size()) {
                    throw std::invalid_argument("inconsistent joint count");
                }
                for (auto x : v) {
                    if (!std::isfinite(x) || (positive && x <= 0)) {
                        throw std::invalid_argument("invalid joint profile");
                    }
                }
            };
            for (size_t i = 0; i < 4; ++i) {
                check(limits_[i], i >= 2);
            }
            check_points(points_);
            velocity_.resize(limits_[0].size());
        }
        void check_points(const std::vector<JointValues> &points) const {
            if (limits_.empty()) {
                return;
            }
            for (const auto &row : points) {
                if (row.size() != limits_[0].size() ||
                    !std::all_of(row.begin(), row.end(),
                                 [](double x) { return std::isfinite(x); })) {
                    throw std::invalid_argument("invalid trajectory waypoint");
                }
            }
        }
        // Rebase the retained window without restarting the velocity ramp or
        // resetting the last admission time.
        void extend(size_t consumed, const std::vector<JointValues> &more) {
            if (limits_.empty()) {
                return;
            }
            if (consumed > points_.size()) {
                throw std::invalid_argument("invalid stream offset");
            }
            check_points(more);
            std::vector<JointValues> next(points_.begin() + static_cast<std::ptrdiff_t>(consumed),
                                          points_.end());
            next.insert(next.end(), more.begin(), more.end());
            if (consumed != 0u) {
                limits_[0] = points_.at(consumed - 1);
            }
            points_.swap(next);
        }
        [[nodiscard]] Time earliest(size_t index, Time now) const {
            if (limits_.empty()) {
                return now;
            }
            const auto &from = (index != 0u) ? points_.at(index - 1) : limits_[0];
            const auto &to = points_.at(index);
            const double elapsed = std::chrono::duration<double>(now - last_).count();
            const double t =
                interval(from, to, velocity_, limits_[1], limits_[2], limits_[3], elapsed);
            if (t == elapsed && elapsed > 0) {
                return now;
            }
            if (t >= std::chrono::duration<double>(Time::max() - last_).count()) {
                throw std::invalid_argument("invalid point target interval");
            }
            return std::max(
                now + Clock::duration(1),
                last_ + std::chrono::ceil<Clock::duration>(std::chrono::duration<double>(t)));
        }
        // For a lazy straight joint ramp only. If a tick misses the short
        // braking window, advance every axis by the same minimum factor,
        // never as far as the following preflighted point. Reuse the normal
        // elapsed-time admission check before encoding the adjusted point.
        template <class Encode>
        bool retime_linear(Time now, const JointValues &next, Encode encode) {
            if (limits_.empty() || points_.size() != 1 || next.size() != velocity_.size()) {
                return false;
            }
            const auto &from = limits_[0];
            auto &to = points_.front();
            const auto dt = std::chrono::duration<double>(now - last_).count();
            double scale = 1.;
            for (size_t i = 0; i < to.size(); ++i) {
                const auto delta = to[i] - from[i];
                if (delta != 0.) {
                    // v_next >= v_previous - braking * dt.
                    const auto speed = velocity_[i] * std::copysign(1., delta);
                    scale = std::max(scale, dt * (speed - limits_[3][i] * dt) / std::abs(delta));
                }
            }
            if (scale <= 1. || !std::isfinite(scale)) {
                return false;
            }
            auto candidate = to;
            for (size_t i = 0; i < to.size(); ++i) {
                const auto delta = to[i] - from[i];
                if (delta != 0.) {
                    candidate[i] = from[i] + delta * scale;
                    if (!(delta > 0. ? candidate[i] < next[i] : candidate[i] > next[i])) {
                        return false;
                    }
                }
            }
            if (interval(from, candidate, velocity_, limits_[1], limits_[2], limits_[3], dt) !=
                dt) {
                return false;
            }
            encode(from, candidate);
            to.swap(candidate);
            return true;
        }
        static double interval(const JointValues &from, const JointValues &to,
                               const JointValues &velocity, const JointValues &speeds,
                               const JointValues &ramps, const JointValues &braking,
                               double elapsed) {
            for (const auto *row : {&to, &velocity, &speeds, &ramps, &braking}) {
                if (row->size() != from.size()) {
                    throw std::invalid_argument("inconsistent joint count");
                }
            }
            if (!std::isfinite(elapsed) || elapsed < 0) {
                throw std::invalid_argument("invalid point target interval");
            }
            double t = elapsed;
            bool valid = elapsed > 0;
            struct Gap {
                double lo, hi, d, v, b;
            };
            std::vector<Gap> gaps;
            for (size_t j = 0; j < from.size(); ++j) {
                if (!std::isfinite(from[j]) || !std::isfinite(to[j]) ||
                    !std::isfinite(velocity[j]) || !std::isfinite(speeds[j]) ||
                    !std::isfinite(ramps[j]) || !std::isfinite(braking[j]) || ramps[j] <= 0 ||
                    braking[j] <= 0) {
                    throw std::invalid_argument("invalid joint profile");
                }
                const double delta = to[j] - from[j];
                const double d = std::abs(delta);
                const double v = velocity[j] * std::copysign(1., delta);
                const double speed = speeds[j];
                const double b = braking[j];
                const double a = v < 0 ? std::min(ramps[j], b) : ramps[j];
                if (elapsed > 0) {
                    // Stopping after a negative velocity still uses the braking
                    // limit. A zero displacement is not a direction reversal.
                    const double next = d / elapsed;
                    const double bound = (d > 0 && v < 0) || next > std::abs(v) ? a : b;
                    valid &=
                        next <= speed + 1e-12 && std::abs(next - v) <= (bound + 1e-9) * elapsed;
                }
                if (d == 0.0) {
                    t = std::max(t, std::abs(v) / b);
                    continue;
                }
                if (speed <= 0) {
                    throw std::invalid_argument(
                        "nonzero motion requires positive control velocity");
                }
                const double root = std::sqrt(v * v + 4 * a * d);
                t = std::max({t, d / speed, v >= 0 ? 2 * d / (root + v) : (root - v) / (2 * a)});
                if (v > 0 && v * v > 4 * b * d) {
                    const double sum = v + std::sqrt(v * v - 4 * b * d);
                    gaps.push_back({2 * d / sum, sum / (2 * b), d, v, b});
                }
            }
            if (valid) {
                return elapsed;
            }
            // Extending the shared time can enter another joint's braking gap.
            for (size_t k = 0; k < gaps.size(); ++k) {
                const auto previous = t;
                for (const auto &g : gaps) {
                    if (g.lo < t && t < g.hi && std::abs(g.d / t - g.v) > (g.b + 1e-9) * t) {
                        t = g.hi;
                    }
                }
                if (t == previous) {
                    break;
                }
            }
            if (!std::isfinite(t)) {
                throw std::invalid_argument("invalid point target interval");
            }
            return t;
        }
        void admit(size_t index, Time now) {
            if (limits_.empty()) {
                return;
            }
            const auto &from = (index != 0u) ? points_.at(index - 1) : limits_[0];
            double elapsed = std::chrono::duration<double>(now - last_).count();
            for (size_t j = 0; j < velocity_.size(); ++j) {
                velocity_[j] = (points_.at(index)[j] - from[j]) / elapsed;
            }
            last_ = now;
        }
        [[nodiscard]] std::chrono::microseconds rest() const {
            double t = 0;
            for (size_t j = 0; j < velocity_.size(); ++j) {
                t = std::max(t, std::abs(velocity_[j]) / limits_[3][j]);
            }
            return std::chrono::ceil<std::chrono::microseconds>(std::chrono::duration<double>(t));
        }
    };
} // namespace linkerbot::transport::axis

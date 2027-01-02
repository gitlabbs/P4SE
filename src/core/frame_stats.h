// SPDX-FileCopyrightText: Copyright 2027 P4SE project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <chrono>
#include <deque>
#include <mutex>
#include <vector>

#include "common/types.h"

namespace Core {

/// Timing of the frames the game shows, for the overlay in the top left corner.
class FrameStats {
public:
    using Clock = std::chrono::steady_clock;

    struct Snapshot {
        float fps{};       ///< Frames shown during the last second
        float frame_ms{};  ///< Mean frame time over the last second
        float worst_ms{};  ///< Longest frame of the last 5 seconds
        float low_fps{};   ///< Rate of the slowest 1% of frames of the last 10 seconds
        u32 stutters{};    ///< Frames far longer than the ones before, last minute
        float last_stutter_ms{};
        std::vector<float> history; ///< Latest frame times, oldest first
    };

    static FrameStats& Instance() {
        static FrameStats stats;
        return stats;
    }

    void AddFrame(Clock::time_point now = Clock::now()) {
        std::scoped_lock lock{mutex};
        if (last_frame != Clock::time_point{}) {
            const float ms = std::chrono::duration<float, std::milli>(now - last_frame).count();
            // Compare with the second before this frame: 25 ms floor keeps small jitter out.
            const float usual = MeanSince(now - std::chrono::seconds(1));
            if (usual > 0.0f && ms > std::max(usual * 1.7f, 25.0f)) {
                stutters.push_back({now, ms});
            }
            frames.push_back({now, ms});
        }
        last_frame = now;
        Trim(now);
    }

    Snapshot Read(Clock::time_point now = Clock::now()) {
        std::scoped_lock lock{mutex};
        Trim(now);
        Snapshot result;
        std::vector<float> recent;
        u32 in_second = 0;
        for (const auto& frame : frames) {
            const auto age = now - frame.time;
            recent.push_back(frame.ms);
            if (age <= std::chrono::seconds(1)) {
                ++in_second;
            }
            if (age <= std::chrono::seconds(5)) {
                result.worst_ms = std::max(result.worst_ms, frame.ms);
            }
        }
        result.frame_ms = MeanSince(now - std::chrono::seconds(1));
        // Zero once nothing was shown for a second: the picture stands still.
        result.fps = in_second && result.frame_ms > 0.0f ? 1000.0f / result.frame_ms : 0.0f;
        const size_t history = std::min<size_t>(recent.size(), HistorySize);
        result.history.assign(recent.end() - history, recent.end());
        if (!recent.empty()) {
            std::ranges::sort(recent, std::greater{});
            const size_t count = std::max<size_t>(recent.size() / 100, 1);
            float sum = 0.0f;
            for (size_t i = 0; i < count; ++i) {
                sum += recent[i];
            }
            result.low_fps = sum > 0.0f ? 1000.0f * count / sum : 0.0f;
        }
        result.stutters = static_cast<u32>(stutters.size());
        result.last_stutter_ms = stutters.empty() ? 0.0f : stutters.back().ms;
        return result;
    }

private:
    static constexpr size_t HistorySize = 180;

    struct Frame {
        Clock::time_point time;
        float ms;
    };

    float MeanSince(Clock::time_point since) const {
        float sum = 0.0f;
        u32 count = 0;
        for (auto it = frames.rbegin(); it != frames.rend() && it->time >= since; ++it) {
            sum += it->ms;
            ++count;
        }
        return count ? sum / count : 0.0f;
    }

    void Trim(Clock::time_point now) {
        while (!frames.empty() && now - frames.front().time > std::chrono::seconds(10)) {
            frames.pop_front();
        }
        while (!stutters.empty() && now - stutters.front().time > std::chrono::seconds(60)) {
            stutters.pop_front();
        }
    }

    std::mutex mutex;
    std::deque<Frame> frames;
    std::deque<Frame> stutters;
    Clock::time_point last_frame{};
};

} // namespace Core

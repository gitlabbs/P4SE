// SPDX-FileCopyrightText: Copyright 2027 P4SE project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <chrono>
#include <ctime>
#include <fmt/format.h>

#include "common/path_util.h"
#include "core/photo_album.h"

namespace Core::PhotoAlbum {

static std::atomic<u32> frame_requests{0};

static std::filesystem::path AlbumDir() {
    // "Documents\\doax3\\image", next to the emulator's own screenshots.
    const auto dir = Common::FS::GetUserPath(Common::FS::PathType::ScreenshotsDir);
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir;
}

std::filesystem::path NewPhotoPath(std::string_view suffix) {
    const auto now = std::chrono::system_clock::now();
    const auto seconds = std::chrono::system_clock::to_time_t(now);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch())
                        .count() %
                    1000;
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &seconds);
#else
    localtime_r(&seconds, &tm);
#endif
    return AlbumDir() / fmt::format("DOAX3_{:04}-{:02}-{:02}_{:02}-{:02}-{:02}_{:03}{}",
                                    tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
                                    tm.tm_min, tm.tm_sec, ms, suffix);
}

void RequestFramePhoto() {
    frame_requests.fetch_add(1, std::memory_order_relaxed);
}

u32 ConsumeFramePhotoRequests() {
    return frame_requests.exchange(0, std::memory_order_acq_rel);
}

} // namespace Core::PhotoAlbum

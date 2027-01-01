// SPDX-FileCopyrightText: Copyright 2026 P4SE Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <filesystem>
#include <optional>

namespace Common {

inline constexpr char P4SE_VERSION[] = "0.1.0";

/// Packs logs, settings and system information into one zip named with version and date.
/// Returns the archive path, or nothing if it could not be written.
std::optional<std::filesystem::path> SaveLogArchive();

/// Called when a new session starts: keeps the logs of the last three game runs
/// (the current one plus log/previous_1 and log/previous_2).
void RotateLogs();

} // namespace Common

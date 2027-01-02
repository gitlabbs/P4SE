// SPDX-FileCopyrightText: Copyright 2027 P4SE project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>

namespace Input {

/// Which pad button stands for which PS4 button.
/// By letter (the default): X is cross, A is square. By position (Xbox style): A is cross, X is
/// square. B is circle and Y is triangle in both.
inline std::atomic<bool> g_pad_by_position{false};

} // namespace Input

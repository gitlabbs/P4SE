// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
// Modified by the P4SE project, 2027-01-01.

#pragma once

#include <atomic>
#include <string_view>
#include <utility>
#include <fmt/format.h>
#include <type_traits>

#include "common/scope_exit.h"
#include "common/types.h"
#include "core/libraries/kernel/orbis_error.h"

namespace Core {

/// Return address of the most recent guest call into an HLE function on this thread.
inline thread_local VAddr g_guest_caller_address{};
inline thread_local VAddr g_host_import_target{};

/// How many results of one HLE function are written to the log.
inline constexpr u32 HleTraceLimit = 8;

/// Writes the result an HLE function handed back to the game. `signature` names the function.
void TraceHleResult(const char* signature, u32 result, VAddr caller);

/// Audio and network calls are logged even when they succeed, to show the order the game makes
/// them in.
constexpr bool IsTracedLibrary(std::string_view signature) {
    return signature.find("Ngs2") != std::string_view::npos ||
           signature.find("Audio") != std::string_view::npos ||
           signature.find("Ajm") != std::string_view::npos ||
           signature.find("::Np") != std::string_view::npos ||
           signature.find("::Http") != std::string_view::npos;
}

/// The last HLE call of one thread, read by the watchdog when the picture stops updating.
struct HleThreadState {
    std::atomic<const char*> function{};
    std::atomic<VAddr> caller{};
    std::atomic<u64> calls{};
    std::atomic<bool> inside{};
    /// What a blocked call is waiting for. Only for the watchdog, so a torn read is harmless.
    char detail[96]{};
};

/// Adds the calling thread to the watchdog and starts the watchdog on first use.
HleThreadState* RegisterHleThread();
inline thread_local HleThreadState* g_hle_thread{};

/// Notes what the calling thread is about to block on.
template <typename... Args>
void SetHleWaitDetail(fmt::format_string<Args...> format, Args&&... args) {
    if (HleThreadState* const state = g_hle_thread) {
        const auto end = fmt::format_to_n(state->detail, sizeof(state->detail) - 1, format,
                                          std::forward<Args>(args)...);
        *end.out = '\0';
    }
}

/// Frames the video output has flipped so far.
inline std::atomic<u64> g_flip_count{};

template <auto f, bool posix_to_orbis = false>
struct HostCallWrapperImpl;

template <class ReturnType, class... Args, PS4_SYSV_ABI ReturnType (*func)(Args...),
          bool posix_to_orbis>
struct HostCallWrapperImpl<func, posix_to_orbis> {
    static ReturnType PS4_SYSV_ABI wrap(Args... args) {
        const VAddr previous_caller = g_guest_caller_address;
        if (g_host_import_target != reinterpret_cast<VAddr>(&wrap)) {
            g_guest_caller_address = reinterpret_cast<VAddr>(__builtin_return_address(0));
        }
        if (!g_hle_thread) {
            g_hle_thread = RegisterHleThread();
        }
        HleThreadState* const state = g_hle_thread;
        state->function.store(__PRETTY_FUNCTION__, std::memory_order_relaxed);
        state->caller.store(g_guest_caller_address, std::memory_order_relaxed);
        state->calls.fetch_add(1, std::memory_order_relaxed);
        state->detail[0] = '\0';
        state->inside.store(true, std::memory_order_relaxed);
        SCOPE_EXIT {
            state->inside.store(false, std::memory_order_relaxed);
            g_guest_caller_address = previous_caller;
        };

        if constexpr (std::is_void_v<ReturnType>) {
            func(args...);
        } else {
            const ReturnType result = func(args...);
            if constexpr ((std::is_integral_v<ReturnType> || std::is_enum_v<ReturnType>) &&
                          sizeof(ReturnType) == sizeof(u32)) {
                static std::atomic<u32> traced{0};
                static constexpr bool always = IsTracedLibrary(__PRETTY_FUNCTION__);
                const u32 value = static_cast<u32>(result);
                const bool failed = (value >> 24) == 0x80 || (posix_to_orbis && value != 0);
                if ((always || failed) && traced.load(std::memory_order_relaxed) < HleTraceLimit &&
                    traced.fetch_add(1, std::memory_order_relaxed) < HleTraceLimit) {
                    TraceHleResult(__PRETTY_FUNCTION__, value, g_guest_caller_address);
                }
            }
            if constexpr (posix_to_orbis) {
                static_assert(std::is_integral_v<ReturnType>,
                              "POSIX-to-Orbis conversion requires an integer result");
                if (result != 0) {
                    return static_cast<ReturnType>(static_cast<u32>(result) +
                                                   ORBIS_KERNEL_ERROR_UNKNOWN);
                }
            }
            return result;
        }
    }
};

} // namespace Core

template <auto function, bool posix_to_orbis = false>
u64 HleFunctionAddress() {
    using Wrapper = Core::HostCallWrapperImpl<function, posix_to_orbis>;
    return reinterpret_cast<u64>(&Wrapper::wrap);
}

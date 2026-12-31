// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
// Modified by the P4SE project, 2026-12-31.

#pragma once

#include <array>
#include <filesystem>
#include <memory>
#include <string_view>
#include <string_view>
#include <spdlog/common.h>
#include <spdlog/details/log_msg.h>
#include <spdlog/formatter.h>
#include <spdlog/sinks/base_sink.h>

namespace Common::Log {
static constexpr unsigned long long UNLIMITED_SIZE = 0;

/*
 * Trivial file sink with two files as target : main and session
 */
class LogFileSink final : public spdlog::sinks::base_sink<std::mutex> {
public:
    explicit LogFileSink(const spdlog::filename_t& main_filename, bool truncate = false,
                         unsigned long long size_limit = UNLIMITED_SIZE)
        : _size_limit{size_limit} {
        main_file_helper_.open(main_filename, truncate);
    }

    spdlog::details::file_helper main_file_helper_;
    spdlog::details::file_helper session_file_helper_;

    unsigned long long _size_limit;

    /// Also splits the current game session into one file per section.
    void OpenSections(const std::filesystem::path& directory, bool truncate) {
        std::lock_guard lock{this->mutex_};
        std::filesystem::create_directories(directory);
        for (size_t i = 0; i < SectionNames.size(); ++i) {
            section_helpers_[i].open((directory / SectionNames[i]).string(), truncate);
            section_sizes_[i] = 0;
        }
        sections_open_ = true;
    }

private:
    static constexpr std::array<const char*, 7> SectionNames{
        "core.log", "graphics.log", "audio.log", "input.log",
        "files.log", "game.log", "system.log"};

    static size_t SectionOf(std::string_view name) {
        const auto has = [name](std::string_view part) {
            return name.find(part) != std::string_view::npos;
        };
        if (name == "Tty") {
            return 5;
        }
        if (has("Render") || has("Shader") || has("Gnm") || has("VideoOut")) {
            return 1;
        }
        if (has("Audio") || has("Ajm") || has("Ngs2") || has("Voice")) {
            return 2;
        }
        if (has("Pad") || has("Input") || has("Mouse")) {
            return 3;
        }
        if (has("Fs") || has("Filesystem") || has("SaveData")) {
            return 4;
        }
        if (name.starts_with("Core") || name.starts_with("Kernel") ||
            name.starts_with("Common") || name == "Loader" || name == "Config") {
            return 0;
        }
        return 6;
    }

    std::array<spdlog::details::file_helper, SectionNames.size()> section_helpers_;
    std::array<unsigned long long, SectionNames.size()> section_sizes_{};
    bool sections_open_ = false;

protected:
    void sink_it_(const spdlog::details::log_msg& msg) override {
        spdlog::memory_buf_t formatted;
        this->formatter_->format(msg, formatted);

        if (sections_open_) {
            const size_t section = SectionOf({msg.logger_name.data(), msg.logger_name.size()});
            if (_size_limit == UNLIMITED_SIZE || section_sizes_[section] < _size_limit ||
                msg.log_level == spdlog::level::critical) {
                section_helpers_[section].write(formatted);
                section_sizes_[section] += formatted.size();
            }
        }

        if (session_file_helper_.filename().empty()) {
            // always log in the main file, it shouldnt be too big
            main_file_helper_.write(formatted);
        } else if (_current_size < _size_limit || msg.log_level == spdlog::level::critical) {
            session_file_helper_.write(formatted);
            _current_size += formatted.size();
        }
    }

    void flush_() override {
        main_file_helper_.flush();
        session_file_helper_.flush();
        if (sections_open_) {
            for (auto& helper : section_helpers_) {
                helper.flush();
            }
        }
    }

    unsigned long long _current_size = 0;
};
} // namespace Common::Log

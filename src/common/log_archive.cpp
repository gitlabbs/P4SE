// SPDX-FileCopyrightText: Copyright 2026 P4SE Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdlib>
#include <ctime>
#include <fstream>
#include <string>
#include <vector>
#include <fmt/chrono.h>
#include <fmt/format.h>
#include <hwinfo/hwinfo.h>
#include <miniz.h>

#include "common/log_archive.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "common/scm_rev.h"

namespace Common {

namespace {

namespace fs = std::filesystem;

// Only the last part of a huge log goes into the archive.
constexpr std::uintmax_t MaxFileSize = 64 * 1024 * 1024;

std::string HomeDirectory() {
#ifdef _WIN32
    const wchar_t* home = _wgetenv(L"USERPROFILE");
    return home ? FS::PathToUTF8String(fs::path{home}) : std::string{};
#else
    const char* home = std::getenv("HOME");
    return home ? std::string{home} : std::string{};
#endif
}

void ReplaceAll(std::string& text, const std::string& from, const std::string& to) {
    if (from.empty()) {
        return;
    }
    for (auto pos = text.find(from); pos != std::string::npos;
         pos = text.find(from, pos + to.size())) {
        text.replace(pos, from.size(), to);
    }
}

// Removes the account name from paths, in every separator style.
void HideUserName(std::string& text) {
    const std::string home = HomeDirectory();
    if (home.size() < 4) {
        return;
    }
    std::string forward = home;
    ReplaceAll(forward, "\\", "/");
    std::string backward = forward;
    ReplaceAll(backward, "/", "\\");
    std::string escaped = forward;
    ReplaceAll(escaped, "/", "\\\\");
    for (const auto& variant : {escaped, backward, forward}) {
        ReplaceAll(text, variant, "<user>");
    }
}

bool AddText(mz_zip_archive& zip, const std::string& name, std::string text) {
    HideUserName(text);
    return mz_zip_writer_add_mem(&zip, name.c_str(), text.data(), text.size(),
                                 MZ_DEFAULT_COMPRESSION);
}

bool AddFile(mz_zip_archive& zip, const std::string& name, const fs::path& path) {
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    std::ifstream file(path, std::ios::binary);
    if (ec || !file) {
        return false;
    }
    if (size > MaxFileSize) {
        file.seekg(static_cast<std::streamoff>(size - MaxFileSize));
    }
    std::string text(std::istreambuf_iterator<char>(file), {});
    return AddText(zip, name, std::move(text));
}

void AddDirectory(mz_zip_archive& zip, const std::string& prefix, const fs::path& directory) {
    std::error_code ec;
    for (fs::recursive_directory_iterator it(directory, ec), end; !ec && it != end;
         it.increment(ec)) {
        std::error_code type_error;
        if (it->is_regular_file(type_error)) {
            auto name = FS::PathToUTF8String(it->path().lexically_relative(directory));
            ReplaceAll(name, "\\", "/"); // Zip names always use forward slashes.
            AddFile(zip, prefix + name, it->path());
        }
    }
}

std::string SystemInfo() {
    std::string info = fmt::format("P4SE {}\ncore: {}\ncommit: {}\nbuild date: {}\n", P4SE_VERSION,
                                   g_version, g_scm_rev, g_scm_date);
    const hwinfo::OS os;
    info += fmt::format("OS: {}\n", os.name());
    for (const auto& cpu : hwinfo::getAllCPUs()) {
        info += fmt::format("CPU: {} ({} cores, {} threads)\n", cpu.modelName(),
                            cpu.numPhysicalCores(), cpu.numLogicalCores());
    }
    const hwinfo::Memory memory;
    info += fmt::format("RAM: {} MiB\n", memory.total_Bytes() / (1024 * 1024));
    return info;
}

} // namespace

void RotateLogs() {
    const auto logs = FS::GetUserPath(FS::PathType::LogDir);
    std::error_code ec;
    // Only a game run writes the sections, so opening the library alone rotates nothing.
    const auto size = fs::file_size(logs / "sections" / "core.log", ec);
    if (ec || size == 0) {
        return;
    }
    const auto previous_1 = logs / "previous_1";
    const auto previous_2 = logs / "previous_2";
    fs::remove_all(previous_2, ec);
    fs::rename(previous_1, previous_2, ec);
    fs::create_directories(previous_1, ec);

    std::vector<fs::path> current;
    for (fs::directory_iterator it(logs, ec), end; !ec && it != end; it.increment(ec)) {
        const auto name = it->path().filename();
        if (name != "previous_1" && name != "previous_2") {
            current.push_back(it->path());
        }
    }
    for (const auto& path : current) {
        fs::rename(path, previous_1 / path.filename(), ec);
    }
}

std::optional<std::filesystem::path> SaveLogArchive() {
    Log::Flush();

    const auto user_dir = FS::GetUserPath(FS::PathType::UserDir);
    const std::time_t now = std::time(nullptr);
    const auto path = FS::GetUserPath(FS::PathType::LogDir).parent_path() / "archives" /
                      fmt::format("P4SE_v{}_{:%Y-%m-%d_%H-%M-%S}.zip", P4SE_VERSION,
                                  *std::localtime(&now));

    mz_zip_archive zip{};
    if (!mz_zip_writer_init_heap(&zip, 0, 0)) {
        return std::nullopt;
    }

    // users.json and keys are deliberately left out: they hold passwords and secrets.
    AddText(zip, "system.txt", SystemInfo());
    AddDirectory(zip, "log/", FS::GetUserPath(FS::PathType::LogDir));
    AddDirectory(zip, "custom_configs/", FS::GetUserPath(FS::PathType::CustomConfigs));
    AddFile(zip, "config.json", user_dir / "config.json");

    void* data = nullptr;
    size_t size = 0;
    const bool finished = mz_zip_writer_finalize_heap_archive(&zip, &data, &size);
    mz_zip_writer_end(&zip);
    if (!finished) {
        return std::nullopt;
    }

    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary);
    out.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
    out.close();
    mz_free(data);
    if (!out) {
        return std::nullopt;
    }
    return path;
}

} // namespace Common

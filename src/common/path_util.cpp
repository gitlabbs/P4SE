// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
// Modified by the P4SE project, 2026-12-31.

#include <fstream>
#include <unordered_map>
#include "common/logging/log.h"
#include "common/path_util.h"
#include "common/scope_exit.h"
#include "common/types.h"
#include "core/file_sys/ifile.h"

#ifdef __APPLE__
#include <CoreFoundation/CFBundle.h>
#include <dlfcn.h>
#include <sys/param.h>
#endif

#ifndef MAX_PATH
#ifdef _WIN32
// This is the maximum number of UTF-16 code units permissible in Windows file paths
#define MAX_PATH 260
#include <Shlobj.h>
#include <windows.h>
#else
// This is the maximum number of UTF-8 code units permissible in all other OSes' file paths
#define MAX_PATH 1024
#endif
#endif

namespace Common::FS {

namespace fs = std::filesystem;

#ifdef __APPLE__
using IsTranslocatedURLFunc = Boolean (*)(CFURLRef path, bool* isTranslocated,
                                          CFErrorRef* __nullable error);
using CreateOriginalPathForURLFunc = CFURLRef __nullable (*)(CFURLRef translocatedPath,
                                                             CFErrorRef* __nullable error);

static CFURLRef UntranslocateBundlePath(const CFURLRef bundle_path) {
    if (void* security_handle =
            dlopen("/System/Library/Frameworks/Security.framework/Security", RTLD_LAZY)) {
        SCOPE_EXIT {
            dlclose(security_handle);
        };

        const auto IsTranslocatedURL = reinterpret_cast<IsTranslocatedURLFunc>(
            dlsym(security_handle, "SecTranslocateIsTranslocatedURL"));
        const auto CreateOriginalPathForURL = reinterpret_cast<CreateOriginalPathForURLFunc>(
            dlsym(security_handle, "SecTranslocateCreateOriginalPathForURL"));

        bool is_translocated = false;
        if (IsTranslocatedURL && CreateOriginalPathForURL &&
            IsTranslocatedURL(bundle_path, &is_translocated, nullptr) && is_translocated) {
            return CreateOriginalPathForURL(bundle_path, nullptr);
        }
    }
    return nullptr;
}

static std::optional<std::filesystem::path> GetBundleParentDirectory() {
    if (CFBundleRef bundle_ref = CFBundleGetMainBundle()) {
        if (CFURLRef bundle_url_ref = CFBundleCopyBundleURL(bundle_ref)) {
            SCOPE_EXIT {
                CFRelease(bundle_url_ref);
            };

            CFURLRef untranslocated_url_ref = UntranslocateBundlePath(bundle_url_ref);
            SCOPE_EXIT {
                if (untranslocated_url_ref) {
                    CFRelease(untranslocated_url_ref);
                }
            };

            char app_bundle_path[MAXPATHLEN];
            if (CFURLGetFileSystemRepresentation(
                    untranslocated_url_ref ? untranslocated_url_ref : bundle_url_ref, true,
                    reinterpret_cast<u8*>(app_bundle_path), sizeof(app_bundle_path))) {
                std::filesystem::path bundle_path{app_bundle_path};
                return bundle_path.parent_path();
            }
        }
    }
    return std::nullopt;
}
#endif

// P4SE keeps everything in "Documents\doax3", in folders named by what they hold. Builds before 15
// used "user" next to p4se.exe; that folder is copied over once and left untouched.
struct DataLayout {
    std::filesystem::path root;
    bool documents; // false: the old "user" layout
};

#ifdef _WIN32
static constexpr auto DATA_MARKER = "p4se-data.txt";

static bool CopyTree(const std::filesystem::path& from, const std::filesystem::path& to) {
    std::error_code ec;
    if (!std::filesystem::exists(from, ec)) {
        return true;
    }
    std::filesystem::create_directories(to.parent_path(), ec);
    std::filesystem::copy(from, to,
                          std::filesystem::copy_options::recursive |
                              std::filesystem::copy_options::overwrite_existing,
                          ec);
    return !ec;
}

/// Copies an old "user" folder into the new layout. False if anything could not be copied.
static bool CopyOldData(const std::filesystem::path& old_dir, const std::filesystem::path& root) {
    namespace fs = std::filesystem;
    std::error_code ec;
    bool ok = true;
    for (fs::directory_iterator it(old_dir, ec), end; !ec && it != end; it.increment(ec)) {
        const auto name = it->path().filename().string();
        if (name == "log" || name == "log_archives") {
            continue;
        }
        if (name == "cache" || name == "input_config" || name == "custom_configs" ||
            name == "addcont" || name == "mnt" || name == "host_overrides" ||
            name == "avatar_cache" || !it->is_directory(ec)) {
            ok &= CopyTree(it->path(), root / name);
        } else if (name == "screenshots") {
            ok &= CopyTree(it->path(), root / "image");
        } else if (name != "home") {
            ok &= CopyTree(it->path(), root / "system" / name);
        }
    }
    ok &= !ec;
    for (fs::directory_iterator it(old_dir / "home", ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_directory(ec)) {
            continue;
        }
        const auto user = it->path().filename();
        for (fs::directory_iterator entry(it->path(), ec); !ec && entry != end;
             entry.increment(ec)) {
            const auto name = entry->path().filename();
            ok &= CopyTree(entry->path(), name == "savedata"
                                              ? root / "saves" / user
                                              : root / "system" / "home" / user / name);
        }
        ok &= !ec;
    }
    return ok;
}

static DataLayout WindowsDataLayout() {
    namespace fs = std::filesystem;
    std::wstring module(32768, L'\0');
    const DWORD length =
        GetModuleFileNameW(nullptr, module.data(), static_cast<DWORD>(module.size()));
    module.resize(length);
    const auto old_dir = fs::path(module).parent_path() / PORTABLE_DIR;

    // The real Documents folder, which may have been moved, for example into OneDrive.
    wchar_t documents[MAX_PATH] = {0};
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_PERSONAL | CSIDL_FLAG_CREATE, nullptr, 0,
                                documents))) {
        return {old_dir, false};
    }
    const auto root = fs::path(documents) / "doax3";
    std::error_code ec;
    if (fs::exists(root / DATA_MARKER, ec)) {
        return {root, true};
    }
    fs::create_directories(root, ec);
    if (ec || (fs::exists(old_dir, ec) && !CopyOldData(old_dir, root))) {
        // Keep using the old folder, so that no save seems to disappear; retried next start.
        return {old_dir, false};
    }
    std::ofstream marker(root / DATA_MARKER);
    marker << "P4SE data folder.\n"
              "saves  - game saves\nimage  - photos and screenshots\n"
              "cache  - shader cache\nlogs   - logs (archives holds the saved ones)\n"
              "system - everything else the emulator needs\n";
    marker.close();
    return marker ? DataLayout{root, true} : DataLayout{old_dir, false};
}
#endif

static auto UserPaths = [] {
#ifdef _WIN32
    const auto [user_dir, documents] = WindowsDataLayout();
#else
    constexpr bool documents = false;
    // Try the portable user directory first.
    auto user_dir = std::filesystem::current_path() / PORTABLE_DIR;
    if (!std::filesystem::exists(user_dir)) {
        // If it doesn't exist, use the standard path for the platform instead.
#ifdef __APPLE__
        user_dir =
            std::filesystem::path(getenv("HOME")) / "Library" / "Application Support" / "P4SE";
#elif defined(__linux__)
        const char* xdg_data_home = getenv("XDG_DATA_HOME");
        if (xdg_data_home != nullptr && strlen(xdg_data_home) > 0) {
            user_dir = std::filesystem::path(xdg_data_home) / "P4SE";
        } else {
            user_dir = std::filesystem::path(getenv("HOME")) / ".local" / "share" / "P4SE";
        }
#endif
    }
#endif

    std::unordered_map<PathType, fs::path> paths;

    const auto create_path = [&](PathType shad_path, const fs::path& new_path) {
        std::filesystem::create_directories(new_path);
        paths.insert_or_assign(shad_path, new_path);
    };

    // Technical folders go under "system", out of the way of saves and pictures.
    const auto system_dir = documents ? user_dir / "system" : user_dir;

    create_path(PathType::UserDir, user_dir);
    create_path(PathType::LogDir, documents ? user_dir / "logs" / "game" : user_dir / LOG_DIR);
    create_path(PathType::ScreenshotsDir, user_dir / (documents ? "image" : SCREENSHOTS_DIR));
    create_path(PathType::ShaderDir, system_dir / SHADER_DIR);
    create_path(PathType::GameDataDir, system_dir / GAMEDATA_DIR);
    create_path(PathType::TempDataDir, system_dir / TEMPDATA_DIR);
    create_path(PathType::SysModuleDir, system_dir / SYSMODULES_DIR);
    create_path(PathType::DownloadDir, system_dir / DOWNLOAD_DIR);
    create_path(PathType::CapturesDir, system_dir / CAPTURES_DIR);
    create_path(PathType::CheatsDir, system_dir / CHEATS_DIR);
    create_path(PathType::PatchesDir, system_dir / PATCHES_DIR);
    create_path(PathType::MetaDataDir, system_dir / METADATA_DIR);
    create_path(PathType::CustomTrophy, system_dir / CUSTOM_TROPHY);
    create_path(PathType::CustomConfigs, user_dir / CUSTOM_CONFIGS);
    create_path(PathType::CacheDir, user_dir / CACHE_DIR);
    create_path(PathType::FontsDir, system_dir / FONTS_DIR);
    create_path(PathType::ImeDictionaryDir, system_dir / IME_DICTIONARY_DIR);
    create_path(PathType::TrophyDir, system_dir / TROPHY_DIR);
    create_path(PathType::HomeDir, system_dir / HOME_DIR);
    create_path(PathType::CustomModulesDir, system_dir / CUSTOM_MODULES_DIR);
    create_path(PathType::LicensesDir, system_dir / LICENSES_DIR);
    if (documents) {
        create_path(PathType::SavesDir, user_dir / "saves");
    } else {
        paths.insert_or_assign(PathType::SavesDir, fs::path{});
    }

    std::ofstream notice_file(system_dir / CUSTOM_TROPHY / "Notice.txt");
    if (notice_file.is_open()) {
        notice_file
            << "++++++++++++++++++++++++++++++++\n+ Custom Trophy Images / Sound "
               "+\n++++++++++++++++++++++++++++++++\n\nYou can add custom images to the "
               "trophies.\n*We recommend a square resolution image, for example 200x200, 500x500, "
               "the same size as the height and width.\nIn this folder ('user\\custom_trophy'), "
               "add the files with the following "
               "names:\n\nbronze.png\nsilver.png\ngold.png\nplatinum.png\n\nYou can add a custom "
               "sound for trophy notifications.\n*By default, no audio is played unless it is in "
               "this folder and you are using the QT version.\nIn this folder "
               "('user\\custom_trophy'), add the files with the following names:\n\ntrophy.mp3";
        notice_file.close();
    }

    return paths;
}();

bool ValidatePath(const fs::path& path) {
    if (path.empty()) {
        LOG_ERROR(Common_Filesystem, "Input path is empty, path={}", PathToUTF8String(path));
        return false;
    }

#ifdef _WIN32
    if (path.u16string().size() >= MAX_PATH) {
        LOG_ERROR(Common_Filesystem, "Input path is too long, path={}", PathToUTF8String(path));
        return false;
    }
#else
    if (path.u8string().size() >= MAX_PATH) {
        LOG_ERROR(Common_Filesystem, "Input path is too long, path={}", PathToUTF8String(path));
        return false;
    }
#endif

    return true;
}

std::string PathToUTF8String(const std::filesystem::path& path) {
    const auto u8_string = path.u8string();
    return std::string{u8_string.begin(), u8_string.end()};
}

const fs::path& GetUserPath(PathType shad_path) {
    return UserPaths.at(shad_path);
}

std::string GetUserPathString(PathType shad_path) {
    return PathToUTF8String(GetUserPath(shad_path));
}

void SetUserPath(PathType shad_path, const fs::path& new_path) {
    if (!std::filesystem::is_directory(new_path)) {
        LOG_ERROR(Common_Filesystem, "Filesystem object at new_path={} is not a directory",
                  PathToUTF8String(new_path));
        return;
    }

    UserPaths.insert_or_assign(shad_path, new_path);
}

std::optional<fs::path> FindGameByID(const fs::path& dir, const std::string& game_id,
                                     int max_depth) {
    const auto boot_path_for = [](const fs::path& root) -> std::optional<fs::path> {
        std::error_code ec;
        if (fs::is_directory(root, ec) && !ec) {
            if (!fs::exists(root / "sce_sys" / "param.sfo", ec)) {
                return std::nullopt;
            }
            if (auto eboot_path = root / "eboot.bin"; fs::exists(eboot_path, ec)) {
                return eboot_path;
            }
            for (const std::string_view suffix : {"-UPDATE", "-patch"}) {
                fs::path overlay = root;
                overlay += suffix;
                if (auto eboot2_path = overlay / "eboot2.bin"; fs::exists(eboot2_path, ec)) {
                    return eboot2_path;
                }
                fs::path overlay_zar = overlay;
                overlay_zar += ".zar";
                if (Core::FileSys::IsArchiveFile(overlay_zar) &&
                    Core::FileSys::ReadGameFile(overlay_zar, "sce_sys/param.sfo").has_value()) {
                    return root;
                }
            }
            if (auto eboot2_path = root / "eboot2.bin"; fs::exists(eboot2_path, ec)) {
                return eboot2_path;
            }
            return std::nullopt;
        }
        if (Core::FileSys::IsArchiveFile(root) &&
            Core::FileSys::ReadGameFile(root, "sce_sys/param.sfo").has_value()) {
            return root;
        }
        return std::nullopt;
    };

    bool is_different_game_root = false;

    // Check if this is a valid game root
    if (auto found = boot_path_for(dir)) {
        if (dir.filename() == game_id) { // Check if this is the game we're looking for
            return found;
        } else { // if not, don't waste time looking through game data folders in a different game
            is_different_game_root = true;
        }
    }

    if (is_different_game_root) {
        return std::nullopt;
    } else {
        if (auto found = boot_path_for(dir / game_id)) {
            return found;
        }
        if (auto found = boot_path_for(dir / (game_id + ".zar"))) {
            return found;
        }
    }

    if (max_depth <= 0) {
        return std::nullopt;
    }

    // Recursively search subdirectories
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        std::error_code entry_ec;
        if (!entry.is_directory(entry_ec) || entry_ec) {
            continue;
        }
        if (auto found = FindGameByID(entry.path(), game_id, max_depth - 1)) {
            return found;
        }
    }

    return std::nullopt;
}

} // namespace Common::FS

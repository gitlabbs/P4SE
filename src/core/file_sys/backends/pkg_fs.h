// SPDX-FileCopyrightText: Copyright 2027 P4SE Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "core/file_format/pkg/pkg_archive.h"
#include "core/file_sys/ifile.h"

namespace Core::FileSys {

/// Read-only view of the files inside an fPKG, without unpacking it.
class PkgBackend final : public IBackend {
public:
    explicit PkgBackend(const std::filesystem::path& path);

    bool IsOpen() const {
        return archive != nullptr;
    }

    bool Exists(std::string_view rel_path) override;
    bool IsDirectory(std::string_view rel_path) override;
    bool Stat(std::string_view rel_path, FileStat& out) override;
    std::unique_ptr<IFile> Open(std::string_view rel_path,
                                Common::FS::FileAccessMode mode) override;
    std::unique_ptr<IDirectory> OpenDir(std::string_view rel_path) override;
    bool IsReadOnly() const override {
        return true;
    }
    std::filesystem::path RootPath() const override {
        return path;
    }
    std::optional<std::vector<u8>> ReadFile(std::string_view rel_path) const override;

private:
    std::filesystem::path path;
    std::shared_ptr<Pkg::PkgArchive> archive;
};

struct PkgInfo {
    std::filesystem::path path;
    std::string title;
    std::string title_id;
    std::string content_id;
    std::string category;
    std::string app_ver;
};

/// param.sfo of a package, or nothing if it is not a usable fPKG.
std::optional<PkgInfo> ReadPkgInfo(const std::filesystem::path& path);

struct PkgSet {
    std::optional<PkgInfo> patch; ///< The newest update.
    std::vector<PkgInfo> addons;
};

/// Updates and add-ons lying next to the base game package (subfolders included).
PkgSet FindRelatedPkgs(const std::filesystem::path& base);

/// Contents of an add-on folder, plus add-on packages of the running game that share its title ID.
std::vector<std::filesystem::path> AddonCandidates(const std::filesystem::path& addon_dir);

} // namespace Core::FileSys

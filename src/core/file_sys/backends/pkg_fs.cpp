// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-FileCopyrightText: Copyright 2027 P4SE Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <condition_variable>
#include <cstring>
#include <functional>
#include <map>
#include <thread>

#include "common/elf_info.h"
#include "common/io_file.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "common/thread.h"
#include "core/file_format/psf.h"
#include "core/file_sys/backends/pkg_fs.h"
#include "core/kernel/kernel.h"

namespace Core::FileSys {

namespace {

// Reading happens on a host thread, not on the small stacks of guest threads.
class Worker {
public:
    Worker() : thread([this] { Loop(); }) {}

    void Run(std::function<void()> job) {
        std::scoped_lock caller{callers};
        std::unique_lock lock{mutex};
        pending = std::move(job);
        changed.notify_all();
        changed.wait(lock, [this] { return !pending; });
    }

private:
    void Loop() {
        Common::SetCurrentThreadName("P4SE:PkgIO");
        std::unique_lock lock{mutex};
        while (true) {
            changed.wait(lock, [this] { return bool(pending); });
            pending();
            pending = nullptr;
            changed.notify_all();
        }
    }

    std::mutex callers;
    std::mutex mutex;
    std::condition_variable changed;
    std::function<void()> pending;
    std::thread thread;
};

void OnWorker(std::function<void()> job) {
    // Never destroyed: the thread lives as long as the process.
    static Worker* worker = new Worker();
    worker->Run(std::move(job));
}

std::shared_ptr<Pkg::PkgArchive> OpenShared(const std::filesystem::path& path) {
    static std::mutex mutex;
    static std::map<std::filesystem::path, std::weak_ptr<Pkg::PkgArchive>> open;
    std::scoped_lock lock{mutex};
    if (auto archive = open[path].lock()) {
        return archive;
    }
    std::shared_ptr<Pkg::PkgArchive> archive;
    std::string error;
    OnWorker([&] { archive = Pkg::PkgArchive::Open(path, error); });
    if (!archive) {
        LOG_ERROR(Kernel_Fs, "Cannot open PKG {}: {}", Common::FS::PathToUTF8String(path), error);
    }
    open[path] = archive;
    return archive;
}

std::uint64_t ReadOnWorker(Pkg::PkgArchive& archive, std::uint32_t node, u64 offset, void* dst,
                           u64 size) {
    std::uint64_t done = 0;
    OnWorker([&] { done = archive.Read(node, offset, dst, size); });
    return done;
}

bool StatNode(const std::filesystem::path& path, const Pkg::PkgArchive& archive,
              std::uint32_t index, FileStat& out) {
    Common::FS::IOFile file(path, Common::FS::FileAccessMode::Read,
                            Common::FS::FileType::BinaryFile,
                            Common::FS::FileShareFlag::ShareReadWrite);
    const auto info = file.GetInfo();
    if (!info) {
        return false;
    }
    const auto inode = GetGuestInode(FileIdentity{
        .kind = FileIdentity::Kind::ArchiveEntry, .host = info->identity, .node = index});
    if (!inode) {
        return false;
    }
    const auto& node = archive.GetNode(index);
    out = {
        .size = node.size,
        .inode = *inode,
        .mtime_sec = info->mtime_sec,
        .mtime_nsec = info->mtime_nsec,
        .atime_sec = info->atime_sec,
        .atime_nsec = info->atime_nsec,
        .ctime_sec = info->ctime_sec,
        .ctime_nsec = info->ctime_nsec,
        .is_directory = node.is_directory,
    };
    return true;
}

class PkgFile final : public IFile {
public:
    PkgFile(std::filesystem::path path, std::shared_ptr<Pkg::PkgArchive> archive,
            std::uint32_t node)
        : path(std::move(path)), archive(std::move(archive)), node(node),
          size(this->archive->GetNode(node).size) {}

    s64 Read(void* dst, u64 count) override {
        std::scoped_lock lock{mutex};
        const u64 done = ReadOnWorker(*archive, node, position, dst, count);
        if (done == 0 && count != 0 && position < size) {
            return -1;
        }
        position += done;
        return static_cast<s64>(done);
    }
    s64 Write(const void*, u64) override {
        return -1;
    }
    bool Seek(s64 offset, Common::FS::SeekOrigin origin) override {
        std::scoped_lock lock{mutex};
        s64 base = 0;
        if (origin == Common::FS::SeekOrigin::CurrentPosition) {
            base = static_cast<s64>(position);
        } else if (origin == Common::FS::SeekOrigin::End) {
            base = static_cast<s64>(size);
        }
        if (base + offset < 0) {
            return false;
        }
        position = static_cast<u64>(base + offset);
        return true;
    }
    u64 Tell() const override {
        std::scoped_lock lock{mutex};
        return position;
    }
    u64 Size() const override {
        return size;
    }
    bool Flush() override {
        return true;
    }
    bool IsOpen() const override {
        return true;
    }
    std::optional<std::filesystem::path> GetMetadataHostPath() const override {
        return path;
    }
    void Stat(FileStat& out) override {
        out = {};
        StatNode(path, *archive, node, out);
    }
    MmapPolicy GetMmapPolicy() const override {
        return MmapPolicy::Copy;
    }

    bool Map(VAddr addr, u64 map_size, u64 offset, MemoryMapFlags, MemoryProt raw_prot) override {
        auto& address_space = Core::Memory::Instance()->GetAddressSpace();
        address_space.Map(addr, map_size);
        auto* dst = std::bit_cast<u8*>(addr);
        const u64 done = ReadOnWorker(*archive, node, offset, dst, map_size);
        std::memset(dst + done, 0, map_size - done);

        Core::MemoryPermission perms{};
        if (True(raw_prot & MemoryProt::CpuRead)) {
            perms |= Core::MemoryPermission::Read;
        }
        if (True(raw_prot & MemoryProt::CpuWrite)) {
            perms |= Core::MemoryPermission::Write;
        }
        if (True(raw_prot & MemoryProt::CpuExec)) {
            perms |= Core::MemoryPermission::Execute;
        }
        address_space.Protect(addr, map_size, perms);
        return true;
    }

private:
    std::filesystem::path path;
    std::shared_ptr<Pkg::PkgArchive> archive;
    std::uint32_t node;
    u64 size;
    mutable std::mutex mutex;
    u64 position{0};
};

class PkgDirectory final : public IDirectory {
public:
    PkgDirectory(const Pkg::PkgArchive& archive, std::uint32_t index) {
        for (const auto& [key, child] : archive.GetNode(index).children) {
            const auto& node = archive.GetNode(child);
            entries.push_back({node.name, node.is_directory, node.size});
        }
    }
    bool Next(DirEntry& out) override {
        if (next >= entries.size()) {
            return false;
        }
        out = entries[next++];
        return true;
    }
    void Rewind() override {
        next = 0;
    }

private:
    std::vector<DirEntry> entries;
    std::size_t next{0};
};

bool IsPkgPath(const std::filesystem::path& path) {
    auto extension = path.extension().string();
    std::ranges::transform(extension, extension.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return extension == ".pkg";
}

} // namespace

PkgBackend::PkgBackend(const std::filesystem::path& path)
    : path(path), archive(OpenShared(path)) {}

bool PkgBackend::Exists(std::string_view rel_path) {
    return archive && archive->Find(rel_path) != Pkg::PkgArchive::InvalidNode;
}

bool PkgBackend::IsDirectory(std::string_view rel_path) {
    const auto node = archive ? archive->Find(rel_path) : Pkg::PkgArchive::InvalidNode;
    return node != Pkg::PkgArchive::InvalidNode && archive->GetNode(node).is_directory;
}

bool PkgBackend::Stat(std::string_view rel_path, FileStat& out) {
    const auto node = archive ? archive->Find(rel_path) : Pkg::PkgArchive::InvalidNode;
    return node != Pkg::PkgArchive::InvalidNode && StatNode(path, *archive, node, out);
}

std::unique_ptr<IFile> PkgBackend::Open(std::string_view rel_path,
                                        Common::FS::FileAccessMode mode) {
    if (!archive || mode != Common::FS::FileAccessMode::Read) {
        return nullptr;
    }
    const auto node = archive->Find(rel_path);
    if (node == Pkg::PkgArchive::InvalidNode || archive->GetNode(node).is_directory) {
        return nullptr;
    }
    return std::make_unique<PkgFile>(path, archive, node);
}

std::unique_ptr<IDirectory> PkgBackend::OpenDir(std::string_view rel_path) {
    const auto node = archive ? archive->Find(rel_path) : Pkg::PkgArchive::InvalidNode;
    if (node == Pkg::PkgArchive::InvalidNode || !archive->GetNode(node).is_directory) {
        return nullptr;
    }
    return std::make_unique<PkgDirectory>(*archive, node);
}

std::optional<std::vector<u8>> PkgBackend::ReadFile(std::string_view rel_path) const {
    std::optional<std::vector<u8>> data;
    if (archive) {
        OnWorker([&] { data = archive->ReadFile(rel_path); });
    }
    return data;
}

std::optional<PkgInfo> ReadPkgInfo(const std::filesystem::path& path) {
    // The library looks at every package in the folder, so avoid opening the file system.
    auto data = Pkg::PkgArchive::ReadPlainEntry(path, Pkg::PkgArchive::ParamSfoId);
    if (!data) {
        data = PkgBackend(path).ReadFile("sce_sys/param.sfo");
    }
    PSF psf;
    if (!data || !psf.Open(*data)) {
        return std::nullopt;
    }
    const auto get = [&](const char* key) { return std::string(psf.GetString(key).value_or("")); };
    return PkgInfo{path,          get("TITLE"),    get("TITLE_ID"),
                   get("CONTENT_ID"), get("CATEGORY"), get("APP_VER")};
}

PkgSet FindRelatedPkgs(const std::filesystem::path& base) {
    PkgSet set;
    const auto game = ReadPkgInfo(base);
    if (!game) {
        return set;
    }
    std::error_code ec;
    std::filesystem::recursive_directory_iterator it(
        std::filesystem::absolute(base).parent_path(),
        std::filesystem::directory_options::skip_permission_denied, ec),
        end;
    for (; !ec && it != end; it.increment(ec)) {
        if (it.depth() >= 2) {
            it.disable_recursion_pending();
        }
        std::error_code type_error;
        if (!it->is_regular_file(type_error) || !IsPkgPath(it->path())) {
            continue;
        }
        auto info = ReadPkgInfo(it->path());
        if (!info || info->title_id != game->title_id) {
            continue;
        }
        if (info->category.starts_with("gp")) {
            if (!set.patch || info->app_ver > set.patch->app_ver) {
                set.patch = std::move(info);
            }
        } else if (info->category.starts_with("ac")) {
            set.addons.push_back(std::move(*info));
        }
    }
    return set;
}

std::vector<std::filesystem::path> AddonCandidates(const std::filesystem::path& addon_dir) {
    std::vector<std::filesystem::path> paths;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(addon_dir, ec), end; !ec && it != end;
         it.increment(ec)) {
        if (it->is_directory() || IsArchiveFile(it->path())) {
            paths.push_back(it->path());
        }
    }
    const auto& game = Common::ElfInfo::Instance().GetGameFolder();
    if (IsPkgPath(game)) {
        for (const auto& addon : FindRelatedPkgs(game).addons) {
            if (addon.title_id == addon_dir.filename().string()) {
                paths.push_back(addon.path);
            }
        }
    }
    return paths;
}

} // namespace Core::FileSys

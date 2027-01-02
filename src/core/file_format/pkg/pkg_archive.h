// SPDX-FileCopyrightText: Copyright 2027 P4SE Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Core::Pkg {

struct Node {
    std::string name;
    bool is_directory{false};
    std::uint64_t size{0};
    /// First block in the inner file system image.
    std::uint32_t first_block{0};
    /// Index into the package entry table for files stored outside the image, or -1.
    int entry{-1};
    /// Keys are lower case: the guest file system is matched case insensitively.
    std::map<std::string, std::uint32_t> children;
};

/// Read-only random access to the files of a fake-signed PKG. Nothing is unpacked to disk:
/// sectors are decrypted and blocks decompressed when they are asked for.
class PkgArchive {
public:
    static constexpr std::uint32_t InvalidNode = ~0u;

    /// Returns nullptr and fills error if the file cannot be opened.
    static std::shared_ptr<PkgArchive> Open(const std::filesystem::path& path, std::string& error);

    /// Reads one unencrypted entry (param.sfo, icon0.png) without opening the file system,
    /// which is much faster than Open. Returns nothing if the entry is absent or encrypted.
    static std::optional<std::vector<std::uint8_t>> ReadPlainEntry(
        const std::filesystem::path& path, std::uint32_t id);

    static constexpr std::uint32_t ParamSfoId = 0x1000;
    static constexpr std::uint32_t Icon0Id = 0x1200;

    std::uint32_t Find(std::string_view path) const;
    const Node& GetNode(std::uint32_t index) const {
        return nodes[index];
    }
    std::uint64_t Read(std::uint32_t node, std::uint64_t offset, void* dst, std::uint64_t size);
    std::optional<std::vector<std::uint8_t>> ReadFile(std::string_view path);

private:
    struct Entry {
        std::array<std::uint8_t, 32> raw;
        std::uint32_t id, name_offset, flags1, flags2, offset, size;
    };
    using Block = std::shared_ptr<const std::vector<std::uint8_t>>;

    PkgArchive() = default;
    bool Load(const std::filesystem::path& path, std::string& error);
    bool OpenFile(const std::filesystem::path& path, std::string& error);
    bool ReadEntries(std::string& error, bool with_keys);
    bool OpenImage(std::string& error);
    bool ReadTree(std::string& error);
    void AddEntryFiles();

    bool ReadRaw(std::uint64_t offset, void* dst, std::uint64_t size);
    bool ReadDecrypted(std::uint64_t offset, std::uint8_t* dst, std::uint64_t size);
    Block GetBlock(std::uint64_t index);
    std::optional<std::vector<std::uint8_t>> ReadEntry(const Entry& entry);
    std::uint32_t AddNode(std::uint32_t parent, Node node);

    std::mutex mutex;
    std::ifstream file;
    std::uint64_t file_size{0};
    std::uint64_t image_offset{0};
    std::uint64_t image_size{0};
    std::uint64_t pfsc_offset{0};
    std::array<std::uint8_t, 16> data_key{};
    std::array<std::uint8_t, 16> tweak_key{};
    std::array<std::uint8_t, 32> entry_key3{};
    std::array<std::uint8_t, 32> image_key{};
    bool has_image_key{false};
    std::vector<std::uint64_t> block_offsets;
    std::vector<Entry> entries;
    std::vector<Node> nodes;

    static constexpr std::size_t CacheBlocks = 4096; // 256 MiB
    std::list<std::pair<std::uint64_t, Block>> cache;
    std::unordered_map<std::uint64_t, decltype(cache)::iterator> cache_index;
};

} // namespace Core::Pkg

// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-FileCopyrightText: Copyright 2027 P4SE Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Key derivation follows the fPKG reader that shadPS4 carried until 2025.

#include <algorithm>
#include <cstring>
#include <openssl/aes.h>
#include <openssl/bn.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/sha.h>
#include <zlib.h>

#include "core/file_format/pkg/pkg_archive.h"
#include "core/file_format/pkg/pkg_entry_names.h"
#include "core/file_format/pkg/pkg_keys.h"

namespace Core::Pkg {

namespace {

constexpr std::uint64_t SectorSize = 0x1000;
constexpr std::uint64_t BlockSize = 0x10000;
/// The first block of the outer image holds its header and is not encrypted.
constexpr std::uint64_t FirstEncryptedSector = BlockSize / SectorSize;
constexpr std::uint32_t PkgMagic = 0x7F434E54;
constexpr std::uint32_t PfscMagic = 0x43534650;
constexpr std::size_t InodeSize = 0xA8;
constexpr std::size_t InodesPerBlock = BlockSize / InodeSize;

std::uint32_t Be32(const std::uint8_t* p) {
    return std::uint32_t{p[0]} << 24 | std::uint32_t{p[1]} << 16 | std::uint32_t{p[2]} << 8 | p[3];
}

std::uint64_t Be64(const std::uint8_t* p) {
    return std::uint64_t{Be32(p)} << 32 | Be32(p + 4);
}

template <typename T>
T Le(const std::uint8_t* p) {
    T value;
    std::memcpy(&value, p, sizeof(T));
    return value;
}

std::string Lower(std::string_view text) {
    std::string out(text);
    for (auto& c : out) {
        if (c >= 'A' && c <= 'Z') {
            c += 'a' - 'A';
        }
    }
    return out;
}

// RSA with PKCS #1 v1.5 padding, private key operation. Yields the first 32 message bytes.
bool RsaDecrypt(const std::uint8_t* modulus, const std::uint8_t* exponent,
                const std::uint8_t* cipher, std::array<std::uint8_t, 32>& out) {
    BN_CTX* ctx = BN_CTX_new();
    BIGNUM* n = BN_bin2bn(modulus, 256, nullptr);
    BIGNUM* d = BN_bin2bn(exponent, 256, nullptr);
    BIGNUM* c = BN_bin2bn(cipher, 256, nullptr);
    BIGNUM* m = BN_new();
    std::array<std::uint8_t, 256> plain{};
    bool ok = ctx && n && d && c && m && BN_mod_exp(m, c, d, n, ctx) == 1;
    if (ok) {
        const int length = BN_num_bytes(m);
        BN_bn2bin(m, plain.data() + plain.size() - length);
        ok = plain[0] == 0 && plain[1] == 2;
    }
    if (ok) {
        const auto end = std::find(plain.begin() + 2, plain.end(), 0);
        ok = plain.end() - end > 32;
        if (ok) {
            std::copy_n(end + 1, out.size(), out.begin());
        }
    }
    BN_free(m);
    BN_free(c);
    BN_free(d);
    BN_free(n);
    BN_CTX_free(ctx);
    return ok;
}

bool AesCbcDecrypt(const std::array<std::uint8_t, 32>& iv_key, const std::uint8_t* in,
                   std::uint8_t* out, std::size_t size) {
    AES_KEY key;
    if (AES_set_decrypt_key(iv_key.data() + 16, 128, &key) != 0) {
        return false;
    }
    std::array<std::uint8_t, 16> iv;
    std::copy_n(iv_key.begin(), iv.size(), iv.begin());
    AES_cbc_encrypt(in, out, size, &key, iv.data(), AES_DECRYPT);
    return true;
}

} // namespace

std::shared_ptr<PkgArchive> PkgArchive::Open(const std::filesystem::path& path,
                                             std::string& error) {
    std::shared_ptr<PkgArchive> archive{new PkgArchive()};
    if (!archive->Load(path, error)) {
        return nullptr;
    }
    return archive;
}

std::optional<std::vector<std::uint8_t>> PkgArchive::ReadPlainEntry(
    const std::filesystem::path& path, std::uint32_t id) {
    PkgArchive archive;
    std::string error;
    if (!archive.OpenFile(path, error) || !archive.ReadEntries(error, false)) {
        return std::nullopt;
    }
    for (const Entry& e : archive.entries) {
        if (e.id == id && (e.flags1 & 0x80000000u) == 0) {
            return archive.ReadEntry(e);
        }
    }
    return std::nullopt;
}

bool PkgArchive::OpenFile(const std::filesystem::path& path, std::string& error) {
    file.open(path, std::ios::binary);
    std::error_code ec;
    file_size = std::filesystem::file_size(path, ec);
    if (!file || ec) {
        error = "cannot open the file";
        return false;
    }
    return true;
}

bool PkgArchive::Load(const std::filesystem::path& path, std::string& error) {
    if (!OpenFile(path, error)) {
        return false;
    }
    nodes.push_back(Node{.is_directory = true});
    if (!ReadEntries(error, true)) {
        return false;
    }
    if (image_size != 0 && (!OpenImage(error) || !ReadTree(error))) {
        return false;
    }
    AddEntryFiles();
    return true;
}

bool PkgArchive::ReadRaw(std::uint64_t offset, void* dst, std::uint64_t size) {
    if (offset > file_size || size > file_size - offset) {
        return false;
    }
    file.clear();
    file.seekg(static_cast<std::streamoff>(offset));
    file.read(static_cast<char*>(dst), static_cast<std::streamsize>(size));
    return file.gcount() == static_cast<std::streamsize>(size);
}

bool PkgArchive::ReadEntries(std::string& error, bool with_keys) {
    std::array<std::uint8_t, 0x420> header;
    if (!ReadRaw(0, header.data(), header.size()) || Be32(header.data()) != PkgMagic) {
        error = "not a PKG file";
        return false;
    }
    const std::uint32_t count = Be32(&header[0x10]);
    const std::uint32_t table = Be32(&header[0x18]);
    image_offset = Be64(&header[0x410]);
    image_size = Be64(&header[0x418]);
    if (count > 4096 || image_offset > file_size || image_size > file_size - image_offset) {
        error = "the file is damaged or incomplete";
        return false;
    }
    entries.resize(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        Entry& e = entries[i];
        if (!ReadRaw(table + std::uint64_t{i} * 32, e.raw.data(), e.raw.size())) {
            error = "the entry table is damaged";
            return false;
        }
        e.id = Be32(&e.raw[0]);
        e.name_offset = Be32(&e.raw[4]);
        e.flags1 = Be32(&e.raw[8]);
        e.flags2 = Be32(&e.raw[12]);
        e.offset = Be32(&e.raw[16]);
        e.size = Be32(&e.raw[20]);
    }

    if (!with_keys) {
        return true;
    }

    for (const Entry& e : entries) {
        if (e.id == 0x10) { // Entry keys: a digest, seven digests, seven RSA blocks.
            std::array<std::uint8_t, 256> key;
            if (ReadRaw(e.offset + 32 + 7 * 32 + 3 * 256, key.data(), key.size())) {
                RsaDecrypt(Keys::EntryKey3Modulus, Keys::EntryKey3PrivateExponent, key.data(),
                           entry_key3);
            }
        }
    }
    for (const Entry& e : entries) {
        if (e.id != 0x20) {
            continue;
        }
        std::array<std::uint8_t, 256> encrypted, decrypted;
        std::array<std::uint8_t, 64> input;
        std::array<std::uint8_t, 32> iv_key;
        std::copy(e.raw.begin(), e.raw.end(), input.begin());
        std::copy(entry_key3.begin(), entry_key3.end(), input.begin() + 32);
        SHA256(input.data(), input.size(), iv_key.data());
        has_image_key =
            ReadRaw(e.offset, encrypted.data(), encrypted.size()) &&
            AesCbcDecrypt(iv_key, encrypted.data(), decrypted.data(), decrypted.size()) &&
            RsaDecrypt(Keys::FakeModulus, Keys::FakePrivateExponent, decrypted.data(), image_key);
    }
    return true;
}

bool PkgArchive::OpenImage(std::string& error) {
    if (!has_image_key) {
        error = "this is not a fake-signed (fPKG) package";
        return false;
    }
    std::array<std::uint8_t, 20> seed{1, 0, 0, 0};
    if (!ReadRaw(image_offset + 0x370, seed.data() + 4, 16)) {
        error = "the file system image is damaged";
        return false;
    }
    std::array<std::uint8_t, 32> keys;
    unsigned int length = 0;
    HMAC(EVP_sha256(), image_key.data(), static_cast<int>(image_key.size()), seed.data(),
         seed.size(), keys.data(), &length);
    std::copy_n(keys.begin(), 16, tweak_key.begin());
    std::copy_n(keys.begin() + 16, 16, data_key.begin());

    // The compressed inner image starts on a block boundary inside the outer one.
    const std::uint64_t limit = std::min<std::uint64_t>(image_size, 256 * 1024 * 1024);
    std::array<std::uint8_t, 0x30> header;
    for (std::uint64_t offset = BlockSize; offset + header.size() <= limit; offset += BlockSize) {
        if (!ReadDecrypted(offset, header.data(), header.size())) {
            break;
        }
        if (Le<std::uint32_t>(header.data()) != PfscMagic) {
            continue;
        }
        pfsc_offset = offset;
        const auto block_size = Le<std::uint64_t>(&header[0x10]);
        const auto table = Le<std::uint64_t>(&header[0x18]);
        const auto data_length = Le<std::uint64_t>(&header[0x28]);
        const std::uint64_t count = data_length / BlockSize;
        if (block_size != BlockSize || count == 0 || count > (1u << 24)) {
            break;
        }
        block_offsets.resize(count + 1);
        if (!ReadDecrypted(offset + table, reinterpret_cast<std::uint8_t*>(block_offsets.data()),
                           block_offsets.size() * sizeof(std::uint64_t))) {
            break;
        }
        return true;
    }
    error = "the file system image could not be read";
    return false;
}

bool PkgArchive::ReadDecrypted(std::uint64_t offset, std::uint8_t* dst, std::uint64_t size) {
    if (offset > image_size || size > image_size - offset) {
        return false;
    }
    if (size == 0) {
        return true;
    }
    const std::uint64_t first = offset / SectorSize;
    const std::uint64_t last = (offset + size - 1) / SectorSize;
    std::vector<std::uint8_t> data((last - first + 1) * SectorSize);
    if (!ReadRaw(image_offset + first * SectorSize, data.data(), data.size())) {
        return false;
    }

    std::array<std::uint8_t, 32> xts_key;
    std::copy(data_key.begin(), data_key.end(), xts_key.begin());
    std::copy(tweak_key.begin(), tweak_key.end(), xts_key.begin() + 16);
    const std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)> ctx{EVP_CIPHER_CTX_new(),
                                                                              &EVP_CIPHER_CTX_free};
    if (!ctx || EVP_DecryptInit_ex(ctx.get(), EVP_aes_128_xts(), nullptr, xts_key.data(),
                                   nullptr) != 1) {
        return false;
    }
    std::array<std::uint8_t, SectorSize> plain;
    for (std::uint64_t sector = first; sector <= last; ++sector) {
        if (sector < FirstEncryptedSector) {
            continue;
        }
        std::uint8_t* p = data.data() + (sector - first) * SectorSize;
        std::array<std::uint8_t, 16> tweak{};
        std::memcpy(tweak.data(), &sector, sizeof(sector));
        int length = 0;
        if (EVP_DecryptInit_ex(ctx.get(), nullptr, nullptr, nullptr, tweak.data()) != 1 ||
            EVP_DecryptUpdate(ctx.get(), plain.data(), &length, p, SectorSize) != 1 ||
            length != static_cast<int>(SectorSize)) {
            return false;
        }
        std::memcpy(p, plain.data(), SectorSize);
    }
    std::memcpy(dst, data.data() + (offset - first * SectorSize), size);
    return true;
}

PkgArchive::Block PkgArchive::GetBlock(std::uint64_t index) {
    if (const auto it = cache_index.find(index); it != cache_index.end()) {
        cache.splice(cache.begin(), cache, it->second);
        return it->second->second;
    }
    if (index + 1 >= block_offsets.size()) {
        return nullptr;
    }
    const std::uint64_t begin = block_offsets[index];
    const std::uint64_t end = block_offsets[index + 1];
    if (end < begin) {
        return nullptr;
    }
    const std::uint64_t stored = end - begin;
    auto block = std::make_shared<std::vector<std::uint8_t>>(BlockSize, 0);
    if (stored == BlockSize) {
        if (!ReadDecrypted(pfsc_offset + begin, block->data(), BlockSize)) {
            return nullptr;
        }
    } else if (stored < BlockSize) {
        std::vector<std::uint8_t> packed(stored);
        uLongf length = BlockSize;
        if (!ReadDecrypted(pfsc_offset + begin, packed.data(), stored) ||
            uncompress(block->data(), &length, packed.data(), static_cast<uLong>(stored)) != Z_OK) {
            return nullptr;
        }
    } // A longer span marks a block of zeros.

    cache.emplace_front(index, block);
    cache_index[index] = cache.begin();
    if (cache.size() > CacheBlocks) {
        cache_index.erase(cache.back().first);
        cache.pop_back();
    }
    return block;
}

bool PkgArchive::ReadTree(std::string& error) {
    error = "the directory tree is damaged";
    const Block header = GetBlock(0);
    if (!header) {
        return false;
    }
    const auto inode_count = Le<std::uint64_t>(header->data() + 0x30);
    const auto super_root = Le<std::uint64_t>(header->data() + 0x48);
    if (inode_count > (1u << 20) || super_root >= inode_count) {
        return false;
    }

    struct Inode {
        std::uint64_t size;
        std::uint32_t blocks, first;
    };
    const auto read_inode = [&](std::uint64_t index) -> std::optional<Inode> {
        const Block block = GetBlock(1 + index / InodesPerBlock);
        if (index >= inode_count || !block) {
            return std::nullopt;
        }
        const std::uint8_t* p = block->data() + (index % InodesPerBlock) * InodeSize;
        return Inode{Le<std::uint64_t>(p + 8), Le<std::uint32_t>(p + 0x60),
                     Le<std::uint32_t>(p + 0x64)};
    };

    // Calls visit(name, type, inode) for every entry of a directory.
    const auto for_each = [&](const Inode& dir, auto&& visit) {
        for (std::uint32_t b = 0; b < dir.blocks; ++b) {
            const Block block = GetBlock(std::uint64_t{dir.first} + b);
            if (!block) {
                return false;
            }
            std::size_t pos = 0;
            while (pos + 16 <= BlockSize) {
                const std::uint8_t* p = block->data() + pos;
                const auto ino = Le<std::uint32_t>(p);
                const auto type = Le<std::uint32_t>(p + 4);
                const auto name_length = Le<std::uint32_t>(p + 8);
                const auto entry_size = Le<std::uint32_t>(p + 12);
                if (entry_size < 16 || entry_size > BlockSize - pos ||
                    name_length > entry_size - 16) {
                    break;
                }
                visit(std::string(reinterpret_cast<const char*>(p + 16), name_length), type, ino);
                pos += entry_size;
            }
        }
        return true;
    };

    const auto super = read_inode(super_root);
    std::optional<std::uint64_t> user_root;
    if (!super || !for_each(*super, [&](const std::string& name, std::uint32_t, std::uint32_t ino) {
            if (name == "uroot") {
                user_root = ino;
            }
        }) ||
        !user_root) {
        return false;
    }

    std::vector<std::pair<std::uint64_t, std::uint32_t>> pending{{*user_root, 0}};
    while (!pending.empty()) {
        const auto [ino, parent] = pending.back();
        pending.pop_back();
        const auto dir = read_inode(ino);
        if (!dir) {
            return false;
        }
        bool ok = for_each(*dir, [&, parent = parent](const std::string& name, std::uint32_t type,
                                                      std::uint32_t child) {
            constexpr std::uint32_t File = 2, Directory = 3;
            const auto inode = read_inode(child);
            if ((type != File && type != Directory) || !inode || nodes.size() > (1u << 20)) {
                return;
            }
            const auto index = AddNode(parent, Node{.name = name,
                                                    .is_directory = type == Directory,
                                                    .size = type == File ? inode->size : 0,
                                                    .first_block = inode->first});
            if (type == Directory) {
                pending.emplace_back(child, index);
            }
        });
        if (!ok) {
            return false;
        }
    }
    error.clear();
    return true;
}

std::uint32_t PkgArchive::AddNode(std::uint32_t parent, Node node) {
    const std::string key = Lower(node.name);
    if (const auto it = nodes[parent].children.find(key); it != nodes[parent].children.end()) {
        return it->second;
    }
    const auto index = static_cast<std::uint32_t>(nodes.size());
    nodes.push_back(std::move(node));
    nodes[parent].children.emplace(key, index);
    return index;
}

// param.sfo, icons, trophies and the like are package entries, shown under sce_sys.
void PkgArchive::AddEntryFiles() {
    std::vector<char> names;
    for (const Entry& e : entries) {
        if (e.id == 0x200 && e.size < (1u << 20)) {
            names.resize(e.size);
            if (!ReadRaw(e.offset, names.data(), names.size())) {
                names.clear();
            }
        }
    }
    for (std::size_t i = 0; i < entries.size(); ++i) {
        std::string_view path;
        const std::uint32_t at = entries[i].name_offset;
        if (at != 0 && at < names.size()) {
            path = {names.data() + at,
                    static_cast<std::size_t>(std::find(names.begin() + at, names.end(), '\0') -
                                             (names.begin() + at))};
        } else {
            const auto it = std::ranges::find(EntryNames, entries[i].id,
                                              &std::pair<std::uint32_t, std::string_view>::first);
            if (it != EntryNames.end()) {
                path = it->second;
            }
        }
        if (path.empty()) {
            continue;
        }
        std::uint32_t parent = AddNode(0, Node{.name = "sce_sys", .is_directory = true});
        for (auto slash = path.find('/'); slash != std::string_view::npos; slash = path.find('/')) {
            parent = AddNode(parent, Node{.name = std::string(path.substr(0, slash)),
                                          .is_directory = true});
            path.remove_prefix(slash + 1);
        }
        if (!path.empty()) {
            AddNode(parent, Node{.name = std::string(path),
                                 .size = entries[i].size,
                                 .entry = static_cast<int>(i)});
        }
    }
}

std::optional<std::vector<std::uint8_t>> PkgArchive::ReadEntry(const Entry& entry) {
    const bool encrypted = (entry.flags1 & 0x80000000u) != 0;
    const std::size_t stored = encrypted ? (std::size_t{entry.size} + 15) / 16 * 16 : entry.size;
    if (entry.size > (256u << 20)) {
        return std::nullopt;
    }
    std::vector<std::uint8_t> data(stored);
    if (!ReadRaw(entry.offset, data.data(), data.size())) {
        return std::nullopt;
    }
    if (encrypted) {
        std::array<std::uint8_t, 64> input;
        std::array<std::uint8_t, 32> iv_key;
        std::copy(entry.raw.begin(), entry.raw.end(), input.begin());
        std::copy(entry_key3.begin(), entry_key3.end(), input.begin() + 32);
        SHA256(input.data(), input.size(), iv_key.data());
        std::vector<std::uint8_t> plain(stored);
        if (!AesCbcDecrypt(iv_key, data.data(), plain.data(), plain.size())) {
            return std::nullopt;
        }
        data = std::move(plain);
    }
    data.resize(entry.size);
    return data;
}

std::uint32_t PkgArchive::Find(std::string_view path) const {
    std::uint32_t node = 0;
    while (!path.empty()) {
        const auto slash = path.find('/');
        const auto part = path.substr(0, slash);
        path.remove_prefix(slash == std::string_view::npos ? path.size() : slash + 1);
        if (part.empty() || part == ".") {
            continue;
        }
        const auto it = nodes[node].children.find(Lower(part));
        if (it == nodes[node].children.end()) {
            return InvalidNode;
        }
        node = it->second;
    }
    return node;
}

std::uint64_t PkgArchive::Read(std::uint32_t index, std::uint64_t offset, void* dst,
                               std::uint64_t size) {
    const Node& node = nodes[index];
    if (node.is_directory || offset >= node.size) {
        return 0;
    }
    size = std::min(size, node.size - offset);
    auto* out = static_cast<std::uint8_t*>(dst);
    std::scoped_lock lock{mutex};
    if (node.entry >= 0) {
        const auto data = ReadEntry(entries[node.entry]);
        if (!data) {
            return 0;
        }
        std::memcpy(out, data->data() + offset, size);
        return size;
    }
    std::uint64_t done = 0;
    while (done < size) {
        const std::uint64_t pos = offset + done;
        const Block block = GetBlock(node.first_block + pos / BlockSize);
        if (!block) {
            break;
        }
        const std::uint64_t in_block = pos % BlockSize;
        const std::uint64_t chunk = std::min(size - done, BlockSize - in_block);
        std::memcpy(out + done, block->data() + in_block, chunk);
        done += chunk;
    }
    return done;
}

std::optional<std::vector<std::uint8_t>> PkgArchive::ReadFile(std::string_view path) {
    const auto node = Find(path);
    if (node == InvalidNode || nodes[node].is_directory) {
        return std::nullopt;
    }
    std::vector<std::uint8_t> data(nodes[node].size);
    if (Read(node, 0, data.data(), data.size()) != data.size()) {
        return std::nullopt;
    }
    return data;
}

} // namespace Core::Pkg

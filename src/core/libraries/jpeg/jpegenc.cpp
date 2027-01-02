// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
// Modified by the P4SE project, 2027-01-02.

#include <algorithm>
#include <cstring>
#include <vector>
#include <magic_enum/magic_enum.hpp>

#include "common/alignment.h"
#include "common/assert.h"
#include "common/io_file.h"
#include "common/logging/log.h"
#include "common/stb.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/libs.h"
#include "core/photo_album.h"
#include "jpeg_error.h"
#include "jpegenc.h"

namespace Libraries::JpegEnc {

constexpr s32 ORBIS_JPEG_ENC_MINIMUM_MEMORY_SIZE = 0x800;
constexpr u32 ORBIS_JPEG_ENC_MAX_IMAGE_DIMENSION = 0xFFFF;
constexpr u32 ORBIS_JPEG_ENC_MAX_IMAGE_PITCH = 0xFFFFFFF;
constexpr u32 ORBIS_JPEG_ENC_MAX_IMAGE_SIZE = 0x7FFFFFFF;

static s32 ValidateJpegEncCreateParam(const OrbisJpegEncCreateParam* param) {
    if (!param) {
        return ORBIS_JPEG_ENC_ERROR_INVALID_ADDR;
    }
    if (param->size != sizeof(OrbisJpegEncCreateParam)) {
        return ORBIS_JPEG_ENC_ERROR_INVALID_SIZE;
    }
    if (param->attr != ORBIS_JPEG_ENC_ATTRIBUTE_NONE) {
        return ORBIS_JPEG_ENC_ERROR_INVALID_PARAM;
    }
    return ORBIS_OK;
}

static s32 ValidateJpegEncMemory(const void* memory, const u32 memory_size) {
    if (!memory) {
        return ORBIS_JPEG_ENC_ERROR_INVALID_ADDR;
    }
    if (memory_size < ORBIS_JPEG_ENC_MINIMUM_MEMORY_SIZE) {
        return ORBIS_JPEG_ENC_ERROR_INVALID_SIZE;
    }
    return ORBIS_OK;
}

static s32 ValidateJpegEncEncodeParam(const OrbisJpegEncEncodeParam* param) {

    // Validate addresses
    if (!param) {
        return ORBIS_JPEG_ENC_ERROR_INVALID_ADDR;
    }
    if (!param->image || (param->pixel_format != ORBIS_JPEG_ENC_PIXEL_FORMAT_Y8 &&
                          !Common::IsAligned(reinterpret_cast<VAddr>(param->image), 4))) {
        return ORBIS_JPEG_ENC_ERROR_INVALID_ADDR;
    }
    if (!param->jpeg) {
        return ORBIS_JPEG_ENC_ERROR_INVALID_ADDR;
    }

    // Validate sizes
    if (param->image_size == 0 || param->jpeg_size == 0) {
        return ORBIS_JPEG_ENC_ERROR_INVALID_SIZE;
    }

    // Validate parameters
    if (param->image_width > ORBIS_JPEG_ENC_MAX_IMAGE_DIMENSION ||
        param->image_height > ORBIS_JPEG_ENC_MAX_IMAGE_DIMENSION) {
        return ORBIS_JPEG_ENC_ERROR_INVALID_PARAM;
    }
    if (param->image_pitch == 0 || param->image_pitch > ORBIS_JPEG_ENC_MAX_IMAGE_PITCH ||
        (param->pixel_format != ORBIS_JPEG_ENC_PIXEL_FORMAT_Y8 &&
         !Common::IsAligned(param->image_pitch, 4))) {
        return ORBIS_JPEG_ENC_ERROR_INVALID_PARAM;
    }
    const auto calculated_size = param->image_height * param->image_pitch;
    if (calculated_size > ORBIS_JPEG_ENC_MAX_IMAGE_SIZE || calculated_size > param->image_size) {
        return ORBIS_JPEG_ENC_ERROR_INVALID_PARAM;
    }
    if (param->encode_mode != ORBIS_JPEG_ENC_ENCODE_MODE_NORMAL &&
        param->encode_mode != ORBIS_JPEG_ENC_ENCODE_MODE_MJPEG) {
        return ORBIS_JPEG_ENC_ERROR_INVALID_PARAM;
    }
    if (param->color_space != ORBIS_JPEG_ENC_COLOR_SPACE_YCC &&
        param->color_space != ORBIS_JPEG_ENC_COLOR_SPACE_GRAYSCALE) {
        return ORBIS_JPEG_ENC_ERROR_INVALID_PARAM;
    }
    if (param->sampling_type != ORBIS_JPEG_ENC_SAMPLING_TYPE_FULL &&
        param->sampling_type != ORBIS_JPEG_ENC_SAMPLING_TYPE_422 &&
        param->sampling_type != ORBIS_JPEG_ENC_SAMPLING_TYPE_420) {
        return ORBIS_JPEG_ENC_ERROR_INVALID_PARAM;
    }
    if (param->restart_interval > ORBIS_JPEG_ENC_MAX_IMAGE_DIMENSION) {
        return ORBIS_JPEG_ENC_ERROR_INVALID_PARAM;
    }
    switch (param->pixel_format) {
    case ORBIS_JPEG_ENC_PIXEL_FORMAT_R8G8B8A8:
    case ORBIS_JPEG_ENC_PIXEL_FORMAT_B8G8R8A8:
        if (param->image_pitch >> 2 < param->image_width ||
            param->color_space != ORBIS_JPEG_ENC_COLOR_SPACE_YCC ||
            param->sampling_type == ORBIS_JPEG_ENC_SAMPLING_TYPE_FULL) {
            return ORBIS_JPEG_ENC_ERROR_INVALID_PARAM;
        }
        break;
    case ORBIS_JPEG_ENC_PIXEL_FORMAT_Y8U8Y8V8:
        if (param->image_pitch >> 1 < Common::AlignUp(param->image_width, 2) ||
            param->color_space != ORBIS_JPEG_ENC_COLOR_SPACE_YCC ||
            param->sampling_type == ORBIS_JPEG_ENC_SAMPLING_TYPE_FULL) {
            return ORBIS_JPEG_ENC_ERROR_INVALID_PARAM;
        }
        break;
    case ORBIS_JPEG_ENC_PIXEL_FORMAT_Y8:
        if (param->image_pitch < param->image_width ||
            param->color_space != ORBIS_JPEG_ENC_COLOR_SPACE_GRAYSCALE ||
            param->sampling_type != ORBIS_JPEG_ENC_SAMPLING_TYPE_FULL) {
            return ORBIS_JPEG_ENC_ERROR_INVALID_PARAM;
        }
        break;
    default:
        return ORBIS_JPEG_ENC_ERROR_INVALID_PARAM;
    }

    return ORBIS_OK;
}

static s32 ValidateJpecEngHandle(OrbisJpegEncHandle handle) {
    if (!handle || !Common::IsAligned(reinterpret_cast<VAddr>(handle), 0x20) ||
        handle->handle != handle) {
        return ORBIS_JPEG_ENC_ERROR_INVALID_HANDLE;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceJpegEncCreate(const OrbisJpegEncCreateParam* param, void* memory,
                                  const u32 memory_size, OrbisJpegEncHandle* handle) {
    if (auto param_ret = ValidateJpegEncCreateParam(param); param_ret != ORBIS_OK) {
        LOG_ERROR(Lib_Jpeg, "Invalid create param");
        return param_ret;
    }
    if (auto memory_ret = ValidateJpegEncMemory(memory, memory_size); memory_ret != ORBIS_OK) {
        LOG_ERROR(Lib_Jpeg, "Invalid memory");
        return memory_ret;
    }
    if (!handle) {
        LOG_ERROR(Lib_Jpeg, "Invalid handle output");
        return ORBIS_JPEG_ENC_ERROR_INVALID_ADDR;
    }

    auto* handle_internal = reinterpret_cast<OrbisJpegEncHandleInternal*>(
        Common::AlignUp(reinterpret_cast<VAddr>(memory), 0x20));
    handle_internal->handle = handle_internal;
    handle_internal->handle_size = sizeof(OrbisJpegEncHandleInternal*);
    *handle = handle_internal;

    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceJpegEncDelete(OrbisJpegEncHandle handle) {
    if (auto handle_ret = ValidateJpecEngHandle(handle); handle_ret != ORBIS_OK) {
        LOG_ERROR(Lib_Jpeg, "Invalid handle");
        return handle_ret;
    }
    handle->handle = nullptr;
    return ORBIS_OK;
}

/// Unpacks the guest image to tightly packed RGB, or to one channel for grayscale.
static std::vector<u8> UnpackImage(const OrbisJpegEncEncodeParam& param, int& channels) {
    const u32 width = param.image_width;
    channels = param.pixel_format == ORBIS_JPEG_ENC_PIXEL_FORMAT_Y8 ? 1 : 3;
    std::vector<u8> out(size_t{width} * param.image_height * channels);
    u8* dst = out.data();
    const auto clamp = [](int v) { return static_cast<u8>(std::clamp(v, 0, 255)); };
    for (u32 y = 0; y < param.image_height; ++y) {
        const u8* row = static_cast<const u8*>(param.image) + size_t{y} * param.image_pitch;
        for (u32 x = 0; x < width; ++x, dst += channels) {
            switch (param.pixel_format) {
            case ORBIS_JPEG_ENC_PIXEL_FORMAT_R8G8B8A8:
                std::memcpy(dst, row + x * 4, 3);
                break;
            case ORBIS_JPEG_ENC_PIXEL_FORMAT_B8G8R8A8:
                dst[0] = row[x * 4 + 2];
                dst[1] = row[x * 4 + 1];
                dst[2] = row[x * 4];
                break;
            case ORBIS_JPEG_ENC_PIXEL_FORMAT_Y8U8Y8V8: {
                const u8* pair = row + (x / 2) * 4;
                const int luma = pair[(x % 2) * 2];
                const int u = pair[1] - 128;
                const int v = pair[3] - 128;
                dst[0] = clamp(luma + ((359 * v) >> 8));
                dst[1] = clamp(luma - ((88 * u + 183 * v) >> 8));
                dst[2] = clamp(luma + ((454 * u) >> 8));
                break;
            }
            default:
                dst[0] = row[x];
                break;
            }
        }
    }
    return out;
}

/// Encodes with the best quality that still fits into the game's buffer.
static std::vector<u8> EncodeJpeg(const OrbisJpegEncEncodeParam& param) {
    int channels = 3;
    const auto pixels = UnpackImage(param, channels);
    const auto append = [](void* context, void* data, int size) {
        auto& out = *static_cast<std::vector<u8>*>(context);
        const u8* bytes = static_cast<const u8*>(data);
        out.insert(out.end(), bytes, bytes + size);
    };
    std::vector<u8> jpeg;
    for (const int quality : {95, 90, 80, 65, 50, 30, 10}) {
        jpeg.clear();
        if (stbi_write_jpg_to_func(append, &jpeg, param.image_width, param.image_height, channels,
                                   pixels.data(), quality) &&
            jpeg.size() <= param.jpeg_size) {
            return jpeg;
        }
    }
    return {};
}

static void SaveToAlbum(const std::vector<u8>& jpeg) {
    // The game's own picture is small but free of menus; the frame is the full size screen.
    const auto path = Core::PhotoAlbum::NewPhotoPath("_small.jpg");
    Common::FS::IOFile file(path, Common::FS::FileAccessMode::Create);
    if (file.IsOpen() && file.WriteRaw<u8>(jpeg.data(), jpeg.size()) == jpeg.size()) {
        LOG_INFO(Lib_Jpeg, "Saved photo: {}", path.string());
    } else {
        LOG_ERROR(Lib_Jpeg, "Failed saving photo to {}", path.string());
    }
    Core::PhotoAlbum::RequestFramePhoto();
}

s32 PS4_SYSV_ABI sceJpegEncEncode(OrbisJpegEncHandle handle, const OrbisJpegEncEncodeParam* param,
                                  OrbisJpegEncOutputInfo* output_info) {
    if (auto handle_ret = ValidateJpecEngHandle(handle); handle_ret != ORBIS_OK) {
        LOG_ERROR(Lib_Jpeg, "Invalid handle");
        return handle_ret;
    }
    if (auto param_ret = ValidateJpegEncEncodeParam(param); param_ret != ORBIS_OK) {
        LOG_ERROR(Lib_Jpeg, "Invalid encode param");
        return param_ret;
    }

    if (!param->image || !param->jpeg) {
        return ORBIS_JPEG_ENC_ERROR_INVALID_ADDR;
    }

    LOG_INFO(Lib_Jpeg, "Encoding {}x{} {} into a buffer of {} bytes", param->image_width,
             param->image_height, magic_enum::enum_name(param->pixel_format), param->jpeg_size);

    const auto jpeg = EncodeJpeg(*param);
    if (jpeg.empty()) {
        LOG_ERROR(Lib_Jpeg, "JPEG does not fit into {} bytes", param->jpeg_size);
        return ORBIS_JPEG_ENC_ERROR_INVALID_SIZE;
    }
    std::memcpy(param->jpeg, jpeg.data(), jpeg.size());
    SaveToAlbum(jpeg);

    if (output_info) {
        output_info->size = static_cast<u32>(jpeg.size());
        output_info->height = param->image_height;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceJpegEncQueryMemorySize(const OrbisJpegEncCreateParam* param) {
    if (auto param_ret = ValidateJpegEncCreateParam(param); param_ret != ORBIS_OK) {
        LOG_ERROR(Lib_Jpeg, "Invalid create param");
        return param_ret;
    }
    return ORBIS_JPEG_ENC_MINIMUM_MEMORY_SIZE;
}

void RegisterLib(HleModuleDefinition& module) {
    auto& lib = module.AddLibrary("libSceJpegEnc", 1, "libSceJpegEnc");
    lib.Export<&sceJpegEncCreate>("K+rocojkr-I");
    lib.Export<&sceJpegEncDelete>("j1LyMdaM+C0");
    lib.Export<&sceJpegEncEncode>("QbrU0cUghEM");
    lib.Export<&sceJpegEncQueryMemorySize>("o6ZgXfFdWXQ");
}

} // namespace Libraries::JpegEnc

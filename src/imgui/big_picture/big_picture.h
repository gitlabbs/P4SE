// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
// Modified by the P4SE project, 2027-01-01.

#pragma once

#include <filesystem>
#include <vector>
#include <SDL3/SDL.h>
#include <imgui.h>

#include "common/types.h"

namespace BigPictureMode {

struct IconInfo {
    ImTextureID textureId;
    std::filesystem::path ebootPath;
    std::string title;
    std::string serial;
    bool focusState;
    bool isPkg{false};
    std::string version;
    std::string updateVersion; ///< Empty if no update package was found.
    size_t addonCount{0};
};

void Launch(char* executableName, bool sameProcess);
void GetGameIconInfo(std::vector<IconInfo>& icons);
SDL_Texture* LoadSdlTextureData(std::vector<u8> data);
SDL_Texture* LoadSdlTextureDataFromFile(std::filesystem::path filePath);

} // namespace BigPictureMode

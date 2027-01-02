// SPDX-FileCopyrightText: Copyright 2027 P4SE project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <filesystem>
#include <string_view>
#include "common/types.h"

// Pictures taken in the game's photo mode, kept in Documents\doax3\image.
namespace Core::PhotoAlbum {

/// New file name in the album, creating the folder on first use.
std::filesystem::path NewPhotoPath(std::string_view suffix);

/// Asks the presenter to save the next game frame in full resolution.
void RequestFramePhoto();

/// Number of full resolution photos asked for since the last call.
u32 ConsumeFramePhotoRequests();

} // namespace Core::PhotoAlbum

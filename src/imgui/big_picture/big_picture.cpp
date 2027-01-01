//  SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
//  SPDX-License-Identifier: GPL-2.0-or-later
// Modified by the P4SE project, 2027-01-01.

#include <algorithm>
#include <bit>
#include <fstream>
#include <mutex>
#include <stb_image.h>

#include "common/log_archive.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "core/devtools/layer.h"
#include "core/emulator_settings.h"
#include "core/file_format/psf.h"
#include "core/file_sys/backends/pkg_fs.h"
#include "core/file_sys/fs.h"
#include "core/file_sys/ifile.h"
#include "emulator.h"
#include "imgui/big_picture/big_picture.h"
#include "imgui/big_picture/imgui_impl_sdl3_big_picture.h"
#include "imgui/big_picture/imgui_impl_sdlrenderer3.h"
#include "imgui/big_picture/settings_dialog_imgui.h"
#include "imgui/imgui_std.h"
#include "imgui/renderer/font_stack.h"
#include "sdl_window.h"

namespace BigPictureMode {

constexpr float gameImageSize = 200.f;

bool done = false;
bool showSettings = false;

std::filesystem::path runEbootPath = "";
std::vector<IconInfo> gameIcons = {};
std::vector<std::string> scanErrors;
int selectedGame = 0;

float uiScale = 1.0f;
SDL_Renderer* renderer;

namespace {

std::filesystem::path UpdateChecker(const std::string sceItem, std::filesystem::path game_folder) {
    std::filesystem::path updatedPath = "";
    std::filesystem::path basePath = game_folder.parent_path();
    std::string fileName;
    std::string item = "sce_sys/" + sceItem;

    if (Core::FileSys::IsArchiveFile(game_folder)) {
        fileName = Core::FileSys::StripArchiveExtension(game_folder).filename().string();
    } else {
        fileName = game_folder.filename().string();
    }

    if (std::filesystem::exists(basePath / (fileName + "-UPDATE") / item)) {
        updatedPath = basePath / (fileName + "-UPDATE") / item;
    } else if (Core::FileSys::ResolveGameFilePath(basePath / (fileName + "-UPDATE.zar"), item)
                   .has_value()) {
        updatedPath =
            Core::FileSys::ResolveGameFilePath(basePath / (fileName + "-UPDATE.zar"), item).value();
    } else if (std::filesystem::exists(basePath / (fileName + "-patch") / item)) {
        updatedPath = basePath / (fileName + "-patch") / item;
    } else if (Core::FileSys::ResolveGameFilePath(basePath / (fileName + "-patch.zar"), item)
                   .has_value()) {
        updatedPath =
            Core::FileSys::ResolveGameFilePath(basePath / (fileName + "-patch.zar"), item).value();
    } else if (Core::FileSys::ResolveGameFilePath(game_folder, item).has_value()) {
        updatedPath = Core::FileSys::ResolveGameFilePath(game_folder, item).value();
    }

    return updatedPath;
}

// Folder picked in the system dialog, applied on the next frame.
std::mutex pickedMutex;
std::string pickedFolder;

void SDLCALL OnFolderPicked(void*, const char* const* list, int) {
    if (list && list[0]) {
        std::scoped_lock lock{pickedMutex};
        pickedFolder = list[0];
    }
}

const ImVec4 Accent{0.00f, 0.38f, 0.90f, 1.00f};
const ImVec4 Muted{0.29f, 0.36f, 0.50f, 1.00f};
const ImU32 NeonColor = IM_COL32(0, 200, 255, 255);

// The P4SE mark: an open package with a start button inside.
void DrawLogo(float size) {
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const float k = size / 120.0f;
    const auto at = [&](float x, float y) { return ImVec2(origin.x + x * k, origin.y + y * k); };
    const ImVec2 outline[] = {at(82, 21), at(60, 8),    at(15, 34), at(15, 86),
                              at(60, 112), at(105, 86), at(105, 50)};
    draw->AddPolyline(outline, 7, IM_COL32(0, 200, 255, 60), 0, 18.0f * k);
    draw->AddPolyline(outline, 7, IM_COL32(0, 144, 255, 255), 0, 9.0f * k);
    draw->AddTriangleFilled(at(47, 40), at(82, 60), at(47, 80), NeonColor);
    ImGui::Dummy(ImVec2(size, size));
}

// Soft glow around the last item.
void DrawGlow(float rounding) {
    ImDrawList* draw = ImGui::GetWindowDrawList();
    for (int i = 4; i >= 1; --i) {
        const float grow = i * 2.0f * uiScale;
        const ImVec2 min = ImGui::GetItemRectMin();
        const ImVec2 max = ImGui::GetItemRectMax();
        draw->AddRect(ImVec2(min.x - grow, min.y - grow), ImVec2(max.x + grow, max.y + grow),
                      IM_COL32(0, 200, 255, 90 / i), rounding + grow, 0, 2.0f * uiScale);
    }
}

void SetGameIcons(std::vector<IconInfo>& gameIcons) {
    const float card = gameImageSize * uiScale;
    const float gap = 20.0f * uiScale;
    const float frame = ImGui::GetStyle().FramePadding.x * 2.0f;
    const float maxAvailableWidth = ImGui::GetContentRegionAvail().x;
    float rowWidth = 0.0f;

    for (int i = 0; i < gameIcons.size(); i++) {
        ImGui::PushID(i);
        ImGui::BeginGroup();
        const ImTextureID id = gameIcons[i].textureId;
        const bool pressed = id != nullptr
                                 ? ImGui::ImageButton("cover", id, ImVec2(card, card))
                                 : ImGui::Button("Нет обложки", ImVec2(card + frame, card + frame));
        if (i == selectedGame) {
            DrawGlow(5.0f * uiScale);
        }
        if (pressed) {
            selectedGame = i;
        }
        if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
            runEbootPath = gameIcons[i].ebootPath;
            done = true;
        }
        if (ImGui::IsItemFocused() && !gameIcons[i].focusState) {
            selectedGame = i;
            ImGui::SetScrollHereY(0.5f);
        }
        if (ImGui::IsWindowFocused()) {
            gameIcons[i].focusState = ImGui::IsItemFocused();
        }

        ImGui::PushTextWrapPos(ImGui::GetCursorPos().x + card);
        ImGui::TextWrapped("%s", gameIcons[i].title.c_str());
        ImGui::TextColored(Muted, "%s", gameIcons[i].serial.c_str());
        ImGui::PopTextWrapPos();
        ImGui::EndGroup();
        ImGui::PopID();

        rowWidth += card + frame + gap;
        if (i + 1 < gameIcons.size() && rowWidth + card + frame < maxAvailableWidth) {
            ImGui::SameLine(0.0f, gap);
        } else {
            ImGui::Dummy(ImVec2(0.0f, gap));
            rowWidth = 0.0f;
        }
    }
}

void DrawGamePanel() {
    if (gameIcons.empty()) {
        ImGui::TextWrapped("Добавьте папку, в которой лежат PKG игры, обновления и DLC.");
        return;
    }
    selectedGame = std::clamp(selectedGame, 0, static_cast<int>(gameIcons.size()) - 1);
    const IconInfo& game = gameIcons[selectedGame];
    ImGui::TextWrapped("%s", game.title.c_str());
    ImGui::Separator();
    ImGui::TextColored(Muted, "Игра");
    ImGui::TextWrapped("%s %s", game.isPkg ? "PKG" : "Папка", game.version.c_str());
    if (game.isPkg) {
        ImGui::TextColored(Muted, "Обновление");
        ImGui::TextWrapped("%s", game.updateVersion.empty() ? "не найдено"
                                                            : game.updateVersion.c_str());
        ImGui::TextColored(Muted, "DLC");
        ImGui::Text("%zu", game.addonCount);
    }
    ImGui::Dummy(ImVec2(0.0f, 10.0f * uiScale));
    ImGui::PushStyleColor(ImGuiCol_Button, Accent);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.00f, 0.56f, 1.00f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
    if (ImGui::Button("ЗАПУСТИТЬ", ImVec2(-1, 60.0f * uiScale))) {
        runEbootPath = game.ebootPath;
        done = true;
    }
    DrawGlow(5.0f * uiScale);
    ImGui::PopStyleColor(3);
}

} // namespace

SDL_Texture* LoadSdlTextureData(std::vector<u8> data) {
    int image_width = 0;
    int image_height = 0;
    int channels = 4;
    unsigned char* image_data = stbi_load_from_memory(
        (const unsigned char*)data.data(), (int)data.size(), &image_width, &image_height, NULL, 4);
    if (image_data == nullptr) {
        LOG_ERROR(ImGui, "Failed to load image: {}", stbi_failure_reason());
    }

    SDL_Surface* surface = SDL_CreateSurfaceFrom(image_width, image_height, SDL_PIXELFORMAT_RGBA32,
                                                 (void*)image_data, channels * image_width);
    if (surface == nullptr) {
        LOG_ERROR(ImGui, "Unable to create SDL surface: {}", SDL_GetError());
    }

    SDL_Texture* texture = SDL_CreateTextureFromSurface(renderer, surface);
    if (texture == nullptr) {
        LOG_ERROR(ImGui, "Unable to create SDL texture: {}", SDL_GetError());
    }

    SDL_DestroySurface(surface);
    stbi_image_free(image_data);

    return texture;
}

SDL_Texture* LoadSdlTextureDataFromFile(std::filesystem::path filePath) {
    std::ifstream file(filePath, std::ios::binary);
    std::vector<u8> data =
        std::vector<u8>(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    return LoadSdlTextureData(data);
}

static void AddPkg(std::vector<IconInfo>& icons, const std::filesystem::path& path) {
    const auto info = Core::FileSys::ReadPkgInfo(path);
    if (!info) {
        scanErrors.push_back(Common::FS::PathToUTF8String(path.filename()));
        return;
    }
    if (!info->category.starts_with("gd")) {
        return; // Updates and add-ons are listed with their game.
    }
    const auto related = Core::FileSys::FindRelatedPkgs(path);

    IconInfo icon{};
    icon.ebootPath = path;
    icon.title = info->title;
    icon.serial = info->title_id;
    icon.isPkg = true;
    icon.version = info->app_ver;
    icon.addonCount = related.addons.size();
    if (related.patch) {
        icon.updateVersion = related.patch->app_ver;
    }

    std::optional<std::vector<u8>> cover;
    if (related.patch) {
        cover = Core::Pkg::PkgArchive::ReadPlainEntry(related.patch->path,
                                                      Core::Pkg::PkgArchive::Icon0Id);
    }
    if (!cover) {
        cover = Core::Pkg::PkgArchive::ReadPlainEntry(path, Core::Pkg::PkgArchive::Icon0Id);
    }
    if (!cover) {
        cover = Core::FileSys::PkgBackend(path).ReadFile("sce_sys/icon0.png");
    }
    if (cover) {
        icon.textureId = ImTextureID(LoadSdlTextureData(*cover));
    }
    icons.push_back(icon);
}

void scanFolder(std::vector<IconInfo>& icons, std::filesystem::path folderPath, int depth) {
    if (depth > EmulatorSettings.GetBigPictureFolderDepth()) {
        return;
    }

    std::error_code ec;
    std::filesystem::directory_iterator it(folderPath, std::filesystem::directory_options::none,
                                           ec);
    std::filesystem::directory_iterator end;

    if (ec) {
        LOG_ERROR(ImGui, "Cannot open folder: {} due to filesystem error: {}", folderPath.string(),
                  ec.message());
        return;
    }

    while (it != end) {
        // For access errors getting it.path may not be safe, so log parent folder
        if (ec) {
            LOG_ERROR(ImGui, "Cannot access item inside folder {} due to error: {}",
                      folderPath.string(), ec.message());
            ec.clear();
            it.increment(ec);
            continue;
        }

        const auto& entry = *it;
        bool isEntryDir = std::filesystem::is_directory(entry, ec);

        if (ec) {
            LOG_ERROR(ImGui, "Skipping file/subfolder {} due to filesystem error: {}",
                      entry.path().string(), ec.message());
            ec.clear();
            it.increment(ec);
            continue;
        }

        if (isEntryDir && !std::filesystem::exists(entry.path() / "sce_sys" / "param.sfo", ec)) {
            scanFolder(icons, entry.path(), depth + 1);
        }

        auto extension = entry.path().extension().string();
        std::ranges::transform(extension, extension.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        if (!isEntryDir && extension == ".pkg") {
            AddPkg(icons, entry.path());
            it.increment(ec);
            continue;
        }

        std::string pathstring = entry.path().filename().string();
        if (pathstring.ends_with("-UPDATE") || pathstring.ends_with("-patch") ||
            (!isEntryDir && !Core::FileSys::IsArchiveFile(entry))) {
            it.increment(ec);
            continue;
        }

        if (Core::FileSys::IsArchiveFile(entry)) {
            size_t start = pathstring.length() - 3;
            for (size_t i = start; i < pathstring.length(); ++i) {
                pathstring[i] =
                    static_cast<char>(std::tolower(static_cast<unsigned char>(pathstring[i])));
            }

            if (pathstring.ends_with("-UPDATE.zar") || pathstring.ends_with("-patch.zar")) {
                it.increment(ec);
                continue;
            }
        }

        IconInfo icon{};
        PSF psf;
        const std::string sfoFileName = "param.sfo";
        std::filesystem::path sfoPath = UpdateChecker(sfoFileName, entry.path());

        if (std::filesystem::exists(sfoPath, ec) && psf.Open(sfoPath)) {
            if (const auto title = psf.GetString("TITLE"); title.has_value()) {
                icon.title = *title;
            }

            if (const auto title_id = psf.GetString("TITLE_ID"); title_id.has_value()) {
                icon.serial = *title_id;
            }
        } else {
            it.increment(ec);
            continue;
        }

        if (Core::FileSys::IsArchiveFile(entry.path())) {
            icon.ebootPath = entry.path();
        } else {
            const auto category = psf.GetString("CATEGORY");
            if (category.has_value() && (*category == "gdk" || *category == "gpk")) {
                for (const std::string_view suffix : {"-UPDATE", "-patch"}) {
                    const auto overlay = Core::FileSys::OverlayPath(entry.path(), suffix);
                    if (const auto overlay_root = Core::FileSys::ResolveGameRoot(overlay)) {
                        if (auto backend = Core::FileSys::OpenGameBackend(*overlay_root);
                            backend && backend->Exists("eboot2.bin")) {
                            icon.ebootPath = *overlay_root / "eboot2.bin";
                            break;
                        }
                    }
                }
                if (icon.ebootPath.empty() &&
                    std::filesystem::is_regular_file(entry.path() / "eboot2.bin", ec)) {
                    icon.ebootPath = entry.path() / "eboot2.bin";
                }
            } else if (std::filesystem::is_regular_file(entry.path() / "eboot.bin", ec)) {
                icon.ebootPath = entry.path() / "eboot.bin";
            }
            if (icon.ebootPath.empty()) {
                it.increment(ec);
                continue;
            }
        }

        const std::string iconFileName = "icon0.png";
        std::filesystem::path iconPath = UpdateChecker(iconFileName, entry.path());

        SDL_Texture* texture = LoadSdlTextureDataFromFile(iconPath);
        icon.textureId = ImTextureID(texture);

        icon.focusState = false;
        icons.push_back(icon);
        it.increment(ec);
    }
}

void GetGameIconInfo(std::vector<IconInfo>& icons) {
    icons.clear();
    scanErrors.clear();

    for (const auto& installLoc : EmulatorSettings.GetAllGameInstallDirs()) {
        if (installLoc.enabled && std::filesystem::exists(installLoc.path)) {
            scanFolder(icons, installLoc.path, 0);
        }
    }

    std::sort(icons.begin(), icons.end(), [](const IconInfo& a, const IconInfo& b) {
        return a.title < b.title; // Alphabetical order
    });
}

void Launch(char* executableName, bool sameProcess) {
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        LOG_ERROR(ImGui, "SDL_INIT_VIDEO Error: {}", SDL_GetError());
        SDL_Quit();
        return;
    }

    if (!SDL_Init(SDL_INIT_GAMEPAD)) {
        LOG_ERROR(ImGui, "SDL_INIT_GAMEPAD Error: {}", SDL_GetError());
    }

    SDL_Window* window =
        SDL_CreateWindow("P4SE", 1280, 720,
                         EmulatorSettings.IsFullScreen() ? SDL_WINDOW_FULLSCREEN : 0);
    if (window == nullptr) {
        LOG_ERROR(ImGui, "SDL Window Creation Error: {}", SDL_GetError());
        SDL_Quit();
        return;
    }

    Frontend::SetDefaultWindowIcon(window);
    renderer = SDL_CreateRenderer(window, nullptr);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::StyleColorsLight();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.ConfigNavCursorVisibleAlways = true;

    ImFontConfig cfgBase;
    cfgBase.OversampleH = 2;
    cfgBase.OversampleV = 1;

    io.FontDefault = ImGui::FontStack::AddPrimaryUiFont(
        io.Fonts, 64.0f, EmulatorSettings.GetConsoleLanguage(), cfgBase, true);
    io.FontGlobalScale = 0.5f;
    // size the big picture font atlas cap from the renderer limit
    const auto max_dim = SDL_GetNumberProperty(SDL_GetRendererProperties(renderer),
                                               SDL_PROP_RENDERER_MAX_TEXTURE_SIZE_NUMBER, 8192);
    const int atlas_max = static_cast<int>(std::bit_floor(std::max<u64>(max_dim, 512)));
    io.Fonts->TexMaxWidth = atlas_max;
    io.Fonts->TexMaxHeight = atlas_max;

    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);

    ImGuiEmuSettings::SettingsWindow settingsWindow(false);

    float sliderScale = 1.0f;
    auto applySettings = [&] {
        uiScale = EmulatorSettings.GetBigPictureScale() / 1000.f;
        sliderScale = uiScale;
        GetGameIconInfo(gameIcons);
        SDL_SetWindowFullscreen(window,
                                EmulatorSettings.IsFullScreen() ? SDL_WINDOW_FULLSCREEN : 0);
    };
    applySettings();

    while (!done) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            ImGui_ImplSDL3_ProcessEvent(&event);
            if (event.type == SDL_EVENT_QUIT) {
                done = true;
            }
        }

        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();

        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(1.00f, 1.00f, 1.00f, 1.00f));
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.96f, 0.99f, 1.00f, 1.00f));
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.04f, 0.11f, 0.20f, 1.00f));
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.92f, 0.97f, 1.00f, 1.00f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.60f, 0.90f, 1.00f, 1.00f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.00f, 0.78f, 1.00f, 1.00f));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.00f, 0.78f, 1.00f, 0.80f));
        ImGui::PushStyleColor(ImGuiCol_Header, ImVec4(0.70f, 0.90f, 1.00f, 1.00f));
        ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImVec4(0.55f, 0.85f, 1.00f, 1.00f));
        ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0.00f, 0.56f, 1.00f, 1.00f));
        ImGui::PushStyleColor(ImGuiCol_SliderGrab, ImVec4(0.00f, 0.56f, 1.00f, 1.00f));
        ImGui::PushStyleColor(ImGuiCol_SliderGrabActive, ImVec4(0.00f, 0.38f, 0.90f, 1.00f));

        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 5.0f * uiScale);
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(10.0f * uiScale, 10.0f * uiScale));
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f * uiScale, 10.0f * uiScale));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 2.5f * uiScale);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(20.0f * uiScale, 20.0f * uiScale));
        ImGui::PushStyleVar(ImGuiStyleVar_GrabMinSize, 20.0f * uiScale);

        ImGuiViewport* viewport = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(viewport->WorkPos);
        ImGui::SetNextWindowSize(viewport->WorkSize);

        ImGuiWindowFlags window_flags =
            ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoScrollWithMouse;

        ImGui::Begin("Game Window", &done, window_flags);
        ImGui::SetWindowFontScale(uiScale);

        ImGuiChildFlags child_flags = ImGuiChildFlags_Borders | ImGuiChildFlags_NavFlattened;

        ImGuiWindowFlags child_window_flags =
            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse;

        if (ImGui::IsWindowAppearing()) {
            ImGui::SetNextWindowFocus();
        }

        {
            std::string folder;
            {
                std::scoped_lock lock{pickedMutex};
                folder.swap(pickedFolder);
            }
            if (!folder.empty()) {
                EmulatorSettings.AddGameInstallDir(
                    std::filesystem::path{std::u8string{folder.begin(), folder.end()}});
                EmulatorSettings.Save();
                GetGameIconInfo(gameIcons);
            }
        }

        const float sideWidth = 230.0f * uiScale;
        const float panelWidth = 300.0f * uiScale;
        bool openLog = false;
        bool openExit = false;

        // Left: logo and menu.
        ImGui::BeginChild("Menu", ImVec2(sideWidth, 0), child_flags, child_window_flags);
        DrawLogo(56.0f * uiScale);
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("P4SE");
        ImGui::Dummy(ImVec2(0.0f, 10.f * uiScale));
        ImGui::Button("Библиотека", ImVec2(-1, 0));
        DrawGlow(5.0f * uiScale);
        if (ImGui::Button("Настройки", ImVec2(-1, 0))) {
            EmulatorSettings.SetBigPictureScale(static_cast<int>(uiScale * 1000));
            EmulatorSettings.Save();
            settingsWindow.Prepare();
            showSettings = true;
        }
        openLog = ImGui::Button("Сохранить лог", ImVec2(-1, 0));
        openExit = ImGui::Button("Выход", ImVec2(-1, 0));
        ImGui::Dummy(ImVec2(0.0f, 20.f * uiScale));
        ImGui::TextColored(Muted, "Масштаб");
        ImGui::SetNextItemWidth(-1);
        if (ImGui::IsWindowAppearing()) {
            sliderScale = uiScale;
        }
        ImGui::SliderFloat("##scale", &sliderScale, 0.25f, 3.0f);
        // Only update when user is not interacting with slider
        if (ImGui::IsItemDeactivatedAfterEdit()) {
            uiScale = sliderScale;
        }
        ImGui::EndChild();
        ImGui::SameLine();

        // Middle: the games.
        ImGui::BeginChild("ContentRegion", ImVec2(-panelWidth, 0), child_flags,
                          child_window_flags);
        ImGui::TextUnformatted("Библиотека");
        if (ImGui::Button("Добавить папку с PKG")) {
            SDL_ShowOpenFolderDialog(OnFolderPicked, nullptr, window, nullptr, false);
        }
        ImGui::SameLine();
        if (ImGui::Button("Обновить")) {
            GetGameIconInfo(gameIcons);
        }
        ImGui::Dummy(ImVec2(0.0f, 10.f * uiScale));
        if (ImGui::IsWindowAppearing()) {
            ImGui::SetKeyboardFocusHere();
        }
        SetGameIcons(gameIcons);
        for (const auto& name : scanErrors) {
            ImGui::TextWrapped("Не удалось открыть: %s (причина в логе)", name.c_str());
        }
        ImGui::EndChild();
        ImGui::SameLine();

        // Right: the selected game.
        ImGui::BeginChild("GamePanel", ImVec2(0, 0), child_flags, child_window_flags);
        DrawGamePanel();
        ImGui::EndChild();

        static std::string logMessage;
        if (openLog) {
            const auto archive = Common::SaveLogArchive();
            logMessage = archive ? "Лог сохранён:\n" + Common::FS::PathToUTF8String(*archive)
                                 : std::string{"Не удалось сохранить лог."};
            ImGui::OpenPopup("P4SE##log");
        }
        if (ImGui::BeginPopupModal("P4SE##log", NULL, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::TextUnformatted(logMessage.c_str());
            if (ImGui::Button("OK", ImVec2(120 * uiScale, 0))) {
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }

        if (openExit) {
            ImGui::OpenPopup("Confirm Exit");
        }

        ImVec2 center = ImGui::GetMainViewport()->GetCenter();
        ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        if (ImGui::BeginPopupModal("Confirm Exit", NULL, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::Text("Выйти из P4SE?");
            ImGui::Separator();

            if (ImGui::Button("OK", ImVec2(120 * uiScale, 0))) {
                ImGui::CloseCurrentPopup();
                done = true;
            }
            ImGui::SameLine();

            if (ImGui::Button("Отмена", ImVec2(120 * uiScale, 0))) {
                ImGui::CloseCurrentPopup();
            }

            if (ImGui::IsWindowAppearing()) {
                ImGui::SetItemDefaultFocus();
            }

            ImGui::EndPopup();
        }

        if (showSettings) {
            settingsWindow.DrawSettings(&showSettings, applySettings);
        }

        ImGui::PopStyleVar(8);
        ImGui::PopStyleColor(12);
        ImGui::End();
        ImGui::Render();
        SDL_SetRenderDrawColor(renderer, 255, 255, 255, 255);
        SDL_RenderClear(renderer);
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
        SDL_RenderPresent(renderer);
    }

    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    SDL_DestroyRenderer(renderer);
    renderer = nullptr;
    SDL_DestroyWindow(window);
    SDL_Quit();

    EmulatorSettings.SetBigPictureScale(static_cast<int>(uiScale * 1000));
    EmulatorSettings.Save();

    if (runEbootPath != "") {
        auto* emulator = Common::Singleton<Core::Emulator>::Instance();
        emulator->executableName = executableName;
        if (sameProcess) {
            emulator->Run(runEbootPath);
        } else {
            emulator->Relaunch(
                {"--log-append", "--game", Common::FS::PathToUTF8String(runEbootPath)});
        }
    }
}

} // namespace BigPictureMode

// SPDX-FileCopyrightText: Copyright 2027 P4SE project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <span>
#include <SDL3/SDL_gamepad.h>
#include <imgui.h>

#include "core/frame_stats.h"
#include "imgui/game_overlay.h"
#include "input/pad_layout.h"

namespace Overlay {

namespace {

constexpr ImU32 White = IM_COL32(255, 255, 255, 255);
constexpr ImU32 Dim = IM_COL32(190, 205, 220, 255);
constexpr ImU32 Neon = IM_COL32(60, 200, 255, 255);
constexpr ImU32 Yellow = IM_COL32(255, 210, 60, 255);
constexpr ImU32 Red = IM_COL32(255, 90, 80, 255);
constexpr ImU32 Backdrop = IM_COL32(0, 12, 24, 170);

/// PS4 symbol drawn next to a button, or none.
enum class Symbol { None, Cross, Circle, Square, Triangle };

struct Hint {
    const char* button; ///< What is written on the button the player presses
    Symbol symbol;      ///< The PS4 button it stands for
    const char* action;
};

// Face buttons of the Flydigi Direwolf 3. The game confirms with circle.
constexpr Hint ByLetterHints[] = {
    {"B", Symbol::Circle, "ОК"},
    {"X", Symbol::Cross, "назад"},
    {"A", Symbol::Square, ""},
    {"Y", Symbol::Triangle, ""},
    {"LB RB", Symbol::None, "L1 R1"},
    {"LT RT", Symbol::None, "L2 R2"},
    {"START", Symbol::None, "Options"},
    {"SELECT", Symbol::None, "тачпад"},
    {"Ctrl+F1", Symbol::None, "A/X"},
    {"F1", Symbol::None, "скрыть"},
};

constexpr Hint ByPositionHints[] = {
    {"B", Symbol::Circle, "ОК"},
    {"A", Symbol::Cross, "назад"},
    {"X", Symbol::Square, ""},
    {"Y", Symbol::Triangle, ""},
    {"LB RB", Symbol::None, "L1 R1"},
    {"LT RT", Symbol::None, "L2 R2"},
    {"START", Symbol::None, "Options"},
    {"SELECT", Symbol::None, "тачпад"},
    {"Ctrl+F1", Symbol::None, "A/X"},
    {"F1", Symbol::None, "скрыть"},
};

constexpr Hint KeyboardHints[] = {
    {"B", Symbol::Circle, "ОК"},
    {"N", Symbol::Cross, "назад"},
    {"V", Symbol::Square, ""},
    {"C", Symbol::Triangle, ""},
    {"Enter", Symbol::None, "Options"},
    {"Пробел", Symbol::None, "тачпад"},
    {"WASD / IJKL", Symbol::None, "стики"},
    {"Стрелки", Symbol::None, "крестовина"},
    {"F1", Symbol::None, "скрыть"},
};

void DrawSymbol(ImDrawList& list, Symbol symbol, ImVec2 center, float radius) {
    const float thickness = std::max(radius * 0.22f, 1.5f);
    const float r = radius;
    switch (symbol) {
    case Symbol::Cross: {
        const ImU32 color = IM_COL32(140, 170, 255, 255);
        const float d = r * 0.75f;
        list.AddLine({center.x - d, center.y - d}, {center.x + d, center.y + d}, color, thickness);
        list.AddLine({center.x - d, center.y + d}, {center.x + d, center.y - d}, color, thickness);
        break;
    }
    case Symbol::Circle:
        list.AddCircle(center, r * 0.85f, IM_COL32(255, 110, 110, 255), 0, thickness);
        break;
    case Symbol::Square: {
        const float d = r * 0.72f;
        list.AddRect({center.x - d, center.y - d}, {center.x + d, center.y + d},
                     IM_COL32(255, 140, 220, 255), 0.0f, 0, thickness);
        break;
    }
    case Symbol::Triangle:
        list.AddTriangle({center.x, center.y - r * 0.9f}, {center.x - r * 0.85f, center.y + r * 0.6f},
                         {center.x + r * 0.85f, center.y + r * 0.6f}, IM_COL32(90, 230, 170, 255),
                         thickness);
        break;
    case Symbol::None:
        break;
    }
}

/// Draws the hints from `x` on and returns the width they take. With `list` null, only measures.
float LayOut(std::span<const Hint> hints, ImDrawList* list, float x, float y, float size) {
    ImFont* font = ImGui::GetFont();
    const auto width = [&](const char* text) {
        return font->CalcTextSizeA(size, FLT_MAX, 0.0f, text).x;
    };
    const float start = x;
    const float pad = size * 0.3f;
    for (const auto& hint : hints) {
        const float key_width = width(hint.button) + pad * 2;
        if (list) {
            list->AddRect({x, y}, {x + key_width, y + size}, Neon, size * 0.3f);
            list->AddText(font, size, {x + pad, y}, White, hint.button);
        }
        x += key_width + pad;
        if (hint.symbol != Symbol::None) {
            if (list) {
                DrawSymbol(*list, hint.symbol, {x + size * 0.45f, y + size * 0.5f}, size * 0.45f);
            }
            x += size * 0.9f + pad;
        }
        if (hint.action[0] != '\0') {
            if (list) {
                list->AddText(font, size, {x, y}, Dim, hint.action);
            }
            x += width(hint.action);
        }
        x += size * 0.9f;
    }
    return x - start - size * 0.9f;
}

} // namespace

void DrawFrameStats() {
    const auto stats = Core::FrameStats::Instance().Read();
    ImDrawList& list = *ImGui::GetForegroundDrawList();
    ImFont* font = ImGui::GetFont();
    const float size = ImGui::GetFontSize();

    const ImU32 rate_color = stats.fps < 20 ? Red : stats.fps < 28 ? Yellow : White;
    char lines[3][96];
    snprintf(lines[0], sizeof(lines[0]), "FPS %.0f   кадр %.1f мс", stats.fps, stats.frame_ms);
    snprintf(lines[1], sizeof(lines[1]), "1%% худших: %.0f FPS   макс: %.0f мс", stats.low_fps,
             stats.worst_ms);
    snprintf(lines[2], sizeof(lines[2]), "Просадки за минуту: %u (последняя %.0f мс)",
             stats.stutters, stats.last_stutter_ms);

    float width = 0.0f;
    for (const auto& line : lines) {
        width = std::max(width, font->CalcTextSizeA(size, FLT_MAX, 0.0f, line).x);
    }
    const ImVec2 origin{8.0f, 8.0f};
    const float graph_height = size * 2.0f;
    list.AddRectFilled(origin, {origin.x + width + 16.0f, origin.y + size * 3 + graph_height + 16},
                       Backdrop, 6.0f);
    const float x = origin.x + 8.0f;
    float y = origin.y + 6.0f;
    list.AddText(font, size, {x, y}, rate_color, lines[0]);
    list.AddText(font, size, {x, y += size}, Dim, lines[1]);
    list.AddText(font, size, {x, y += size}, stats.stutters ? Yellow : Dim, lines[2]);

    // One bar per frame, full height at 100 ms.
    const float bottom = y + size + graph_height;
    const float step = width / 180.0f;
    for (size_t i = 0; i < stats.history.size(); ++i) {
        const float ms = stats.history[i];
        const float height = std::clamp(ms / 100.0f, 0.02f, 1.0f) * graph_height;
        const float left = x + static_cast<float>(i) * step;
        list.AddRectFilled({left, bottom - height}, {left + std::max(step, 1.0f), bottom},
                           ms > 50.0f ? Red : ms > 35.0f ? Yellow : Neon);
    }
}

void DrawButtonHints() {
    static bool visible = true;
    if (ImGui::IsKeyPressed(ImGuiKey_F1, false)) {
        if (ImGui::GetIO().KeyCtrl) {
            Input::g_pad_by_position = !Input::g_pad_by_position;
            visible = true;
        } else {
            visible = !visible;
        }
    }
    if (!visible) {
        return;
    }
    const bool pad = SDL_HasGamepad();
    const std::span<const Hint> pad_hints = Input::g_pad_by_position
                                                ? std::span<const Hint>{ByPositionHints}
                                                : std::span<const Hint>{ByLetterHints};
    const std::span<const Hint> hints = pad ? pad_hints : std::span<const Hint>{KeyboardHints};
    const char* note = pad ? nullptr : "Геймпад не найден, клавиатура:";

    const ImVec2 display = ImGui::GetIO().DisplaySize;
    ImFont* font = ImGui::GetFont();
    float size = ImGui::GetFontSize();
    const auto total = [&](float s) {
        const float note_width =
            note ? font->CalcTextSizeA(s, FLT_MAX, 0.0f, note).x + s : 0.0f;
        return note_width + LayOut(hints, nullptr, 0.0f, 0.0f, s);
    };
    float width = total(size);
    if (width > display.x - 16.0f) {
        size *= (display.x - 16.0f) / width;
        width = total(size);
    }

    ImDrawList& list = *ImGui::GetForegroundDrawList();
    const float y = display.y - size - 4.0f;
    list.AddRectFilled({0.0f, y - 3.0f}, display, Backdrop);
    float x = std::max((display.x - width) * 0.5f, 8.0f);
    if (note) {
        list.AddText(font, size, {x, y}, Yellow, note);
        x += font->CalcTextSizeA(size, FLT_MAX, 0.0f, note).x + size;
    }
    LayOut(hints, &list, x, y, size);
}

} // namespace Overlay

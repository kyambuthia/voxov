#pragma once

#include "engine_gameplay/player/block_hotbar.hpp"

#include <algorithm>
#include <array>

struct TouchRect {
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;

    bool contains(float px, float py) const {
        return px >= x && px <= x + w && py >= y && py <= y + h;
    }
};

struct TouchHudLayout {
    TouchRect menu{};
    TouchRect cam{};
    TouchRect debug{};
    TouchRect move_pad{};
    TouchRect jump{};
    TouchRect run{};
    TouchRect crouch{};
    TouchRect dig{};
    TouchRect use{};
    TouchRect hotbar_bar{};
    std::array<TouchRect, kBlockHotbarSize> hotbar_slots{};
};

inline TouchHudLayout compute_touch_hud_layout(float logical_w, float logical_h) {
    TouchHudLayout out{};
    const float w = std::max(1.0f, logical_w);
    const float h = std::max(1.0f, logical_h);
    const float short_edge = std::min(w, h);
    const float btn = std::clamp(short_edge * 0.132f, 54.0f, 88.0f);
    const float gap = std::max(10.0f, short_edge * 0.020f);
    const float pill_h = btn * 0.56f;

    out.menu  = {gap, gap, btn * 1.10f, pill_h};
    out.cam   = {gap * 2.0f + btn * 1.10f, gap, btn * 0.90f, pill_h};
    out.debug = {w - gap - btn * 0.95f, gap, btn * 0.95f, pill_h};

    // Generous movement pad anchored cleanly on the left; actual drag zone
    // spans the entire left half of the screen (dynamic joystick).
    const float pad_s = btn * 2.05f;
    out.move_pad = {gap, h - gap - pad_s, pad_s, pad_s};

    const float rx = w - gap - btn;
    const float by = h - gap - btn;
    out.jump   = {rx, by, btn, btn};
    out.run    = {rx - btn - gap, by, btn, btn};
    out.use    = {rx, by - btn - gap, btn, btn};
    out.dig    = {rx - btn - gap, by - btn - gap, btn, btn};
    out.crouch = {rx, by - 2.0f * (btn + gap) + (btn - btn * 0.68f), btn, btn * 0.68f};

    constexpr float kSlot = 44.0f;
    constexpr float kSlotGap = 8.0f;
    const float total_w = static_cast<float>(kBlockHotbarSize) * kSlot +
                          static_cast<float>(kBlockHotbarSize - 1) * kSlotGap;
    const float bar_w = total_w + 24.0f;
    const float bar_h = kSlot + 42.0f;
    const float bar_x = (w - bar_w) * 0.5f;
    const float bar_y = h - bar_h - 18.0f;
    out.hotbar_bar = {bar_x, bar_y, bar_w, bar_h};
    const float slots_x = bar_x + 12.0f;
    const float slots_y = bar_y + 26.0f;
    for (size_t i = 0; i < kBlockHotbarSize; ++i) {
        out.hotbar_slots[i] = {
            slots_x + static_cast<float>(i) * (kSlot + kSlotGap),
            slots_y,
            kSlot,
            kSlot,
        };
    }
    return out;
}

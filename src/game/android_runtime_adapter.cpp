#include "game/android_runtime_adapter.hpp"

#include "engine_input/touch_layout.hpp"

#include <algorithm>
#include <cmath>

namespace {
// Resolution-normalized fixed-speed touch look (degrees per screen height).
// 90 deg per full screen-height swipe gives crisp micro-aiming with comfortable turns.
constexpr float kTouchDegPerScreenHeight = 90.0f;
constexpr float kTouchLookMaxDegPerEvent = 14.0f;
constexpr float kMoveDeadzone = 0.12f;
} // namespace

AndroidRuntimeInputAdapter::AndroidRuntimeInputAdapter(
    const AndroidRuntimeSurface &surface_state)
    : surface_state_(surface_state) {}

GameRuntimeInputFrame AndroidRuntimeInputAdapter::poll_input() {
    sync_backend_buttons();
    GameRuntimeInputFrame frame{};
    frame.primary = input_backend_.poll();
    frame.primary.cursor_position = touch_cursor_pos_;
    frame.primary.ui_left_click_pressed = touch_tap_pressed_;
    frame.touch_mode = true;

    touch_tap_pressed_ = false;
    menu_toggle_ = false;
    debug_toggle_ = false;
    dig_pressed_ = false;
    use_pressed_ = false;
    camera_toggle_pressed_ = false;
    hotbar_slot_pressed_ = -1;
    look_delta_ = glm::vec2(0.0f);
    input_backend_.set_right_stick(look_delta_);
    input_backend_.set_dig(false);
    input_backend_.set_use(false);
    input_backend_.set_camera_toggle(false);
    input_backend_.set_menu_toggle(false);
    input_backend_.set_debug_toggle(false);
    input_backend_.set_hotbar_slot(-1);
    return frame;
}

int32_t AndroidRuntimeInputAdapter::handle_input(AInputEvent *event) {
    if (event == nullptr || AInputEvent_getType(event) != AINPUT_EVENT_TYPE_MOTION) {
        return 0;
    }

    const float dpi = std::max(1.0f, surface_state_.surface.dpi_scale);
    const int32_t action = AMotionEvent_getAction(event);
    const int32_t masked = action & AMOTION_EVENT_ACTION_MASK;
    const int32_t action_index =
        (action & AMOTION_EVENT_ACTION_POINTER_INDEX_MASK) >>
        AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT;
    const size_t pointer_count = AMotionEvent_getPointerCount(event);

    const float logical_w =
        std::max(1.0f, static_cast<float>(surface_state_.surface.width) / dpi);
    const float logical_h =
        std::max(1.0f, static_cast<float>(surface_state_.surface.height) / dpi);
    const TouchHudLayout layout = compute_touch_hud_layout(logical_w, logical_h);
    const float move_radius = std::max(60.0f, layout.move_pad.w * 0.46f);
    const float look_deg_per_px = kTouchDegPerScreenHeight / logical_h;

    auto update_pointer = [&](size_t index) {
        const int32_t pointer_id = AMotionEvent_getPointerId(event, index);
        PointerState *state = find_pointer(pointer_id);
        if (state == nullptr) {
            return;
        }
        const float x = AMotionEvent_getX(event, index) / dpi;
        const float y = AMotionEvent_getY(event, index) / dpi;
        if (state->zone == PointerZone::Move) {
            const glm::vec2 raw(x - state->start_x, -(y - state->start_y));
            const float len = glm::length(raw);
            const float norm = len / move_radius;
            if (norm < kMoveDeadzone) {
                move_ = glm::vec2(0.0f);
            } else {
                const float scaled = std::min(1.0f, (norm - kMoveDeadzone) / (1.0f - kMoveDeadzone));
                move_ = (raw / len) * scaled;
            }
        } else if (state->zone == PointerZone::Look) {
            // Linear 1:1 fixed-speed mapping in degrees (frame-rate independent).
            const float dx = std::clamp(
                (x - state->prev_x) * look_deg_per_px,
                -kTouchLookMaxDegPerEvent, kTouchLookMaxDegPerEvent);
            const float dy = std::clamp(
                (y - state->prev_y) * look_deg_per_px,
                -kTouchLookMaxDegPerEvent, kTouchLookMaxDegPerEvent);
            look_delta_ += glm::vec2(dx, dy);
        }
        state->prev_x = x;
        state->prev_y = y;
    };

    auto press_pointer = [&](size_t index) {
        if (index >= pointer_count) {
            return;
        }
        PointerState *state = free_pointer();
        if (state == nullptr) {
            return;
        }
        const float lx = AMotionEvent_getX(event, index) / dpi;
        const float ly = AMotionEvent_getY(event, index) / dpi;
        int hotbar_slot = -1;
        const PointerZone zone = classify(lx, ly, &hotbar_slot);
        state->id = AMotionEvent_getPointerId(event, index);
        state->zone = zone;
        state->start_x = state->prev_x = lx;
        state->start_y = state->prev_y = ly;

        touch_cursor_pos_ = glm::vec2(lx, ly);
        touch_tap_pressed_ = true;

        switch (zone) {
        case PointerZone::Jump:   jump_held_ = true; break;
        case PointerZone::Run:    sprint_toggled_ = !sprint_toggled_; break;
        case PointerZone::Crouch: crouch_toggled_ = !crouch_toggled_; break;
        case PointerZone::Dig:    dig_pressed_ = true; break;
        case PointerZone::Use:    use_pressed_ = true; break;
        case PointerZone::Menu:   menu_toggle_ = true; break;
        case PointerZone::Cam:    camera_toggle_pressed_ = true; break;
        case PointerZone::Debug:  debug_toggle_ = true; break;
        case PointerZone::Hotbar:
            if (hotbar_slot >= 0) {
                hotbar_slot_pressed_ = hotbar_slot;
            }
            break;
        default: break;
        }
    };

    auto release_pointer = [&](size_t index) {
        if (index >= pointer_count) {
            return;
        }
        const int32_t pointer_id = AMotionEvent_getPointerId(event, index);
        PointerState *state = find_pointer(pointer_id);
        if (state == nullptr) {
            return;
        }
        if (state->zone == PointerZone::Move) {
            move_ = glm::vec2(0.0f);
        } else if (state->zone == PointerZone::Jump) {
            jump_held_ = false;
        }
        *state = PointerState{};
    };

    if (masked == AMOTION_EVENT_ACTION_DOWN ||
        masked == AMOTION_EVENT_ACTION_POINTER_DOWN) {
        press_pointer(static_cast<size_t>(action_index));
    } else if (masked == AMOTION_EVENT_ACTION_UP ||
               masked == AMOTION_EVENT_ACTION_POINTER_UP) {
        release_pointer(static_cast<size_t>(action_index));
    } else if (masked == AMOTION_EVENT_ACTION_CANCEL) {
        pointers_ = {};
        move_ = glm::vec2(0.0f);
        look_delta_ = glm::vec2(0.0f);
        jump_held_ = false;
    } else if (masked == AMOTION_EVENT_ACTION_MOVE) {
        for (size_t i = 0; i < pointer_count; ++i) {
            update_pointer(i);
        }
    }

    sync_backend_buttons();
    return 1;
}

void AndroidRuntimeInputAdapter::reset_frame_delta() {
    look_delta_ = glm::vec2(0.0f);
    input_backend_.set_right_stick(look_delta_);
}

AndroidRuntimeInputAdapter::PointerZone
AndroidRuntimeInputAdapter::classify(float x, float y, int *out_hotbar_slot) const {
    const float dpi = std::max(1.0f, surface_state_.surface.dpi_scale);
    const float w = std::max(1.0f, static_cast<float>(surface_state_.surface.width) / dpi);
    const float h = std::max(1.0f, static_cast<float>(surface_state_.surface.height) / dpi);
    const TouchHudLayout layout = compute_touch_hud_layout(w, h);

    if (layout.menu.contains(x, y))   return PointerZone::Menu;
    if (layout.cam.contains(x, y))    return PointerZone::Cam;
    if (layout.debug.contains(x, y))  return PointerZone::Debug;
    if (layout.jump.contains(x, y))   return PointerZone::Jump;
    if (layout.run.contains(x, y))    return PointerZone::Run;
    if (layout.crouch.contains(x, y)) return PointerZone::Crouch;
    if (layout.dig.contains(x, y))    return PointerZone::Dig;
    if (layout.use.contains(x, y))    return PointerZone::Use;

    for (size_t i = 0; i < layout.hotbar_slots.size(); ++i) {
        if (layout.hotbar_slots[i].contains(x, y)) {
            if (out_hotbar_slot) {
                *out_hotbar_slot = static_cast<int>(i);
            }
            return PointerZone::Hotbar;
        }
    }
    if (layout.hotbar_bar.contains(x, y)) {
        return PointerZone::None;
    }

    // Dynamic joystick: left 50% of screen (outside buttons/hotbar) moves.
    if (layout.move_pad.contains(x, y) || x < w * 0.50f) {
        return PointerZone::Move;
    }
    return PointerZone::Look;
}

AndroidRuntimeInputAdapter::PointerState *
AndroidRuntimeInputAdapter::find_pointer(int32_t pointer_id) {
    for (PointerState &pointer : pointers_) {
        if (pointer.id == pointer_id) {
            return &pointer;
        }
    }
    return nullptr;
}

AndroidRuntimeInputAdapter::PointerState *
AndroidRuntimeInputAdapter::free_pointer() {
    for (PointerState &pointer : pointers_) {
        if (pointer.id < 0) {
            return &pointer;
        }
    }
    return nullptr;
}

void AndroidRuntimeInputAdapter::sync_backend_buttons() {
    input_backend_.set_left_stick(move_);
    input_backend_.set_right_stick(look_delta_);
    input_backend_.set_jump(jump_held_);
    input_backend_.set_sprint(sprint_toggled_);
    input_backend_.set_crouch(crouch_toggled_);
    input_backend_.set_dig(dig_pressed_);
    input_backend_.set_use(use_pressed_);
    input_backend_.set_camera_toggle(camera_toggle_pressed_);
    input_backend_.set_menu_toggle(menu_toggle_);
    input_backend_.set_debug_toggle(debug_toggle_);
    input_backend_.set_hotbar_slot(hotbar_slot_pressed_);
}

AndroidRuntimePlatformAdapter::AndroidRuntimePlatformAdapter(
    const AndroidRuntimeSurface &surface_state)
    : surface_state_(surface_state) {}

RenderSurface AndroidRuntimePlatformAdapter::surface() const {
    return surface_state_.surface;
}

bool AndroidRuntimePlatformAdapter::should_close() const {
    return surface_state_.close_requested;
}

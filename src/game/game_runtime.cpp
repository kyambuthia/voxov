#include "game/game_runtime.hpp"

#include "engine_audio/ui_audio.hpp"
#include "engine/engine.hpp"
#include "engine_runtime/runtime_session_controller.hpp"
#include "engine_ui/gui_menu.hpp"
#include "game/runtime_session_flow.hpp"
#include "platform/platform_services.hpp"

namespace {
EngineRuntimeOptions to_engine_options(const GameRuntimeOptions &options) {
    EngineRuntimeOptions out{};
    out.physics_backend = options.physics_backend;
    out.render_backend = options.render_backend;
    return out;
}
} // namespace

class GameRuntime::Impl {
public:
    bool init(const GameRuntimeInitParams &params) {
        if (params.platform_adapter == nullptr) {
            return false;
        }

        runtime_stats = RenderStats{};
        fps_accumulator = 0.0;
        fps_frames = 0;
        platform = params.platform;
        input_adapter = params.input_adapter;
        platform_adapter = params.platform_adapter;
        EngineRuntimeOptions engine_options = to_engine_options(params.options);
        engine_options.platform_services = params.platform_services;
        if (!engine.init(engine_options)) {
            return false;
        }
        ui_audio.init();
        gui_menu.set_character(engine.preferred_character());
        sync_session_state();
        initialized = true;
        return true;
    }

    void shutdown() {
        if (!initialized) {
            return;
        }
        ui_audio.shutdown();
        engine.shutdown();
        initialized = false;
    }

    void set_input_frame(const GameRuntimeInputFrame &next_input_frame) {
        input_frame = next_input_frame;
    }

    void tick(double frame_dt) {
        if (!initialized || platform_adapter == nullptr) {
            return;
        }

        // Input is event-fed by sokol_app callbacks or polled by GLFW before tick.
        // The input adapter produces the latest frame state.
        if (input_adapter != nullptr) {
            input_frame = input_adapter->poll_input();
        }

        const RuntimeSessionMenuCallbacks callbacks{
            .leave_session = [this]() { session_flow.leave_session(engine); },
            .host_local = [this]() { session_flow.host_local_session(engine); },
            .host_lan = [this]() { session_flow.host_lan_session(engine); },
            .join_nearby = [this]() { session_flow.join_nearby_session(engine); },
        };
        InputState menu_input = input_frame.primary;
        int hover_idx = -1;
        int activate_idx = -1;
        if (engine.consume_menu_interaction(hover_idx, activate_idx) &&
            gui_menu.open()) {
            if (activate_idx >= 0) {
                gui_menu.set_selected(activate_idx);
                menu_input.menu_select_pressed = true;
            } else if (hover_idx >= 0) {
                gui_menu.set_selected(hover_idx);
            }
        }
        const RuntimeMenuResult menu_result =
            session_controller.handle_menu_input(
                menu_input,
                gui_menu,
                callbacks);
        const PlayerPreferences &preferences = gui_menu.preferences();
        if (preferences.ui_audio_enabled && menu_result.ui_move_sfx) {
            ui_audio.play_move();
        }
        if (preferences.ui_audio_enabled && menu_result.ui_select_sfx) {
            ui_audio.play_click();
        }
        if (menu_result.reset_camera_requested) {
            engine.reset_camera();
        }
        if (menu_result.open_character_editor_requested) {
            gui_menu.set_character(GuiMenu::Character::Custom);
            engine.open_character_editor();
        }
        if (menu_result.quit_requested) {
            quit_requested = true;
        }

        session_flow.update(engine, frame_dt);
        sync_session_state();
        uint32_t sfx_breaks = 0;
        uint32_t sfx_places = 0;
        uint8_t sfx_footstep = 0;
        engine.consume_gameplay_sfx(sfx_breaks, sfx_places, sfx_footstep);
        if (preferences.ui_audio_enabled) {
            if (sfx_breaks > 0) {
                ui_audio.play_block_break();
            }
            if (sfx_places > 0) {
                ui_audio.play_block_place();
            }
            if (sfx_footstep > 0) {
                ui_audio.play_footstep(sfx_footstep);
            }
        }

        GameRuntimeInputFrame adjusted_input = input_frame;
        const float look_scale =
            look_sensitivity_scale(preferences.look_sensitivity);
        adjusted_input.primary.look_delta *= look_scale;
        adjusted_input.secondary.look_delta *= look_scale;
        if (preferences.invert_vertical_look) {
            adjusted_input.primary.look_delta.y =
                -adjusted_input.primary.look_delta.y;
            adjusted_input.secondary.look_delta.y =
                -adjusted_input.secondary.look_delta.y;
        }

        const RenderSurface surface = platform_adapter->surface();
        engine.tick(
            frame_dt,
            EngineInputFrame{
                .primary = adjusted_input.primary,
                .secondary = adjusted_input.secondary,
                .touch_mode = adjusted_input.touch_mode,
            },
            surface);
        const double previous_fps = runtime_stats.fps;
        runtime_stats = engine.stats();
        runtime_stats.fps = previous_fps;
        fps_accumulator += frame_dt;
        fps_frames++;
        if (fps_accumulator >= 0.3) {
            runtime_stats.fps = static_cast<double>(fps_frames) / fps_accumulator;
            fps_accumulator = 0.0;
            fps_frames = 0;
        }
    }

    bool should_close() const {
        return quit_requested ||
               (platform_adapter != nullptr && platform_adapter->should_close());
    }

    const RenderStats &stats() const {
        return runtime_stats;
    }

    void connect(const char *host, uint16_t port) {
        session_flow.connect(engine, host, port);
    }

    bool capture_screenshot(const char *filepath, int width, int height) {
        return engine.capture_screenshot(filepath, width, height);
    }

private:
    void sync_session_state() {
        const RuntimeSessionSnapshot snapshot =
            session_flow.build_snapshot(engine.session_snapshot());
        engine.set_session_state(EngineSessionState{
            .gameplay_started = session_controller.gameplay_started(),
            .menu_open = gui_menu.open(),
            .devhud_enabled = session_controller.devhud_enabled(),
            .selected_character = gui_menu.character(),
            .menu_view = gui_menu.build_view(
                session_controller.devhud_enabled(),
                session_controller.noclip_enabled(),
                session_controller.build_session_context(snapshot)),
        });
    }

    RuntimePlatform platform = RuntimePlatform::Desktop;
    Engine engine{};
    RuntimeSessionFlow session_flow{};
    RuntimeSessionController session_controller{};
    GuiMenu gui_menu{};
    UiAudio ui_audio{};
    IRuntimeInputAdapter *input_adapter = nullptr;
    IRuntimePlatformAdapter *platform_adapter = nullptr;
    GameRuntimeInputFrame input_frame{};
    RenderStats runtime_stats{};
    double fps_accumulator = 0.0;
    uint32_t fps_frames = 0;
    bool initialized = false;
    bool quit_requested = false;
};

GameRuntime::GameRuntime() : impl_(std::make_unique<Impl>()) {}

GameRuntime::~GameRuntime() = default;

GameRuntime::GameRuntime(GameRuntime &&) noexcept = default;

GameRuntime &GameRuntime::operator=(GameRuntime &&) noexcept = default;

bool GameRuntime::init(const GameRuntimeInitParams &params) {
    return impl_->init(params);
}

void GameRuntime::shutdown() {
    impl_->shutdown();
}

void GameRuntime::set_input_frame(const GameRuntimeInputFrame &input_frame) {
    impl_->set_input_frame(input_frame);
}

void GameRuntime::tick(double frame_dt) {
    impl_->tick(frame_dt);
}

bool GameRuntime::should_close() const {
    return impl_->should_close();
}

const RenderStats &GameRuntime::stats() const {
    return impl_->stats();
}

void GameRuntime::connect(const char *host, uint16_t port) {
    impl_->connect(host, port);
}

bool GameRuntime::capture_screenshot(const char *filepath, int width, int height) {
    return impl_->capture_screenshot(filepath, width, height);
}

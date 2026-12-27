#include "engine/engine.hpp"
#include "engine_input/touch_layout.hpp"
#include "engine_ui/ui_context.hpp"
#include "engine_net/net_reconcile.hpp"
#include "engine_gameplay/animation/skeletal_animator.hpp"
#include "engine_gameplay/player/block_hotbar.hpp"
#include "engine_gameplay/player/remote_avatar.hpp"
#include "engine_world/block_picking.hpp"
#include "engine/planet_gameplay_config.hpp"
#include "engine_world/planet_world_config.hpp"

#include "engine_core/memory.hpp"
#include "engine_core/timing.hpp"
#include "engine_presentation/debug_scene_builder.hpp"
#include "engine_gameplay/player/player_visuals.hpp"
#include "engine_gameplay/player/surface_orientation.hpp"
#include "engine_render/debug_draw/debug_draw.hpp"
#include "engine_render/debug_text.hpp"
#include "engine_world/wireframe_planet.hpp"
#include "engine_world/world_gen.hpp"
#include "engine_world/chunk_occlusion.hpp"
#include "engine_world/planet.hpp"
#include "engine_world/vegetation.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <filesystem>
#include <limits>
#include <numbers>
#include <string>
#include <unordered_set>

namespace {
using PerfClock = std::chrono::steady_clock;

constexpr uint64_t kGlobalPlanetSurfaceMeshId =
    0x504c414e45544c4full; // "PLANETLO"
constexpr uint64_t kShipMeshId = 0x5348495000000000ull; // "SHIP"
// Celestial globes use "CELE" in the high 32 bits, then body index and LOD.
constexpr uint32_t kCelestialMeshTag = 0x43454c45u;

bool is_celestial_mesh_id(uint64_t mesh_id) {
  return (mesh_id >> 32) == kCelestialMeshTag;
}

// Streamed terrain chunk and vegetation meshes use hashed IDs, so they are
// recognised by exclusion: everything else in the scene is transient (0) or
// one of the named retained meshes above.
bool is_streamed_terrain_mesh(uint64_t mesh_id) {
  return mesh_id != 0 && mesh_id != kGlobalPlanetSurfaceMeshId &&
         mesh_id != kShipMeshId && !is_celestial_mesh_id(mesh_id);
}
#if defined(VOXOV_PLATFORM_ANDROID) || defined(VOXOV_PLATFORM_WEB)
constexpr int32_t kSurfaceStreamRadiusChunks = 2;
constexpr uint32_t kChunkGenerationBudget = 1;
constexpr uint32_t kChunkMeshBudget = 1;
#else
constexpr int32_t kSurfaceStreamRadiusChunks = 2;
constexpr uint32_t kChunkGenerationBudget = 2;
constexpr uint32_t kChunkMeshBudget = 2;
#endif

double elapsed_ms(const PerfClock::time_point &start,
                  const PerfClock::time_point &end) {
  return std::chrono::duration<double, std::milli>(end - start).count();
}

BlockAddress chunk_address_key(const BlockAddress &addr) {
  BlockAddress key = addr;
  key.block = glm::ivec3(0);
  return key;
}

void collect_remesh_targets(const BlockWorld &world,
                            const std::vector<BlockAddress> &new_chunks,
                            const std::vector<BlockAddress> &desired,
                            std::unordered_set<uint64_t> &out) {
  std::unordered_set<uint64_t> desired_ids;
  desired_ids.reserve(desired.size());
  for (const BlockAddress &addr : desired) {
    desired_ids.insert(BlockWorld::chunk_mesh_id(chunk_address_key(addr)));
  }

  for (const BlockAddress &nc : new_chunks) {
    const BlockAddress base = chunk_address_key(nc);
    out.insert(BlockWorld::chunk_mesh_id(base));
    for (int32_t dcy = -1; dcy <= 1; ++dcy) {
      for (int32_t dcz = -1; dcz <= 1; ++dcz) {
        for (int32_t dcx = -1; dcx <= 1; ++dcx) {
          if (dcx == 0 && dcy == 0 && dcz == 0) {
            continue;
          }
          BlockAddress neighbor{};
          if (!world.offset_chunk_address(base, dcx, dcy, dcz, neighbor)) {
            continue;
          }
          const uint64_t mid = BlockWorld::chunk_mesh_id(neighbor);
          if (desired_ids.find(mid) != desired_ids.end()) {
            out.insert(mid);
          }
        }
      }
    }
  }
}

double smooth_metric(double current, double sample, double alpha = 0.25) {
  if (sample < 0.0) {
    sample = 0.0;
  }
  if (current <= 0.0) {
    return sample;
  }
  return current + (sample - current) * alpha;
}

uint64_t bytes_to_kib(uint64_t bytes) { return (bytes + 1023u) / 1024u; }

void append_screen_rect(RenderMesh &dst, float x0, float y0, float x1,
                        float y1, const glm::vec3 &color,
                        float alpha = 1.0f) {
  RenderMesh rect{};
  const glm::vec3 n(0.0f);
  const glm::vec3 tc(alpha, 0.0f, -2.0f);
  rect.vertices.push_back({glm::vec3(x0, y0, 0.0f), color, n, tc});
  rect.vertices.push_back({glm::vec3(x1, y0, 0.0f), color, n, tc});
  rect.vertices.push_back({glm::vec3(x1, y1, 0.0f), color, n, tc});
  rect.vertices.push_back({glm::vec3(x0, y1, 0.0f), color, n, tc});
  rect.indices.insert(rect.indices.end(), {0, 1, 2, 0, 2, 3});
  append_mesh(dst, rect);
}

void append_screen_label(RenderMesh &dst, const std::string &text, float x,
                         float y, float scale,
                         const glm::vec3 &color = glm::vec3(0.92f, 0.96f,
                                                            1.0f)) {
  append_mesh(dst, build_screen_text_mesh(text, x, y, scale, color));
}

void append_screen_cursor(RenderMesh &dst, const glm::vec2 &position,
                          const glm::vec3 &color) {
  constexpr float kArm = 0.014f;
  constexpr float kThickness = 0.0015f;
  append_screen_rect(dst, position.x - kArm, position.y - kThickness,
                     position.x + kArm, position.y + kThickness, color);
  append_screen_rect(dst, position.x - kThickness, position.y - kArm,
                     position.x + kThickness, position.y + kArm, color);
}

void append_wire_line(RenderMesh &mesh, const glm::dvec3 &a,
                      const glm::dvec3 &b, const glm::vec3 &color) {
  mesh.vertices.push_back(RenderVertex{glm::vec3(a), color, glm::vec3(0.0f)});
  mesh.vertices.push_back(RenderVertex{glm::vec3(b), color, glm::vec3(0.0f)});
  mesh.indices.push_back(static_cast<uint32_t>(mesh.vertices.size() - 2));
  mesh.indices.push_back(static_cast<uint32_t>(mesh.vertices.size() - 1));
}

void append_dashed_line(RenderMesh &mesh, const glm::dvec3 &start,
                        const glm::dvec3 &end, const glm::vec3 &color,
                        int32_t segments) {
  const int32_t count = std::max(4, segments);
  for (int32_t i = 0; i < count; i += 2) {
    const double t0 = static_cast<double>(i) / static_cast<double>(count);
    const double t1 = static_cast<double>(i + 1) / static_cast<double>(count);
    append_wire_line(mesh, glm::mix(start, end, t0),
                     glm::mix(start, end, t1), color);
  }
}

void append_dashed_ring(RenderMesh &mesh, const glm::dvec3 &center,
                        const glm::dvec3 &right, const glm::dvec3 &up,
                        double radius, double rotation,
                        const glm::vec3 &color) {
  constexpr int32_t kSegments = 32;
  const double pi = std::numbers::pi_v<double>;
  for (int32_t i = 0; i < kSegments; i += 2) {
    const double a0 = rotation + 2.0 * pi * static_cast<double>(i) /
                      static_cast<double>(kSegments);
    const double a1 = rotation + 2.0 * pi * static_cast<double>(i + 1) /
                      static_cast<double>(kSegments);
    const glm::dvec3 p0 = center +
        (right * std::cos(a0) + up * std::sin(a0)) * radius;
    const glm::dvec3 p1 = center +
        (right * std::cos(a1) + up * std::sin(a1)) * radius;
    append_wire_line(mesh, p0, p1, color);
  }
}

bool is_sky_navigation_target(int32_t body_index, int32_t active_body_index) {
  // The body you're standing on is not a destination in its own sky.
  return body_index != active_body_index;
}

std::string uppercase_ascii(std::string value) {
  for (char &character : value) {
    character = static_cast<char>(std::toupper(
        static_cast<unsigned char>(character)));
  }
  return value;
}

void disable_gameplay_actions(InputState &input) {
  input.move = glm::vec2(0.0f);
  input.jump_pressed = false;
  input.jump_held = false;
  input.interact_pressed = false;
  input.sprint_held = false;
  input.crouch_held = false;
  input.left_click_pressed = false;
  input.right_click_pressed = false;
  input.hotbar_slot_pressed = -1;
}

void sync_local_animation_runtime(PlayerEntity &player,
                                  PlayerAnimationRuntime &runtime, float dt) {
  if (runtime.state() != player.anim_state) {
    runtime.request_state(player.anim_state,
                          player_anim_crossfade_seconds(player.anim_state));
  }
  runtime.advance(dt);
  player.animation.state = runtime.state();
  player.anim_previous_state = runtime.previous_state();
  player.anim_previous_phase = runtime.previous_phase_radians();
  player.anim_phase = runtime.phase_radians();
  player.animation.phase = player.anim_phase;
  player.anim_transition_duration =
      player_anim_crossfade_seconds(player.anim_state);
  player.anim_transition_time =
      runtime.transition_alpha() * player.anim_transition_duration;
  player.animation.blend = player.anim_blend;
  if (!runtime.events().empty()) {
    player.last_anim_event = runtime.events().back().type;
  }
}

void enqueue_animation_runtime_events(EventBus &events,
                                      const PlayerEntity &player,
                                      const PlayerAnimationRuntime &runtime) {
  for (const PlayerAnimationFiredEvent &event : runtime.events()) {
    if (event.type == PlayerAnimEventType::Landing) {
      events.enqueue_fixed(PlayerLandedEvent{
          .player_id = player.network_id,
          .position = player.transform.position,
          .impact_speed = player.locomotion.landing_impact,
      });
    } else if (event.type == PlayerAnimEventType::SoundTrigger &&
               event.payload == "jump") {
      events.enqueue_fixed(PlayerJumpedEvent{
          .player_id = player.network_id,
          .position = player.transform.position,
      });
    }
  }
}

uint64_t flat_chunk_key(int32_t cx, int32_t cz) {
  return (static_cast<uint64_t>(static_cast<uint32_t>(cx)) << 32u) |
         static_cast<uint64_t>(static_cast<uint32_t>(cz));
}

void decode_flat_chunk_key(uint64_t key, int32_t &cx, int32_t &cz) {
  cx = static_cast<int32_t>(static_cast<uint32_t>(key >> 32u));
  cz = static_cast<int32_t>(static_cast<uint32_t>(key & 0xffffffffu));
}

uint64_t flat_terrain_mesh_id(int32_t cx, int32_t cz) {
  uint64_t k = flat_chunk_key(cx, cz) ^ 0x464C415454455252ull;
  return k == 0 ? 1 : k;
}

int32_t floor_div_i32(int32_t a, int32_t b) {
  int32_t q = a / b;
  int32_t r = a % b;
  if (r != 0 && ((r < 0) != (b < 0))) {
    --q;
  }
  return q;
}

RenderMesh build_local_player_debug_mesh(
    const PlayerEntity &player,
    const PlayerAnimationRuntime &animation_runtime,
    bool devhud_enabled,
    bool render_local_avatar,
    RuntimeDebugSceneSnapshot::AvatarStyle avatar_style,
    bool spherical_planet,
    const SkinnedModel *selected_player_model,
    const CharacterDesign *custom_design = nullptr) {
  RuntimeDebugSceneSnapshot snapshot{};
  // Planet-local player coordinates are centered on the active body.
  snapshot.spherical_planet = spherical_planet;
  snapshot.spherical_planet_center = glm::vec3(0.0f);
  snapshot.devhud_enabled = devhud_enabled;
  snapshot.render_local_avatar = render_local_avatar;
  snapshot.avatar_style = avatar_style;
  snapshot.local_player = &player;
  snapshot.local_player_animation = &animation_runtime;
  snapshot.selected_player_model =
      (selected_player_model != nullptr && selected_player_model->loaded())
          ? selected_player_model
          : nullptr;
  snapshot.custom_character_design = custom_design;
  return DebugSceneBuilder{}.build(snapshot);
}

RuntimeDebugSceneSnapshot::AvatarStyle avatar_style_from_character(
    GuiMenu::Character character) {
  (void)character;
  return RuntimeDebugSceneSnapshot::AvatarStyle::Humanoid;
}
} // namespace

bool Engine::init(const EngineRuntimeOptions &options) {
  {
    std::string model_err;
    if (!player_skinned_model_.load_from_glb(
            "./assets/models/player/boxman.glb", model_err) &&
        !player_skinned_model_.load_from_glb(
            "assets/models/player/boxman.glb", model_err)) {
      spdlog::warn("Player model load failed (boxman.glb): {}", model_err);
    } else {
      spdlog::info("Loaded player model: boxman.glb ({} clips)",
                   player_skinned_model_.clips().size());
    }

  }
  platform_services = options.platform_services != nullptr
                          ? *options.platform_services
                          : PlatformServices::desktop_default();
  runtime_options = options;
  runtime_options.platform_services = nullptr;
  session_state_.gameplay_started = true;
  session_state_.menu_open = false;
  const bool loading_preview = std::getenv("VOXOV_LOADING_PREVIEW") != nullptr;
  const bool skip_loading =
      !loading_preview &&
      (std::getenv("VOXOV_NO_LOADING") != nullptr ||
       std::getenv("VOXOV_CAPTURE_ORBIT") != nullptr ||
       std::getenv("VOXOV_CAPTURE_FLIGHT") != nullptr);
  loading_preview_ = loading_preview;
  loading_active_ = loading_preview || !skip_loading;
  title_state_ = loading_active_ ? TitleCardState::Loading : TitleCardState::Off;
  loading_elapsed_ = 0.0f;
  loading_duration_ = 2.2f;
  title_fade_elapsed_ = 0.0f;
  title_play_clicked_ = false;
  title_character_clicked_ = false;
  character_editor_open_ = false;
  custom_character_ = character_design_preset(CharacterPreset::Explorer);
  {
    std::string char_err;
    if (load_character_design(platform_services, custom_character_, char_err)) {
      use_custom_character_ = true;
      session_state_.selected_character = GuiMenu::Character::Custom;
      spdlog::info("Loaded custom character design");
    } else {
      use_custom_character_ = false;
      session_state_.selected_character = GuiMenu::Character::Humanoid;
    }
  }
  if (std::getenv("VOXOV_CHARACTER_EDITOR") != nullptr) {
    loading_active_ = false;
    title_state_ = TitleCardState::Off;
    open_character_editor();
  }
  third_person_camera_initialized_ = false;
  third_person_distance_ = 4.5f;

  game_session.reset();
  event_bus_.clear();
  event_bus_.reserve(64, 1024, 2048);
  event_bus_.subscribe<CollisionEvent>(
      EventPhase::Fixed,
      [this](const CollisionEvent &, const EventContext &) {
        ++collision_count_;
      });
  event_bus_.subscribe<PlayerJumpedEvent>(
      EventPhase::Fixed,
      [](const PlayerJumpedEvent &event, const EventContext &context) {
        static uint64_t jumped_event_count = 0;
        ++jumped_event_count;
        spdlog::debug("PlayerJumpedEvent fixed tick={} player={} count={}",
                      context.tick, event.player_id, jumped_event_count);
      });
  event_bus_.subscribe<FrameStartedEvent>(
      EventPhase::Frame,
      [this](const FrameStartedEvent &, const EventContext &) {
        ++presentation_frame_events_seen_;
      });
  event_bus_.subscribe<HudMessageEvent>(
      EventPhase::Frame,
      [this](const HudMessageEvent &event, const EventContext &) {
        last_hud_message_ = "HUD message " + std::to_string(event.message_id) +
                            " (" +
                            std::to_string(event.duration_seconds) + "s)";
      });
  event_bus_.subscribe<NetworkClientConnectedEvent>(
      EventPhase::Frame,
      [this](const NetworkClientConnectedEvent &, const EventContext &) {
        ++net_events_seen_;
        last_net_status_ = "Connected";
      });
  event_bus_.subscribe<NetworkClientDisconnectedEvent>(
      EventPhase::Frame,
      [this](const NetworkClientDisconnectedEvent &, const EventContext &) {
        ++net_events_seen_;
        last_net_status_ = "Disconnected";
      });

  EnginePhysicsSettings settings{};
  settings.solver_backend = runtime_options.physics_backend;
  physics.init(settings);

  scene = RenderScene{};
  collision_world = VoxelCollisionWorld{nullptr};

  // ── Block-based voxel planet (Bowerbyte/Pec architecture) ───────────
  // 6 cube-face sectors → shells (doubling resolution/axis) → 16³ chunks.
  // 3D noise on sphere surface for seamless terrain.
  const BlockWorldConfig bw_cfg = make_playable_block_world_config();
  const PlanetDefinition &planet_def = bw_cfg.planet;
  block_world_.init(bw_cfg);

  // Other bodies' terrain runtimes are created on demand from this base
  // profile (see terrain_config_for_body).
  base_terrain_config_ = bw_cfg;
  parked_planets_.clear();
  const unsigned int hw_threads = std::thread::hardware_concurrency();
  const uint32_t worker_count =
      static_cast<uint32_t>(std::max(1u, std::min(4u, hw_threads > 1u ? hw_threads / 2u : 1u)));
  chunk_jobs_.init(worker_count);
  chunk_generation_budget_ = kChunkGenerationBudget;
  mesh_build_budget_ = kChunkMeshBudget;

  // ── LOD system ──────────────────────────────────────────────────────────
  // WHY: distance-based chunk resolution reduces GPU vertex count for distant
  // chunks. screen-space error metric with hysteresis prevents popping.
  {
    LODConfig lod_cfg{};
    lod_cfg.error_threshold = 4.0f;      // pixels
    lod_cfg.hysteresis_factor = 1.5f;    // dead zone to prevent oscillation
    // A 64 m planet only keeps a small detailed patch. Coarsening those chunks
    // saved little while introducing unstitched mixed-stride borders.
    lod_cfg.max_lod_level = 0;
    lod_system_.init(lod_cfg);
  }

  // Wireframe debug overlay.
  wireframe_planet_ = planet_def;
  wireframe_planet_.chunks_per_face = 64;
  wireframe_planet_dirty_ = true;
  atmosphere_wireframe_mesh_ = build_atmosphere_wireframe_mesh(
      planet_def, kPlayablePlanetConfig.atmosphere_height_m);

  flat_world_mode_ = true;
  flat_chunks_.clear();
  flat_dirty_chunks_.clear();
  last_flat_chunk_x_ = 0x7fffffff;
  last_flat_chunk_z_ = 0x7fffffff;
  for (int32_t cz = -2; cz <= 2; ++cz) {
    for (int32_t cx = -2; cx <= 2; ++cx) {
      const uint64_t key = flat_chunk_key(cx, cz);
      VoxelChunk &chunk = flat_chunks_[key];
      chunk.generate_heightmap_terrain_seeded(k_voxov_flat_world_seed, cx, cz);
      flat_dirty_chunks_.insert(key);
    }
  }
  rebuild_flat_collision_world();
  local_player = PlayerControllerSystem::spawn_player(collision_world);
  local_player.controller.capsuleRadius = 0.55f;
  local_player.camera_rig.pitch = -20.0f;
  // Third-person orbit rig: distance 0 would be first-person; start in
  // third-person so the new avatar is immediately visible.
  local_player.camera_rig.distance = 4.5f;
  local_player.camera_rig.maxDistance = 12.0f;
  local_player.camera_rig.minDistance = 1.2f;
  local_player.camera_rig.pivotHeight = 1.35f;
  local_player.locomotion_tuning.flight_speed =
      kPlayablePlanetConfig.debug_flight_speed_mps;
  local_player.locomotion_tuning.flight_sprint_base_speed =
      kPlayablePlanetConfig.debug_flight_sprint_base_mps;
  local_player.locomotion_tuning.flight_sprint_altitude_scale =
      kPlayablePlanetConfig.debug_flight_sprint_altitude_scale;
  local_player.locomotion_tuning.flight_sprint_max_speed =
      kPlayablePlanetConfig.debug_flight_sprint_max_mps;
  local_player.locomotion_tuning.flight_acceleration =
      kPlayablePlanetConfig.debug_flight_acceleration_mps2;
  local_player.locomotion_tuning.flight_atmosphere_height =
      static_cast<float>(kPlayablePlanetConfig.atmosphere_height_m);
  local_player_prev_position = local_player.transform.position;
  local_player_animation.reset(local_player.anim_state);
  expedition_mission_.reset();
  camera.z_far = 512.0f;
  camera.z_near = 0.25f;
  update_first_person_camera(local_player, camera);

  const SkinnedModel *active_player_model =
      player_skinned_model_.loaded() ? &player_skinned_model_ : nullptr;
  scene.debug_world = build_local_player_debug_mesh(
      local_player, local_player_animation, session_state_.devhud_enabled,
      /*render_local_avatar=*/true,
      avatar_style_from_character(session_state_.selected_character),
      collision_world.has_planet_surface_collider(), active_player_model);
  refresh_overlay_text();

    // Start with fly mode OFF — gravity walks on the sphere surface.
    debug_fly_mode_ = false;
    if (std::getenv("VOXOV_CAPTURE_ORBIT") != nullptr) {
      const glm::dvec3 observation_direction = glm::normalize(
          glm::dvec3(local_player.transform.position) - planet_def.center);
      local_player.transform.position = glm::vec3(
          planet_def.center + observation_direction *
                                  (planet_def.radius +
                                   kPlayablePlanetConfig.capture_orbit_altitude_m));
      local_player.camera_rig.pitch = -89.0f;
      local_player_prev_position = local_player.transform.position;
      debug_fly_mode_ = true;
    } else if (std::getenv("VOXOV_CAPTURE_FLIGHT") != nullptr) {
      const glm::dvec3 observation_direction = glm::normalize(
          glm::dvec3(local_player.transform.position) - planet_def.center);
      local_player.transform.position = glm::vec3(
          planet_def.center + observation_direction *
                                  (planet_def.radius +
                                   kPlayablePlanetConfig.capture_flight_altitude_m));
      // Look back toward the compact planet so automated flight captures
      // exercise the terrain handoff instead of recording empty sky.
      local_player.camera_rig.pitch = -89.0f;
      local_player_prev_position = local_player.transform.position;
      debug_fly_mode_ = true;
    }

    // ── Solar system initialization ───────────────────────────────────
    // Keplerian orbits use planetary distances. The planet's orbital position
    // determines sun direction; its block-world centre remains at the origin.
    solar_system_.init(planet_def.radius);
    solar_system_time_ = 0.0;

    // ── Coordinate frame manager initialization ───────────────────────
    // Set up hierarchical frame transforms for inter-planetary travel.
    // Player starts on planet surface → Planet frame.
    frame_manager_.init();
    active_frame_ = CoordinateFrame::Planet;
    active_body_index_ = 1;  // Voxov planet
    active_frame_label_ = "Planet";
    frame_transition_cooldown_ = 0.0;

    // ── Atmosphere initialization ────────────────────────────────────────
    // Rayleigh + Mie scattering for sky color and aerial perspective.
    // Keep the atmosphere in physical meters. This remains stable when the
    // local terrain streamer later becomes one body in a multi-body universe.
    {
        AtmosphereParams atm_params = compact_planet_atmosphere(
            planet_def.radius, kPlayablePlanetConfig.atmosphere_height_m);
        atm_params.sun_direction = solar_system_.sun_direction_from(
            solar_system_.body_position(active_body_index_));
        atmosphere_.init(atm_params);
        atmosphere_enabled_ = kPlayablePlanetConfig.atmosphere_enabled;
    }

    spdlog::info("Engine init: block planet r={:.0f}m, shells={}, fly=OFF",
               planet_def.radius,
               block_world_.shell_count());
    // ── Flight vehicle spawn ──────────────────────────────────────────────
    // Spawn the vehicle on the planet surface near the player, with
    // initial forward direction pointing east (tangent to sphere).
    if (kPlayablePlanetConfig.flight_vehicle_enabled) {
        VehicleConfig vcfg{};
        vcfg.mass = 1500.0;
        vcfg.wing_area = 25.0;
        vcfg.drag_coefficient = 0.025;
        vcfg.lift_coefficient = 0.7;
        vcfg.max_thrust = 60000.0;
        vcfg.fuel_capacity = 200.0;
        vcfg.fuel_consumption = 0.08;
        flight_vehicle_.init(vcfg);

        // Position: on the surface at the player's location offset by +3m radial.
        const glm::dvec3 surface_normal = glm::normalize(
            glm::dvec3(local_player.transform.position));
        const double surface_r =
            block_world_.surface_radial_distance(surface_normal);
        const glm::dvec3 vehicle_pos = surface_normal * (surface_r + 3.0);

        // Compute tangent directions for orientation at spawn.
        glm::dvec3 world_ref(0.0, 1.0, 0.0);
        if (std::abs(glm::dot(surface_normal, world_ref)) > 0.99)
            world_ref = glm::dvec3(0.0, 0.0, 1.0);
        const glm::dvec3 east = glm::normalize(glm::cross(world_ref, surface_normal));
        const glm::dvec3 north = glm::normalize(glm::cross(surface_normal, east));

        // Build quaternion from local tangent frame: up = surface_normal,
        // forward = north. Column 0 must be up x forward for a proper
        // (det +1) rotation; (east, up, north) would be a reflection.
        const glm::dmat3 rot(glm::cross(surface_normal, north),
                             surface_normal, north);
        flight_vehicle_.state().position = vehicle_pos;
        flight_vehicle_.state().orientation = glm::quat_cast(rot);
        flight_vehicle_.state().forward = north;
        flight_vehicle_.state().up = surface_normal;
        flight_vehicle_.state().right = east;
        flight_vehicle_spawned_ = true;
    } else {
        flight_vehicle_spawned_ = false;
    }

    spdlog::info("Player spawn: ({:.1f}, {:.1f}, {:.1f}), terrain_h={}, z_far={:.0f}",
               local_player.transform.position.x,
               local_player.transform.position.y,
               local_player.transform.position.z,
               block_world_.terrain_height_at(
                   glm::normalize(glm::dvec3(local_player.transform.position))),
               camera.z_far);

  // Initialize camera-relative snap origin at player spawn position.
  camera_snap_origin_ = glm::dvec3(local_player.transform.position);
  snap_origin_dirty_ = true;
  rebuild_global_planet_surface();
  if (!flat_world_mode_) {
    load_persistent_game();
  }
  update_first_person_camera(local_player, camera);

  if (!renderer.init(RendererCreateInfo{
      .backend = runtime_options.render_backend,
  })) {
    std::fprintf(stderr, "Engine init failed: renderer init failed\n");
    physics.shutdown();
    return false;
  }
  renderer.upload_scene(scene);
  renderer.update_dynamic_meshes(scene.debug_world, scene.debug_screen);
  return true;
}

EngineConnectResult Engine::connect(const char *host, uint16_t port) {
  if (!net_client_.is_initialized() && !net_client_.init()) {
    spdlog::error("NetClient init failed; cannot connect to {}:{}",
                  host ? host : "(null)", port);
    return EngineConnectResult::NetworkInitFailed;
  }
  if (!net_client_.connect(host, port)) {
    spdlog::error("NetClient connect failed to {}:{}",
                  host ? host : "(null)", port);
    return EngineConnectResult::ConnectFailed;
  }
  NetChunkInterest interest{};
  interest.body_id = static_cast<uint32_t>(active_body_index_);
  interest.radius = 2;
  net_client_.set_chunk_interest(interest);
  return EngineConnectResult::Connected;
}

void Engine::start_local_server(uint16_t port, bool loopback_only) {
  if (local_server_running_ && local_server_loopback_ == loopback_only) {
    return;
  }
  if (local_server_running_) {
    local_server_.shutdown();
    local_server_running_ = false;
  }
  if (!local_server_.init(port, loopback_only)) {
    spdlog::error("Failed to start {} server on {}",
                  loopback_only ? "local-only" : "LAN", port);
    return;
  }
  local_server_loopback_ = loopback_only;
  local_server_running_ = true;
}

void Engine::stop_client_session() {
  net_client_.disconnect();
  local_player.network_id = 1;
}

void Engine::shutdown() {
  terrain_stream_settled_ = false;
  ++terrain_job_epoch_;
  chunk_jobs_.shutdown();
  {
    std::lock_guard<std::mutex> lock(completed_chunks_mutex_);
    completed_chunk_jobs_.clear();
  }
  pending_chunk_jobs_.clear();
  (void)save_persistent_game();
  lan_discovery_.stop();
  if (local_server_running_) {
    local_server_.shutdown();
    local_server_running_ = false;
  }
  net_client_.disconnect();
  net_client_.shutdown();
  renderer.shutdown();
  physics.shutdown();
}

bool Engine::capture_screenshot(const char *filepath, int width, int height) {
  return renderer.capture_screenshot(filepath, width, height);
}

void Engine::tick(double frame_dt,
                  EngineInputFrame input_frame,
                  const RenderSurface &surface) {
  const PerfClock::time_point frame_cpu_start = PerfClock::now();
  const FixedStep &fixed = game_session.fixed_step();
  if (local_server_running_) {
    local_server_.pump();
  }
  net_client_.pump();
  if (net_client_.local_player_id() != 0) {
    local_player.network_id = net_client_.local_player_id();
  }
  last_frame_dt = frame_dt;
  event_bus_.enqueue_frame(FrameStartedEvent{
      .frame = frame_index,
      .dt = static_cast<float>(frame_dt),
      .alpha = static_cast<float>(
          std::clamp(fixed.accumulator / fixed.fixed_dt, 0.0, 1.0)),
  });

  if (loading_active_) {
    // Clamp dt so a cold-start frame hitch does not skip past the intro.
    const float clamped_dt = static_cast<float>(std::clamp(frame_dt, 0.0, 0.05));
    loading_elapsed_ += clamped_dt;
    if (!loading_preview_) {
      const bool open_editor = title_character_clicked_;
      const bool start_pressed =
          title_play_clicked_ ||
          input_frame.primary.jump_pressed ||
          input_frame.primary.menu_select_pressed;
      title_play_clicked_ = false;
      title_character_clicked_ = false;
      if (title_state_ == TitleCardState::Loading) {
        if (loading_elapsed_ >= loading_duration_) {
          title_state_ = TitleCardState::Ready;
        }
      } else if (title_state_ == TitleCardState::Ready) {
        if (open_editor) {
          title_state_ = TitleCardState::Off;
          loading_active_ = false;
          open_character_editor();
        } else if (start_pressed) {
          title_state_ = TitleCardState::FadingOut;
          title_fade_elapsed_ = 0.0f;
        }
      } else if (title_state_ == TitleCardState::FadingOut) {
        title_fade_elapsed_ += clamped_dt;
        if (title_fade_elapsed_ >= 0.45f) {
          title_state_ = TitleCardState::Off;
          loading_active_ = false;
        }
      }
    }
  }

  if (character_editor_open_) {
    const float dt = static_cast<float>(std::clamp(frame_dt, 0.0, 0.05));
    editor_anim_phase_ += dt * (editor_pose_mode_ == 2 ? 9.0f : (editor_pose_mode_ == 1 ? 5.5f : 2.2f));
    if (editor_auto_spin_) {
      editor_yaw_deg_ += dt * 32.0f;
      if (editor_yaw_deg_ >= 360.0f) editor_yaw_deg_ -= 360.0f;
    }
    if (input_frame.primary.menu_toggle_pressed) {
      close_character_editor_and_save();
    }
  }

  InputState gameplay_input = input_frame.primary;
  apply_session_input(gameplay_input, surface);

  apply_sky_navigation_assist(gameplay_input, frame_dt);
  touch_controls_visible_ = input_frame.touch_mode;
  last_touch_run_active_ = input_frame.primary.sprint_held;
  last_touch_crouch_active_ = input_frame.primary.crouch_held;

  PlayerControllerSystem::update_camera_rig(
      local_player, gameplay_input, input_frame.touch_mode,
      static_cast<float>(frame_dt));

  ProfilingSnapshot profiling_sample{};
  simulate_frame(gameplay_input, input_frame, frame_dt, profiling_sample);

  const double camera_altitude = update_camera(frame_dt, surface);

  // gameplay_input has clicks cleared while a menu or sky navigation is open.
  update_block_interaction(gameplay_input);
  flush_pending_save(frame_dt);

  // ── Camera-relative rendering origin ─────────────────────────────────
  // Every retained mesh owns the double-precision origin used to build its
  // float vertices. The camera can therefore rebase every frame without
  // invalidating chunks or causing a visible streaming reset.
  {
    const glm::dvec3 cam_pos = glm::dvec3(camera.transform.position);
    camera_snap_origin_ = cam_pos;
  }
  // Camera origin must be the snap origin so the GPU shader can compute
  // correct camera-relative positions for lighting.
  scene.camera_origin.world_origin = camera_snap_origin_;

  // Periodic frame summary for headless/automated diagnosis. Enable with
  // SPDLOG_LEVEL=debug.
  if (frame_index % 120 == 0 && spdlog::should_log(spdlog::level::debug)) {
    spdlog::debug(
        "Frame {} | cam=({:.0f},{:.0f},{:.0f}) pitch={:.0f} yaw={:.0f} "
        "alt={:.0f}m | grounded={} vel={:.1f}m/s | fps={:.0f} dt={:.1f}ms | "
        "draws={} verts={} tris={} | lod={}/{}/{}/{} chunks={} opaques={} | "
        "gen={:.1f} mesh={:.1f} upload={:.1f}ms",
        frame_index, camera.transform.position.x, camera.transform.position.y,
        camera.transform.position.z, local_player.camera_rig.pitch,
        local_player.camera_rig.yaw,
        glm::length(local_player.transform.position) -
            block_world_.planet().radius,
        local_player.controller.grounded,
        glm::length(local_player.controller.velocity), render_stats.fps,
        render_stats.frame_ms, render_stats.draw_call_count,
        render_stats.total_vertices, render_stats.total_indices / 3,
        render_stats.lod_chunk_count[0], render_stats.lod_chunk_count[1],
        render_stats.lod_chunk_count[2], render_stats.lod_chunk_count[3],
        block_world_.chunk_count(), scene.opaque_meshes.size(),
        render_stats.chunk_gen_ms, render_stats.mesh_build_ms,
        render_stats.gpu_upload_ms);
  }

  const TerrainStreamTimings terrain_timings =
      stream_block_terrain(camera_altitude, surface);

  rebuild_wireframe_overlays();

  update_solar_system(frame_dt);

  update_coordinate_frames(frame_dt);

  append_celestial_meshes(surface);
  if (!piloting_ship_ && !debug_fly_mode_ && local_player.controller.grounded) {
    const float speed = glm::length(local_player.controller.velocity);
    if (speed > 1.25f) {
      footstep_sfx_timer_ += frame_dt;
      const double interval = (speed > 7.0f) ? 0.28 : 0.42;
      if (footstep_sfx_timer_ >= interval) {
        footstep_sfx_timer_ = 0.0;
        VoxelMaterial gmat = VoxelMaterial::Grass;
        if (flat_world_mode_) {
          const int32_t gx = static_cast<int32_t>(std::floor(local_player.transform.position.x));
          const int32_t gy = std::clamp(static_cast<int32_t>(std::floor(local_player.transform.position.y - 0.35f)), 0, VoxelChunk::CHUNK_Y - 1);
          const int32_t gz = static_cast<int32_t>(std::floor(local_player.transform.position.z));
          const int32_t cx = floor_div_i32(gx, VoxelChunk::CHUNK_X);
          const int32_t cz = floor_div_i32(gz, VoxelChunk::CHUNK_Z);
          const auto it = flat_chunks_.find(flat_chunk_key(cx, cz));
          if (it != flat_chunks_.end()) {
            gmat = it->second.material(gx - cx * VoxelChunk::CHUNK_X, gy, gz - cz * VoxelChunk::CHUNK_Z);
          }
        } else {
          const glm::dvec3 pos(local_player.transform.position);
          const glm::dvec3 up = glm::normalize(pos - block_world_.planet().center);
          const BlockAddress ground_addr = block_world_.address_from_world(pos - up * 0.35);
          const VoxelChunk *gc = block_world_.find_chunk(BlockAddress{
              ground_addr.sector, ground_addr.shell, ground_addr.chunk, glm::ivec3(0)});
          if (gc != nullptr) {
            gmat = gc->material(ground_addr.block.x, ground_addr.block.y, ground_addr.block.z);
          }
        }
        pending_footstep_material_sfx_ =
            (gmat == VoxelMaterial::Air) ? static_cast<uint8_t>(VoxelMaterial::Grass)
                                         : static_cast<uint8_t>(gmat);
      }
    } else {
      footstep_sfx_timer_ = 0.35;
    }
  }
  particles_.step(static_cast<float>(frame_dt));
  if (particles_.active_count() > 0) {
    RenderMesh particle_mesh{};
    particle_mesh.mesh_id = 0;
    particle_mesh.world_origin = scene.camera_origin.world_origin;
    particle_mesh.double_sided = true;
    particles_.append_to_mesh(particle_mesh, camera.transform.position);
    if (!particle_mesh.vertices.empty()) {
      scene.opaque_meshes.push_back(std::move(particle_mesh));
    }
  }

  // ── Frame profiler: time GPU upload (buffer creation/update) ──
  const PerfClock::time_point gpu_upload_start = PerfClock::now();
  renderer.upload_scene(scene);
  const double gpu_upload_ms = elapsed_ms(gpu_upload_start, PerfClock::now());

  update_render_stats(profiling_sample, terrain_timings, gpu_upload_ms);

  const SkinnedModel *active_player_model =
      player_skinned_model_.loaded() ? &player_skinned_model_ : nullptr;
  const CharacterDesign *active_custom =
      (use_custom_character_ ||
       session_state_.selected_character == GuiMenu::Character::Custom)
          ? &custom_character_
          : nullptr;
  if (character_editor_open_) {
    scene.debug_world = RenderMesh{};
    append_character_editor_mesh(scene.debug_world);
  } else {
    scene.debug_world = build_local_player_debug_mesh(
        local_player, local_player_animation, session_state_.devhud_enabled,
        local_player.camera_rig.distance > 0.1f && !piloting_ship_,
        avatar_style_from_character(session_state_.selected_character),
        collision_world.has_planet_surface_collider(), active_player_model,
        active_custom);
  }
  append_target_outline(scene.debug_world);
  refresh_overlay_text();
  renderer.update_dynamic_meshes(scene.debug_world, scene.debug_screen);

  update_sky_color(camera_altitude);

  const RenderFrameContext ctx = build_render_context(frame_dt, surface);

  const PerfClock::time_point render_cpu_start = PerfClock::now();
  renderer.render_frame(ctx, render_stats, surface);

  const double render_cpu_ms = elapsed_ms(render_cpu_start, PerfClock::now());
  const double frame_cpu_ms = elapsed_ms(frame_cpu_start, PerfClock::now());
  render_stats.render_cpu_ms =
      smooth_metric(render_stats.render_cpu_ms, render_cpu_ms, 0.25);
  render_stats.cpu_ms = smooth_metric(render_stats.cpu_ms, frame_cpu_ms, 0.25);
}

void Engine::apply_session_input(InputState &gameplay_input,
                                 const RenderSurface &surface) {
  last_surface_ = surface;
  ui_cursor_pos_ = gameplay_input.cursor_position;
  ui_left_click_pressed_ = gameplay_input.ui_left_click_pressed;
  if (surface.width > 0 && surface.height > 0) {
    sky_navigation_cursor_ndc_ = glm::vec2(
        gameplay_input.cursor_position.x /
                static_cast<float>(surface.width) * 2.0f -
            1.0f,
        1.0f - gameplay_input.cursor_position.y /
                  static_cast<float>(surface.height) * 2.0f);
  }
  if (gameplay_input.sky_navigation_toggle_pressed &&
      session_state_.gameplay_started && !session_state_.menu_open) {
    sky_navigation_mode_ = !sky_navigation_mode_;
    sky_navigation_locked_ = false;
    last_hud_message_ = sky_navigation_mode_
        ? "Sky navigation ON — arrows select, ENTER locks"
        : "Sky navigation OFF";
  }

  if (gameplay_input.camera_toggle_pressed &&
      session_state_.gameplay_started && !session_state_.menu_open) {
    CameraRig &rig = local_player.camera_rig;
    third_person_camera_initialized_ = false;
    if (rig.distance > 0.0f) {
      third_person_distance_ = rig.distance;
      rig.distance = 0.0f;
      last_hud_message_ = "First-person view";
    } else {
      rig.distance = third_person_distance_;
      last_hud_message_ = "Third-person view — mouse wheel zooms";
    }
  }

  if (sky_navigation_mode_) {
    const int32_t body_count = solar_system_.body_count();
    auto valid_target = [&](int32_t index) {
      return index >= 0 && index < body_count &&
          (piloting_ship_
              ? has_terrain_runtime(index) &&
                    (index != active_body_index_ || sky_navigation_locked_)
              : is_sky_navigation_target(index, active_body_index_));
    };
    if (!valid_target(sky_navigation_target_index_)) {
      sky_navigation_locked_ = false;
      sky_navigation_target_index_ = -1;
      for (int32_t i = 0; i < body_count; ++i) {
        if (valid_target(i)) {
          sky_navigation_target_index_ = i;
          break;
        }
      }
    }

    if (!sky_navigation_locked_ && body_count > 0 && surface.width > 0 &&
        surface.height > 0) {
      // Sky destinations are selected by hovering their projected marker.
      // Keep the selection radius generous enough for a moving target while
      // still requiring the cursor to be meaningfully over a destination.
      const glm::mat4 vp = camera.projection(
                               static_cast<float>(surface.width) /
                               static_cast<float>(surface.height)) *
                           camera.view();
      const glm::dvec3 planet_orbit_pos =
          solar_system_.body_position(active_body_index_);
      constexpr float kSelectionRadius = 0.14f;
      float best_distance_sq = kSelectionRadius * kSelectionRadius;
      int32_t hovered_target = -1;

      for (int32_t i = 0; i < body_count; ++i) {
        if (!valid_target(i)) continue;
        const CelestialBody &body =
            solar_system_.bodies()[static_cast<size_t>(i)];
        const glm::dvec3 body_world = body.position - planet_orbit_pos;
        glm::vec4 clip = vp * glm::vec4(glm::vec3(body_world), 1.0f);
        if (clip.w <= 0.0f) continue;
        const glm::vec2 marker(clip.x / clip.w, clip.y / clip.w);
        if (marker.x < -1.0f || marker.x > 1.0f || marker.y < -1.0f ||
            marker.y > 1.0f) {
          continue;
        }
        const glm::vec2 delta = marker - sky_navigation_cursor_ndc_;
        const float distance_sq = glm::dot(delta, delta);
        if (distance_sq < best_distance_sq) {
          best_distance_sq = distance_sq;
          hovered_target = i;
        }
      }
      if (hovered_target >= 0) {
        sky_navigation_target_index_ = hovered_target;
      }
    }

    if (gameplay_input.sky_navigation_lock_pressed &&
        valid_target(sky_navigation_target_index_)) {
      sky_navigation_locked_ = !sky_navigation_locked_;
      if (sky_navigation_locked_) {
        expedition_mission_.on_course_locked(sky_navigation_target_index_);
        (void)save_persistent_game();
      }
      last_hud_message_ = sky_navigation_locked_
          ? "Navigation locked"
          : "Navigation unlocked";
    }

    // Enter belongs to the sky selector while it is open. Cursor movement is
    // intentionally not forwarded to first-person camera look.
    disable_gameplay_actions(gameplay_input);
    gameplay_input.look_delta = glm::vec2(0.0f);
  }

  if (gameplay_input.debug_freeze_toggle_pressed) {
    debug_fly_mode_ = !debug_fly_mode_;
    local_player.locomotion.vertical_velocity = 0.0f;
    local_player.controller.velocity = glm::vec3(0.0f);
    last_hud_message_ = debug_fly_mode_ ? "Fly mode ON" : "Fly mode OFF";
  }
  if (gameplay_input.debug_reconcile_toggle_pressed) {
    const uint8_t next_idx = (static_cast<uint8_t>(vegetation_style_) + 1u) %
        static_cast<uint8_t>(vegetation::VegetationStyle::Count);
    vegetation_style_ = static_cast<vegetation::VegetationStyle>(next_idx);
    snap_origin_dirty_ = true;
    last_hud_message_ = std::string("Vegetation (F5): ") +
        vegetation::vegetation_style_name(vegetation_style_);
  }
  if (session_state_.menu_open || !session_state_.gameplay_started ||
      loading_active_ || character_editor_open_) {
    disable_gameplay_actions(gameplay_input);
    gameplay_input.look_delta = glm::vec2(0.0f);
  }
  if (gameplay_input.hotbar_slot_pressed >= 0 &&
      static_cast<size_t>(gameplay_input.hotbar_slot_pressed) <
          kBlockHotbarSize) {
    hotbar_slot_ = static_cast<size_t>(gameplay_input.hotbar_slot_pressed);
    last_hud_message_ =
        std::string("Placing ") + kBlockHotbar[hotbar_slot_].label;
  }
  if (!session_state_.menu_open && !sky_navigation_mode_ &&
      std::abs(gameplay_input.scroll_y) > 0.01f) {
    const int step = gameplay_input.scroll_y > 0.0f ? -1 : 1;
    const int count = static_cast<int>(kBlockHotbarSize);
    hotbar_slot_ = static_cast<size_t>(
        (static_cast<int>(hotbar_slot_) + step + count) % count);
    last_hud_message_ =
        std::string("Placing ") + kBlockHotbar[hotbar_slot_].label;
  }
}

void Engine::apply_sky_navigation_assist(InputState &gameplay_input,
                                         double frame_dt) {
  // Aboard a ship, navigation drives its thrusters in update_ship_controls.
  // The player-only assist must never teleport the pilot away from the hull.
  if (piloting_ship_) return;
  // Holding W after locking a destination engages a readable flight assist:
  // the camera slews onto the dashed route, propulsion follows that route,
  // and arrival hands control to the destination's resident terrain runtime.
  // Releasing W returns control to the normal flight input.
  if (sky_navigation_mode_ && sky_navigation_locked_ &&
      gameplay_input.key_w &&
      sky_navigation_target_index_ >= 0 &&
      sky_navigation_target_index_ < solar_system_.body_count()) {
    const glm::dvec3 active_origin =
        solar_system_.body_position(active_body_index_);
    const CelestialBody &target = solar_system_.bodies()[static_cast<size_t>(
        sky_navigation_target_index_)];
    const glm::dvec3 target_local = target.position - active_origin;
    const glm::dvec3 to_target = target_local -
        glm::dvec3(local_player.transform.position);
    const double distance = glm::length(to_target);

    if (distance <= target.orbital.radius + 4.0 &&
        has_terrain_runtime(sky_navigation_target_index_)) {
      const glm::dvec3 approach = glm::length(glm::dvec3(
          local_player.transform.position) - target_local) > 1.0e-6
          ? glm::normalize(glm::dvec3(local_player.transform.position) -
                           target_local)
          : glm::dvec3(1.0, 0.0, 0.0);
      switch_active_planet(sky_navigation_target_index_);
      local_player.transform.position = glm::vec3(
          approach * block_world_.surface_radial_distance(approach) +
          approach * 2.0);
      local_player.controller.velocity = glm::vec3(0.0f);
      local_player.controller.grounded = true;
      local_player.flight = PlayerFlightState{};
      debug_fly_mode_ = false;
      sky_navigation_locked_ = false;
      expedition_mission_.on_landed(active_body_index_);
      (void)save_persistent_game();
      last_hud_message_ = "Landed on " + target.name;
    } else {
      debug_fly_mode_ = true;
      gameplay_input.move = glm::vec2(0.0f, 1.0f);
      gameplay_input.sprint_held = true;

      const glm::vec3 up = collision_world.planet_up_at(
          local_player.transform.position);
      const glm::vec3 north =
          player_surface_orientation::reference_forward(
              local_player.camera_rig, up);
      const glm::vec3 east =
          player_surface_orientation::east_from_forward(north, up);
      const glm::vec3 direction = glm::normalize(glm::vec3(to_target));
      const float tangent_length = std::max(
          1.0e-5f, glm::length(direction - up * glm::dot(direction, up)));
      const float target_yaw = glm::degrees(std::atan2(
          glm::dot(direction, east), glm::dot(direction, north)));
      const float target_pitch = glm::degrees(std::atan2(
          glm::dot(direction, up), tangent_length));
      const float yaw_delta = std::remainder(
          target_yaw - local_player.camera_rig.yaw, 360.0f);
      const float steer = static_cast<float>(std::clamp(
          frame_dt * 5.0, 0.0, 1.0));
      local_player.camera_rig.yaw += yaw_delta * steer;
      local_player.camera_rig.pitch = glm::mix(
          local_player.camera_rig.pitch, target_pitch, steer);
    }
  }
}

double Engine::update_camera(double frame_dt, const RenderSurface &surface) {
  if (character_editor_open_) {
    // Frame the player avatar cleanly in the open left 58% of the screen.
    const glm::vec3 base = local_player.transform.position;
    const glm::vec3 up = flat_world_mode_
        ? glm::vec3(0.0f, 1.0f, 0.0f)
        : glm::normalize(base - glm::vec3(block_world_.planet().center));
    glm::vec3 fwd = local_player.transform.rotation * glm::vec3(0.0f, 0.0f, 1.0f);
    fwd -= up * glm::dot(fwd, up);
    if (glm::dot(fwd, fwd) < 0.001f) fwd = glm::vec3(0.0f, 0.0f, 1.0f);
    fwd = glm::normalize(fwd);
    const glm::vec3 right = glm::normalize(glm::cross(fwd, up));
    // Note: camera faces -fwd toward the player, so -right shifts the player
    // cleanly into the open left preview stage (clear of the right panel).
    const glm::vec3 target = base + up * 0.98f - right * 0.85f;
    camera.transform.position = base + up * 1.30f + fwd * 4.05f - right * 0.85f;
    camera.set_view_override(glm::lookAt(camera.transform.position, target, up));
    camera.fov_y_radians = glm::radians(42.0f);
    camera.z_near = 0.2f;
    camera.z_far = 512.0f;
  } else if (piloting_ship_) {
    update_ship_camera(frame_dt);
  } else {
    update_first_person_camera(local_player, local_player.transform.position,
                               camera, static_cast<float>(frame_dt));
  }

  // Preserve precision near blocks while allowing the whole compact planet
  // to fit in the frustum during debug flight.
  const double camera_altitude = std::max(
      0.0, glm::length(glm::dvec3(camera.transform.position) -
                       block_world_.planet().center) -
               block_world_.planet().radius);
  const float target_near = camera_altitude > 10'000.0
                                ? static_cast<float>(std::clamp(
                                      camera_altitude / 100'000.0,
                                      2.0, 100.0))
                                : 0.25f;
  const float target_far = static_cast<float>(std::max(
      512.0, std::min(block_world_.planet().radius * 12.0,
                      (block_world_.planet().radius + camera_altitude) * 4.0)));
  const float camera_ease = 1.0f - std::exp(
      -6.0f * static_cast<float>(std::clamp(frame_dt, 0.0, 0.1)));
  camera.z_near = glm::mix(camera.z_near, target_near, camera_ease);
  camera.z_far = target_far > camera.z_far
                     ? target_far
                     : glm::mix(camera.z_far, target_far, camera_ease);
  const float flight_speed = glm::length(local_player.controller.velocity);
  sky_navigation_aspect_ratio_ = static_cast<float>(surface.width) /
                                 static_cast<float>(std::max(1, surface.height));
  if (sky_navigation_mode_) {
    // Keep the star and distant planetary markers in the navigation frustum.
    camera.z_far = std::max(camera.z_far, 250'000'000.0f);
  }
  const float flight_fov_speed = std::max(
      1.0f, kPlayablePlanetConfig.debug_flight_sprint_max_mps);
  const float speed_fov = (debug_fly_mode_ || piloting_ship_)
                              ? std::clamp(flight_speed / flight_fov_speed,
                                           0.0f, 1.0f) * 12.0f
                              : 0.0f;
  camera.fov_y_radians = glm::mix(
      camera.fov_y_radians, glm::radians(70.0f + speed_fov), camera_ease);
  return camera_altitude;
}

void Engine::simulate_frame(InputState &gameplay_input,
                            EngineInputFrame &input_frame, double frame_dt,
                            ProfilingSnapshot &profiling_sample) {
  const FixedStep &fixed = game_session.fixed_step();
  // Toggle the vehicle engine once per frame. Inside the fixed step a frame
  // with two steps toggled it twice, silently cancelling the key press.
  if (flight_vehicle_spawned_ && gameplay_input.engine_toggle_pressed) {
    flight_vehicle_.state().engine_active =
        !flight_vehicle_.state().engine_active;
    last_hud_message_ = flight_vehicle_.state().engine_active
        ? "Vehicle engine ON" : "Vehicle engine OFF";
  }
  bool jump_consumed = false;
  const bool observation_capture =
      std::getenv("VOXOV_CAPTURE_ORBIT") != nullptr ||
      std::getenv("VOXOV_CAPTURE_FLIGHT") != nullptr;
  const RuntimeGameSessionCallbacks callbacks{
      .pump_server = [this]() {
        if (local_server_running_) {
          local_server_.pump();
        }
        net_client_.pump();
      },
      .simulate_step =
          [this, &gameplay_input, &jump_consumed, observation_capture,
           &input_frame,
           &profiling_sample](const RuntimeGameSessionStepContext &step) {
            local_player_prev_position = local_player.transform.position;
            InputState step_input = gameplay_input;
            if (jump_consumed) {
              step_input.jump_pressed = false;
            }

            PlayerCollisionDebug collision_debug{};
            {
              ScopedCPUTimer timer(profiling_sample.gameplay_cpu_ms);
              if (piloting_ship_) {
                step_ship(step.dt);
              } else if (observation_capture && debug_fly_mode_) {
                // Hold diagnostic views while terrain settles. Normal debug
                // flight intentionally descends under gravity without input.
                local_player.controller.velocity = glm::vec3(0.0f);
              } else {
                collision_debug = PlayerControllerSystem::simulate_fixed(
                    local_player, step_input, collision_world, step.dt,
                    debug_fly_mode_);
                if (!debug_fly_mode_) {
                  const BlockAddress feet_addr = block_world_.address_from_world(
                      glm::dvec3(local_player.transform.position));
                  const VoxelChunk *feet_chunk = block_world_.find_chunk(
                      BlockAddress{feet_addr.sector, feet_addr.shell,
                                   feet_addr.chunk, glm::ivec3(0)});
                  const bool feet_in_water =
                      feet_chunk != nullptr &&
                      feet_chunk->material(feet_addr.block.x, feet_addr.block.y,
                                           feet_addr.block.z) ==
                          VoxelMaterial::Water;
                  if (feet_in_water) {
                    const glm::vec3 up = glm::normalize(
                        local_player.transform.position -
                        glm::vec3(block_world_.planet().center));
                    const BlockAddress head_addr =
                        block_world_.address_from_world(
                            glm::dvec3(local_player.transform.position) +
                            glm::dvec3(up) * 1.1);
                    const VoxelChunk *head_chunk = block_world_.find_chunk(
                        BlockAddress{head_addr.sector, head_addr.shell,
                                     head_addr.chunk, glm::ivec3(0)});
                    const bool head_in_water =
                        head_chunk != nullptr &&
                        head_chunk->material(head_addr.block.x,
                                             head_addr.block.y,
                                             head_addr.block.z) ==
                            VoxelMaterial::Water;
                    const float submerged = head_in_water ? 1.0f : 0.55f;
                    PlayerControllerSystem::apply_fluid_buoyancy(
                        local_player, step_input, up, submerged,
                        static_cast<float>(step.dt));
                  }

                  if (ship_body_index_ == active_body_index_) {
                    const glm::dvec3 p_feet(local_player.transform.position);
                    const glm::dvec3 up = glm::normalize(
                        p_feet - block_world_.planet().center);
                    const glm::dvec3 p_chest = p_feet + up * 0.9;
                    if (spaceship_collides_world_point(ship_, p_feet) ||
                        spaceship_collides_world_point(ship_, p_chest)) {
                      const glm::vec3 push = local_player.transform.position -
                                             glm::vec3(ship_.position);
                      const float push_len = glm::length(push);
                      const glm::vec3 push_dir =
                          (push_len > 1e-4f) ? (push / push_len)
                                             : glm::vec3(up);
                      local_player.transform.position =
                          local_player_prev_position;
                      const float vn =
                          glm::dot(local_player.controller.velocity, push_dir);
                      if (vn < 0.0f) {
                        local_player.controller.velocity -= push_dir * vn;
                      }
                    }
                  }
                }
              }
            }

            // ── Flight vehicle physics ──────────────────────────────────
            // Update vehicle state each fixed step with aerodynamic forces.
            // WHY in simulate_step: physics should run at fixed rate for
            // deterministic integration, independent of render framerate.
            if (flight_vehicle_spawned_ &&
                flight_vehicle_.state().engine_active) {
              // Throttle: Shift increases, Ctrl decreases.
              double throttle = flight_vehicle_.state().throttle;
              if (gameplay_input.sprint_held) {
                throttle = std::min(1.0, throttle + step.dt * 0.5);  // ramp up
              }
              if (gameplay_input.crouch_held) {
                throttle = std::max(0.0, throttle - step.dt * 0.5);  // ramp down
              }
              flight_vehicle_.set_throttle(throttle);

              // Flight controls: WASD for pitch/yaw, Q/E for roll.
              // W/S → pitch, A/D → yaw, Q/E → roll.
              constexpr double k_angular_rate = 2.0;  // rad/s at full input
              flight_vehicle_.apply_pitch(gameplay_input.move.y * k_angular_rate);
              flight_vehicle_.apply_yaw(gameplay_input.move.x * k_angular_rate);
              // Roll: Q (zoom_in) and E (interact key) for roll left/right.
              double roll_input = 0.0;
              if (gameplay_input.key_a) roll_input -= 0.5;  // A also rolls left
              if (gameplay_input.key_d) roll_input += 0.5;  // D also rolls right
              flight_vehicle_.apply_roll(roll_input * k_angular_rate);

              // Compute gravity toward planet centre.
              const glm::dvec3 vpos = flight_vehicle_.state().position;
              const double dist_from_center = glm::length(vpos);
              const glm::dvec3 grav_dir = (dist_from_center > 1e-6)
                  ? -glm::normalize(vpos) : glm::dvec3(0.0, -1.0, 0.0);
              // Gravity scales with inverse square of distance from planet centre.
              const double planet_radius = block_world_.planet().radius;
              constexpr double k_surface_gravity = 9.81;
              const double grav_mag = k_surface_gravity *
                  (planet_radius / dist_from_center) *
                  (planet_radius / dist_from_center);
              const glm::dvec3 gravity = grav_dir * grav_mag;

              // Air density: exponential decay with altitude.
              // Scale height H ≈ 20m for our small 500m planet.
              const double altitude = dist_from_center - planet_radius;
              constexpr double k_sea_level_density = 1.225;  // kg/m³ at surface
              constexpr double k_scale_height = 8'000.0;      // m
              const double air_density = (altitude > 0.0)
                  ? k_sea_level_density * std::exp(-altitude / k_scale_height)
                  : k_sea_level_density;

              flight_vehicle_.update(step.dt, air_density, gravity);
            }
            {
              ScopedCPUTimer timer(profiling_sample.animation_cpu_ms);
              sync_local_animation_runtime(local_player, local_player_animation,
                                           step.dt);
              enqueue_animation_runtime_events(event_bus_, local_player,
                                               local_player_animation);
              local_player_animation.clear_events();
            }
            jump_consumed = jump_consumed || input_frame.primary.jump_pressed;
            {
              ScopedCPUTimer timer(profiling_sample.physics_cpu_ms);
              physics.step(step.dt);
            }
            if (collision_debug.had_collision) {
              event_bus_.enqueue_fixed(CollisionEvent{
                  .entity_a = local_player.network_id,
                  .entity_b = 0,
                  .point = local_player.transform.position,
                  .normal = collision_debug.contact_normal,
                  .impulse = collision_debug.penetration_correction,
              });
            }
            {
              ScopedCPUTimer timer(
                  profiling_sample.fixed_event_drain_cpu_ms);
              event_bus_.drain_fixed(EventContext{
                  .phase = EventPhase::Fixed,
                  .tick = step.tick,
                  .frame = frame_index,
                  .dt = step.dt,
              });
            }
            sync_network_state(static_cast<uint32_t>(step.tick), step_input);
          }};
  game_session.advance(frame_dt, callbacks);

  const RuntimeSessionSnapshot snapshot = session_snapshot();
  if (snapshot.connection_state != last_net_connection_state_) {
    if (snapshot.connection_state == NetClientConnectionState::Connected) {
      event_bus_.enqueue_frame(NetworkClientConnectedEvent{.client_id = 0});
    } else if (snapshot.connection_state ==
               NetClientConnectionState::Disconnected) {
      event_bus_.enqueue_frame(NetworkClientDisconnectedEvent{
          .client_id = 0,
          .reason = 0,
      });
    }
    last_net_connection_state_ = snapshot.connection_state;
  }

  input_frame.primary.jump_pressed = false;
  input_frame.primary.interact_pressed = false;

  const float alpha = static_cast<float>(
      std::clamp(fixed.accumulator / fixed.fixed_dt, 0.0, 1.0));
  {
    ScopedCPUTimer timer(profiling_sample.frame_event_drain_cpu_ms);
    event_bus_.drain_frame(EventContext{
        .phase = EventPhase::Frame,
        .tick = fixed.tick,
        .frame = frame_index,
        .dt = static_cast<float>(frame_dt),
        .alpha = alpha,
    });
  }
}

void Engine::rebuild_flat_collision_world() {
  std::vector<VoxelCollisionChunk> col_chunks;
  col_chunks.reserve(flat_chunks_.size());
  for (const auto &[key, chunk] : flat_chunks_) {
    int32_t cx = 0;
    int32_t cz = 0;
    decode_flat_chunk_key(key, cx, cz);
    col_chunks.push_back(VoxelCollisionChunk{
        &chunk,
        cx * VoxelChunk::CHUNK_X,
        cz * VoxelChunk::CHUNK_Z,
    });
  }
  collision_world = VoxelCollisionWorld(std::move(col_chunks), 1.0f);
}

Engine::TerrainStreamTimings Engine::stream_flat_terrain() {
  TerrainStreamTimings timings{};
  constexpr int32_t kFlatRadius = 3;
  constexpr int kMaxGenPerFrame = 4;
  constexpr int kMaxMeshPerFrame = 4;

  const glm::dvec3 player_pos(local_player.transform.position);
  const int32_t px = static_cast<int32_t>(std::floor(player_pos.x));
  const int32_t pz = static_cast<int32_t>(std::floor(player_pos.z));
  const int32_t pcx = floor_div_i32(px, VoxelChunk::CHUNK_X);
  const int32_t pcz = floor_div_i32(pz, VoxelChunk::CHUNK_Z);

  const glm::dvec3 snap_delta = player_pos - camera_snap_origin_;
  const bool need_full_rebuild =
      snap_origin_dirty_ || glm::dot(snap_delta, snap_delta) > (128.0 * 128.0);
  if (need_full_rebuild) {
    camera_snap_origin_ = player_pos;
    snap_origin_dirty_ = false;
    scene.opaque_meshes.clear();
    for (const auto &[key, _] : flat_chunks_) {
      flat_dirty_chunks_.insert(key);
    }
  }
  scene.camera_origin.world_origin = camera_snap_origin_;

  bool collision_dirty = false;
  if (pcx != last_flat_chunk_x_ || pcz != last_flat_chunk_z_) {
    last_flat_chunk_x_ = pcx;
    last_flat_chunk_z_ = pcz;

    std::unordered_set<uint64_t> evicted_mesh_ids;
    for (auto it = flat_chunks_.begin(); it != flat_chunks_.end();) {
      int32_t cx = 0;
      int32_t cz = 0;
      decode_flat_chunk_key(it->first, cx, cz);
      if (std::abs(cx - pcx) > kFlatRadius || std::abs(cz - pcz) > kFlatRadius) {
        evicted_mesh_ids.insert(flat_terrain_mesh_id(cx, cz));
        evicted_mesh_ids.insert(vegetation::flat_mesh_id(cx, cz));
        flat_dirty_chunks_.erase(it->first);
        it = flat_chunks_.erase(it);
        collision_dirty = true;
      } else {
        ++it;
      }
    }
    if (!evicted_mesh_ids.empty()) {
      scene.opaque_meshes.erase(
          std::remove_if(scene.opaque_meshes.begin(), scene.opaque_meshes.end(),
                         [&evicted_mesh_ids](const RenderMesh &m) {
                           return evicted_mesh_ids.count(m.mesh_id) != 0;
                         }),
          scene.opaque_meshes.end());
    }
  }

  const PerfClock::time_point gen_start = PerfClock::now();
  struct PendingFlatGen {
    int32_t cx = 0;
    int32_t cz = 0;
    int32_t dist_sq = 0;
  };
  std::vector<PendingFlatGen> missing;
  for (int32_t dz = -kFlatRadius; dz <= kFlatRadius; ++dz) {
    for (int32_t dx = -kFlatRadius; dx <= kFlatRadius; ++dx) {
      const int32_t cx = pcx + dx;
      const int32_t cz = pcz + dz;
      if (flat_chunks_.find(flat_chunk_key(cx, cz)) == flat_chunks_.end()) {
        missing.push_back({cx, cz, dx * dx + dz * dz});
      }
    }
  }
  std::sort(missing.begin(), missing.end(),
            [](const PendingFlatGen &a, const PendingFlatGen &b) {
              return a.dist_sq < b.dist_sq;
            });
  const int gen_count = std::min<int>(static_cast<int>(missing.size()), kMaxGenPerFrame);
  for (int i = 0; i < gen_count; ++i) {
    const int32_t cx = missing[static_cast<size_t>(i)].cx;
    const int32_t cz = missing[static_cast<size_t>(i)].cz;
    const uint64_t key = flat_chunk_key(cx, cz);
    VoxelChunk &chunk = flat_chunks_[key];
    chunk.generate_heightmap_terrain_seeded(k_voxov_flat_world_seed, cx, cz);
    flat_dirty_chunks_.insert(key);
    for (const auto &[nx, nz] : std::array<std::pair<int32_t, int32_t>, 4>{
             {{cx - 1, cz}, {cx + 1, cz}, {cx, cz - 1}, {cx, cz + 1}}}) {
      const uint64_t nkey = flat_chunk_key(nx, nz);
      if (flat_chunks_.find(nkey) != flat_chunks_.end()) {
        flat_dirty_chunks_.insert(nkey);
      }
    }
    collision_dirty = true;
  }
  if (collision_dirty) {
    rebuild_flat_collision_world();
  }
  timings.chunk_gen_ms = elapsed_ms(gen_start, PerfClock::now());

  const PerfClock::time_point mesh_start = PerfClock::now();
  std::vector<PendingFlatGen> to_mesh;
  to_mesh.reserve(flat_dirty_chunks_.size());
  for (uint64_t key : flat_dirty_chunks_) {
    int32_t cx = 0;
    int32_t cz = 0;
    decode_flat_chunk_key(key, cx, cz);
    const int32_t dx = cx - pcx;
    const int32_t dz = cz - pcz;
    to_mesh.push_back({cx, cz, dx * dx + dz * dz});
  }
  std::sort(to_mesh.begin(), to_mesh.end(),
            [](const PendingFlatGen &a, const PendingFlatGen &b) {
              return a.dist_sq < b.dist_sq;
            });

  std::unordered_map<uint64_t, size_t> mesh_idx;
  mesh_idx.reserve(scene.opaque_meshes.size());
  for (size_t i = 0; i < scene.opaque_meshes.size(); ++i) {
    mesh_idx[scene.opaque_meshes[i].mesh_id] = i;
  }
  auto upsert = [&](RenderMesh &&m) {
    const auto it = mesh_idx.find(m.mesh_id);
    if (it != mesh_idx.end() && it->second < scene.opaque_meshes.size() &&
        scene.opaque_meshes[it->second].mesh_id == m.mesh_id) {
      scene.opaque_meshes[it->second] = std::move(m);
      return;
    }
    mesh_idx[m.mesh_id] = scene.opaque_meshes.size();
    scene.opaque_meshes.push_back(std::move(m));
  };

  auto world_solid_at = [this](int wx, int wy, int wz) -> bool {
    if (wy < 0 || wy >= VoxelChunk::CHUNK_Y) {
      return false;
    }
    const int32_t cx = floor_div_i32(wx, VoxelChunk::CHUNK_X);
    const int32_t cz = floor_div_i32(wz, VoxelChunk::CHUNK_Z);
    const auto it = flat_chunks_.find(flat_chunk_key(cx, cz));
    if (it == flat_chunks_.end()) {
      return false;
    }
    return it->second.solid(wx - cx * VoxelChunk::CHUNK_X, wy, wz - cz * VoxelChunk::CHUNK_Z);
  };

  const int mesh_limit = need_full_rebuild
                             ? static_cast<int>(to_mesh.size())
                             : std::min<int>(static_cast<int>(to_mesh.size()), kMaxMeshPerFrame);
  for (int i = 0; i < mesh_limit; ++i) {
    const int32_t cx = to_mesh[static_cast<size_t>(i)].cx;
    const int32_t cz = to_mesh[static_cast<size_t>(i)].cz;
    const uint64_t key = flat_chunk_key(cx, cz);
    flat_dirty_chunks_.erase(key);
    const auto cit = flat_chunks_.find(key);
    if (cit == flat_chunks_.end()) {
      continue;
    }
    const glm::dvec3 chunk_origin(
        static_cast<double>(cx * VoxelChunk::CHUNK_X),
        0.0,
        static_cast<double>(cz * VoxelChunk::CHUNK_Z));
    RenderMesh terrain = cit->second.build_binary_greedy_mesh(
        glm::vec3(camera_snap_origin_ - chunk_origin), 1.0f,
        cx * VoxelChunk::CHUNK_X, cz * VoxelChunk::CHUNK_Z, world_solid_at);
    terrain.mesh_id = flat_terrain_mesh_id(cx, cz);
    terrain.world_origin = camera_snap_origin_;
    upsert(std::move(terrain));

    RenderMesh veg = vegetation::build_flat_vegetation_mesh(
        cit->second, cx, cz, camera_snap_origin_, vegetation_style_,
        k_voxov_flat_world_seed);
    upsert(std::move(veg));
  }
  timings.mesh_build_ms = elapsed_ms(mesh_start, PerfClock::now());
  terrain_stream_settled_ = missing.empty() && flat_dirty_chunks_.empty();
  render_stats.streamed_chunk_count = static_cast<uint32_t>(flat_chunks_.size());
  return timings;
}

Engine::TerrainStreamTimings Engine::stream_block_terrain(
    double camera_altitude, const RenderSurface &surface) {
  if (flat_world_mode_) {
    return stream_flat_terrain();
  }
  // ── Block world chunk streaming ─────────────────────────────────────
  // Load surface chunks in a radius around the player using the cube-sphere
  // shell architecture (6 sectors, radial shells doubling horizontal res,
  // 16^3 chunks). This follows proven techniques from Bowerbyte Blocky Planet,
  // Jordan Peck Voxel Planet, Jacco's shell+slab approach, and the 2016
  // Dimitrijević et al. paper on cube map projections for planet terrain
  // (quadsphere to minimize distortion at 1m surface resolution).
  // New chunks generated+meshed budget-limited per frame. When player moves
  // to new chunk center or snap drifts, stale evicted and full set rebuilt.
  // WHY for playable: only near-player data can be loaded (full 2000km 1m
  // surface is ~10^13 blocks impossible); dy layers ensure the visible
  // terrain top (Grass) in the outer thin shell is meshed (not just deep stone).
  double chunk_gen_ms = 0.0;
  double mesh_build_ms = 0.0;
  const glm::dvec3 player_velocity(local_player.controller.velocity);
  const double stream_speed = glm::length(player_velocity);
  // A small planet brings the horizon into view quickly. Start the detailed
  // stream before the player reaches the old 32 m cutoff, with extra lead for
  // high-speed flight. This gives generation and meshing time to finish before
  // a chunk crosses the near-plane instead of relying on the coarse shell.
  const double stream_lead = std::clamp(
      16.0 + stream_speed * 0.75,
      16.0,
      block_world_.planet().radius * 1.5);
  const bool detailed_terrain_needed =
      camera_altitude <=
      kPlayablePlanetConfig.local_terrain_max_altitude_m + stream_lead;
  if (detailed_terrain_needed) {
    // Keep the recessed coarse globe behind the local voxel stream. Detailed
    // chunks own the visible silhouette when resident, while the fallback
    // prevents generation and eviction gaps from exposing the sky.
    const glm::dvec3 player_offset =
        glm::dvec3(local_player.transform.position) - block_world_.planet().center;
    const glm::dvec3 surface_direction = glm::dot(player_offset, player_offset) > 1.0e-9
                                             ? glm::normalize(player_offset)
                                             : glm::dvec3(1.0, 0.0, 0.0);
    const glm::dvec3 stream_anchor =
        block_world_.planet().center +
        surface_direction * block_world_.surface_radial_distance(surface_direction);
    const BlockAddress player_addr =
        block_world_.address_from_world(stream_anchor);
    const int32_t surface_shell = block_world_.shell_count() - 1;
    const int32_t chunk_radius = kSurfaceStreamRadiusChunks;

    // Hash the chunk center (incl. radial y) to detect player movement to a
    // new (x,z) column or crossing into a different radial chunk layer.
    uint64_t center_hash =
        (static_cast<uint64_t>(player_addr.chunk.x) << 32) ^
        (static_cast<uint64_t>(static_cast<uint32_t>(player_addr.chunk.z))) ^
        (static_cast<uint64_t>(static_cast<uint32_t>(player_addr.chunk.y)) << 16) ^
        (static_cast<uint64_t>(static_cast<uint8_t>(player_addr.sector)) << 48);
    const bool player_moved = (center_hash != last_chunk_center_hash_);
    if (!player_moved && !snap_origin_dirty_ && terrain_stream_settled_ &&
        pending_chunk_jobs_.empty()) {
      std::lock_guard<std::mutex> lock(completed_chunks_mutex_);
      if (completed_chunk_jobs_.empty()) {
        return {};
      }
    }

    // Predict ahead along the actual flight velocity. Detailed chunks are
    // requested around both the player and the future position, while a wider
    // guard band retains the old neighborhood until it is safely behind us.
    const double lookahead_seconds = std::clamp(
        0.35 + stream_speed /
                   std::max(64.0, block_world_.planet().radius * 4.0),
        0.35, 1.25);
    glm::dvec3 lookahead = player_velocity * lookahead_seconds;
    const double max_lookahead =
        std::min(192.0, block_world_.planet().radius * 1.5);
    const double lookahead_distance = glm::length(lookahead);
    if (lookahead_distance > max_lookahead) {
      lookahead *= max_lookahead / lookahead_distance;
    }
    const glm::dvec3 predicted_offset = player_offset + lookahead;
    const glm::dvec3 predicted_direction =
        glm::dot(predicted_offset, predicted_offset) > 1.0e-9
            ? glm::normalize(predicted_offset)
            : surface_direction;
    const glm::dvec3 predicted_anchor =
        block_world_.planet().center +
        predicted_direction *
            block_world_.surface_radial_distance(predicted_direction);
    const BlockAddress predicted_addr =
        block_world_.address_from_world(predicted_anchor);

    auto append_unique_chunks = [](
        std::vector<BlockAddress> &destination,
        const std::vector<BlockAddress> &source) {
      std::unordered_set<BlockAddress, BlockAddressHash> known(
          destination.begin(), destination.end());
      for (const BlockAddress &address : source) {
        if (known.insert(address).second) {
          destination.push_back(address);
        }
      }
    };

    // Collect desired chunks for the current and predicted surface positions,
    // including adjacent cube faces near sector edges.
    std::vector<BlockAddress> desired;
    block_world_.collect_stream_chunks(player_addr, surface_shell,
                                       chunk_radius, desired);
    std::vector<BlockAddress> predicted_desired;
    block_world_.collect_stream_chunks(predicted_addr, surface_shell,
                                       chunk_radius, predicted_desired);
    append_unique_chunks(desired, predicted_desired);

    std::vector<BlockAddress> resident;
    block_world_.collect_stream_chunks(player_addr, surface_shell,
                                       chunk_radius + 2, resident);
    std::vector<BlockAddress> predicted_resident;
    block_world_.collect_stream_chunks(predicted_addr, surface_shell,
                                       chunk_radius + 2,
                                       predicted_resident);
    append_unique_chunks(resident, predicted_resident);
    if (player_moved) {
      block_world_.evict_chunks_except(resident);
    }

    // Generate missing chunks nearest-first with a per-frame budget (Craft-style
    // streaming: show something quickly, fill the halo over subsequent frames).
    const PerfClock::time_point chunk_gen_start = PerfClock::now();
    auto chunk_dist_sq = [&](const BlockAddress &addr) -> double {
      const glm::dvec3 center =
          block_world_.world_from_address(chunk_address_key(addr));
      const glm::dvec3 current_delta = center - stream_anchor;
      const glm::dvec3 predicted_delta = center - predicted_anchor;
      return std::min(glm::dot(current_delta, current_delta) * 0.75,
                      glm::dot(predicted_delta, predicted_delta));
    };

    std::vector<BlockAddress> missing_chunks;
    missing_chunks.reserve(desired.size());
    for (const BlockAddress &addr : desired) {
      if (block_world_.find_chunk(addr) != nullptr) {
        continue;
      }
      missing_chunks.push_back(addr);
    }
    std::sort(missing_chunks.begin(), missing_chunks.end(),
              [&](const BlockAddress &a, const BlockAddress &b) {
                return chunk_dist_sq(a) < chunk_dist_sq(b);
              });

    std::vector<BlockAddress> new_chunks;
    new_chunks.reserve(missing_chunks.size());
    {
      std::vector<CompletedChunkJob> ready;
      {
        std::lock_guard<std::mutex> lock(completed_chunks_mutex_);
        ready.swap(completed_chunk_jobs_);
      }
      for (CompletedChunkJob &job : ready) {
        pending_chunk_jobs_.erase(job.addr);
        if (job.epoch != terrain_job_epoch_) {
          continue;
        }
        if (block_world_.find_chunk(job.addr) == nullptr) {
          block_world_.insert_generated_chunk(job.addr, std::move(job.chunk));
          new_chunks.push_back(job.addr);
        }
      }
    }

    const uint32_t active_generation_budget = std::min<uint32_t>(
        12u, chunk_generation_budget_ +
                 static_cast<uint32_t>(stream_speed / 96.0));
    uint32_t scheduled_count = 0;
    for (const BlockAddress &addr : missing_chunks) {
      if (scheduled_count >= active_generation_budget) {
        break;
      }
      BlockAddress key = addr;
      key.block = glm::ivec3(0);
      if (!pending_chunk_jobs_.insert(key).second) {
        continue;
      }
      const uint64_t job_epoch = terrain_job_epoch_;
      const int32_t cs = block_world_.config().chunk_size;
      chunk_jobs_.schedule([this, job_epoch, key, cs]() {
        VoxelChunk chunk(cs, cs, cs);
        block_world_.generate_chunk(key, chunk);
        std::lock_guard<std::mutex> lock(completed_chunks_mutex_);
        completed_chunk_jobs_.push_back(
            CompletedChunkJob{job_epoch, key, std::move(chunk)});
      });
      ++scheduled_count;
    }
    chunk_gen_ms = elapsed_ms(chunk_gen_start, PerfClock::now());

    // Full vertex rebuild only when the camera snap origin shifts (all stored
    // verts are offsets from snap). Player chunk changes are incremental:
    // evict far meshes and mesh the new halo — clearing everything on every
    // chunk step caused multi-second stalls and visible terrain holes.
    const bool need_full_rebuild = snap_origin_dirty_;
    // ── Frame profiler: time mesh building (face culling + greedy meshing) ──
    const PerfClock::time_point mesh_build_start = PerfClock::now();
    std::unordered_set<uint64_t> remesh_targets;
    if (!new_chunks.empty()) {
      collect_remesh_targets(block_world_, new_chunks, desired, remesh_targets);
    }

    std::unordered_map<uint64_t, size_t> opaque_mesh_index;
    opaque_mesh_index.reserve(scene.opaque_meshes.size());
    for (size_t idx = 0; idx < scene.opaque_meshes.size(); ++idx) {
      opaque_mesh_index[scene.opaque_meshes[idx].mesh_id] = idx;
    }
    auto mesh_in_scene = [&](uint64_t mid) -> bool {
      return opaque_mesh_index.find(mid) != opaque_mesh_index.end();
    };

    bool has_pending_meshes = false;
    for (const BlockAddress &addr : desired) {
      BlockAddress ck = addr;
      ck.block = glm::ivec3(0);
      if (block_world_.find_chunk(ck) == nullptr) {
        continue;
      }
      if (!mesh_in_scene(BlockWorld::chunk_mesh_id(ck))) {
        has_pending_meshes = true;
        break;
      }
      if (!mesh_in_scene(vegetation::mesh_id(ck))) {
        has_pending_meshes = true;
        break;
      }
    }

    if (player_moved || !remesh_targets.empty() || snap_origin_dirty_ ||
        has_pending_meshes) {
      if (need_full_rebuild) {
        scene.opaque_meshes.clear();
        opaque_mesh_index.clear();
        snap_origin_dirty_ = false;
      }
      if (player_moved) {
        last_chunk_center_hash_ = center_hash;
      }

      auto upsert_opaque_mesh = [&](RenderMesh &&mesh) {
        // Keep an empty mesh as a residency marker. Otherwise air-only radial
        // chunks look perpetually unmeshed and consume the mesh budget forever.
        const auto it = opaque_mesh_index.find(mesh.mesh_id);
        if (it != opaque_mesh_index.end() &&
            it->second < scene.opaque_meshes.size() &&
            scene.opaque_meshes[it->second].mesh_id == mesh.mesh_id) {
          scene.opaque_meshes[it->second] = std::move(mesh);
          return;
        }
        opaque_mesh_index[mesh.mesh_id] = scene.opaque_meshes.size();
        scene.opaque_meshes.push_back(std::move(mesh));
      };

      struct MeshWorkItem {
        BlockAddress chunk;
        double dist_sq = 0.0;
        ChunkLOD lod{};
      };
      std::vector<MeshWorkItem> mesh_work;
      mesh_work.reserve(desired.size());

      for (const BlockAddress &addr : desired) {
        BlockAddress ck = chunk_address_key(addr);
        const VoxelChunk *chunk = block_world_.find_chunk(ck);
        if (chunk == nullptr) {
          continue;
        }

        const glm::dvec3 chunk_center = block_world_.world_from_address(ck);
        const glm::dvec3 cam_pos = glm::dvec3(camera.transform.position);
        const float screen_h =
            std::max(1.0f, static_cast<float>(surface.height));
        const double chunk_ws =
            static_cast<double>(block_world_.config().chunk_size) *
            block_world_.config().block_size;
        const ChunkLOD clod = lod_system_.compute_lod(
            chunk_center, cam_pos, screen_h, chunk_ws);

        const uint64_t mid = BlockWorld::chunk_mesh_id(ck);
        bool is_new = false;
        for (const BlockAddress &nc : new_chunks) {
          if (chunk_address_key(nc) == ck) {
            is_new = true;
            break;
          }
        }

        const bool must_remesh =
            need_full_rebuild || is_new || !mesh_in_scene(mid) ||
            !mesh_in_scene(vegetation::mesh_id(ck)) ||
            remesh_targets.find(mid) != remesh_targets.end();
        if (!must_remesh) {
          continue;
        }

        MeshWorkItem item{};
        item.chunk = ck;
        item.dist_sq = chunk_dist_sq(ck);
        // Surface row at the player layer fills in first (visible shell top).
        if (ck.chunk.y == player_addr.chunk.y) {
          item.dist_sq *= 0.25;
        } else if (std::abs(ck.chunk.y - player_addr.chunk.y) == 1) {
          item.dist_sq *= 0.5;
        }
        item.lod = clod;
        mesh_work.push_back(item);
      }

      std::sort(mesh_work.begin(), mesh_work.end(),
                [](const MeshWorkItem &a, const MeshWorkItem &b) {
                  return a.dist_sq < b.dist_sq;
                });

      std::unordered_set<uint64_t> resident_ids;
      for (const BlockAddress &addr : resident) {
        const BlockAddress ck = chunk_address_key(addr);
        if (block_world_.find_chunk(ck) != nullptr) {
          resident_ids.insert(BlockWorld::chunk_mesh_id(ck));
          resident_ids.insert(vegetation::mesh_id(ck));
        }
      }
      uint32_t lod_distribution[4] = {0, 0, 0, 0};
      for (const BlockAddress &addr : desired) {
        BlockAddress ck = chunk_address_key(addr);
        if (block_world_.find_chunk(ck) == nullptr) {
          continue;
        }

        const glm::dvec3 chunk_center = block_world_.world_from_address(ck);
        const glm::dvec3 cam_pos = glm::dvec3(camera.transform.position);
        const float screen_h =
            std::max(1.0f, static_cast<float>(surface.height));
        const double chunk_ws =
            static_cast<double>(block_world_.config().chunk_size) *
            block_world_.config().block_size;
        const ChunkLOD clod = lod_system_.compute_lod(
            chunk_center, cam_pos, screen_h, chunk_ws);
        if (clod.level >= 0 && clod.level <= 3) {
          lod_distribution[clod.level]++;
        }
      }

      // Spread first-load mesh work across frames — meshing 90+ chunks on frame 0
      // blocked the main loop for 10+ seconds and stalled screenshot capture.
      // A hard per-frame budget is more important than filling the horizon in
      // one frame: startup spikes above 16.6 ms make a nominal 60 FPS game
      // feel broken, especially on tile-based mobile GPUs.
      const uint32_t active_mesh_budget = std::min<uint32_t>(
          10u, mesh_build_budget_ +
                   static_cast<uint32_t>(stream_speed / std::max(
                       1.0f,
                       kPlayablePlanetConfig.debug_flight_sprint_base_mps)));
      struct MeshBatchEntry {
        BlockAddress ck;
        const VoxelChunk *chunk = nullptr;
        int32_t lod_level = 0;
        RenderMesh terrain_mesh;
        RenderMesh grass_mesh;
      };
      std::vector<MeshBatchEntry> batch;
      batch.reserve(active_mesh_budget);
      for (const MeshWorkItem &item : mesh_work) {
        if (batch.size() >= active_mesh_budget) {
          break;
        }
        const VoxelChunk *chunk = block_world_.find_chunk(item.chunk);
        if (chunk != nullptr) {
          batch.push_back(MeshBatchEntry{
              item.chunk, chunk, item.lod.level, {}, {}});
        }
      }

      if (!batch.empty()) {
        for (size_t bi = 0; bi < batch.size(); ++bi) {
          chunk_jobs_.schedule([this, &batch, bi]() {
            MeshBatchEntry &entry = batch[bi];
            const BlockAddress &ck = entry.ck;
            const VoxelChunk *chunk = entry.chunk;
            auto solid_at = [this, &ck, chunk](const BlockAddress &na) -> bool {
              BlockAddress nk = na;
              nk.block = glm::ivec3(0);
              const VoxelChunk *nc =
                  (nk == ck) ? chunk : block_world_.find_chunk(nk);
              if (nc == nullptr) {
                // Neighbor chunks are streamed independently, but terrain
                // height is deterministic. Sample the missing column directly
                // so a mesh can cap a stream boundary cleanly.
                const int32_t gx =
                    nk.chunk.x * block_world_.config().chunk_size + na.block.x;
                const int32_t gz =
                    nk.chunk.z * block_world_.config().chunk_size + na.block.z;
                const int32_t layer =
                    nk.chunk.y * block_world_.config().chunk_size + na.block.y;
                const int32_t surface_height =
                    block_world_.terrain_height_at_face_uv(nk.sector, gx, gz);
                return layer <= surface_height;
              }
              return nc->solid(na.block.x, na.block.y, na.block.z);
            };

            const ChunkFaceVisibility vis = compute_chunk_face_visibility(*chunk);
            entry.terrain_mesh = block_world_.build_chunk_mesh(
                ck, *chunk, solid_at, camera_snap_origin_, entry.lod_level);
            if (vis.reach[3] != 0 &&
                vegetation_style_ != vegetation::VegetationStyle::Off) {
              entry.grass_mesh = vegetation::build_vegetation_mesh(
                  block_world_, ck, *chunk, camera_snap_origin_,
                  vegetation_style_, entry.lod_level);
            } else {
              entry.grass_mesh.mesh_id = vegetation::mesh_id(ck);
              entry.grass_mesh.material =
                  vegetation::kBillboardVegetationMaterial;
            }
          });
        }
        chunk_jobs_.wait_idle();
        for (MeshBatchEntry &entry : batch) {
          upsert_opaque_mesh(std::move(entry.terrain_mesh));
          upsert_opaque_mesh(std::move(entry.grass_mesh));
        }
      }

      // Save LOD distribution to render stats for HUD display.
      for (int i = 0; i < 4; ++i) {
        render_stats.lod_chunk_count[i] = lod_distribution[i];
      }

      // Evict meshes no longer in the desired set (player moved away).
      if (player_moved) {
        auto &meshes = scene.opaque_meshes;
        meshes.erase(
            std::remove_if(meshes.begin(), meshes.end(),
                           [&resident_ids](const RenderMesh &m) {
                             if (!is_streamed_terrain_mesh(m.mesh_id)) {
                               return false;
                             }
                             return resident_ids.find(m.mesh_id) ==
                                    resident_ids.end();
                           }),
            meshes.end());
      }
    }
    mesh_build_ms = elapsed_ms(mesh_build_start, PerfClock::now());
    terrain_stream_settled_ =
        !player_moved && !snap_origin_dirty_ && missing_chunks.empty() &&
        pending_chunk_jobs_.empty() && new_chunks.empty() &&
        remesh_targets.empty() && !has_pending_meshes;
  } else {
    terrain_stream_settled_ = false;
    // The complete global surface owns the view at altitude. Remove only
    // streamed chunk meshes; clearing the whole opaque scene caused a visible
    // one-frame hole and discarded unrelated stable meshes.
    block_world_.evict_chunks_except({});
    scene.opaque_meshes.erase(
        std::remove_if(scene.opaque_meshes.begin(), scene.opaque_meshes.end(),
                       [](const RenderMesh &mesh) {
                         return is_streamed_terrain_mesh(mesh.mesh_id);
                       }),
        scene.opaque_meshes.end());
    for (int i = 0; i < 4; ++i) {
      render_stats.lod_chunk_count[i] = 0;
    }
    snap_origin_dirty_ = false;
    last_chunk_center_hash_ = 0;
  }
  return TerrainStreamTimings{.chunk_gen_ms = chunk_gen_ms,
                              .mesh_build_ms = mesh_build_ms};
}

void Engine::rebuild_wireframe_overlays() {
  // Wireframe overlay — regenerate when dirty. Only show when devhud enabled.
  // WHY: the wireframe planet mesh (colored lines per cube face) overlays
  // the voxel terrain and creates confusing grid patterns. Disable for
  // normal gameplay; enable with F2 for debugging.
  if (wireframe_planet_dirty_) {
    wireframe_planet_mesh_ = build_wireframe_voxel_planet_mesh(
        wireframe_planet_, wireframe_planet_.chunks_per_face);
    wireframe_planet_dirty_ = false;
  }
  scene.wireframe_meshes.clear();
  if (session_state_.devhud_enabled) {
    scene.wireframe_meshes.push_back(wireframe_planet_mesh_);
  }
  if (kPlayablePlanetConfig.atmosphere_preview_enabled) {
    scene.wireframe_meshes.push_back(atmosphere_wireframe_mesh_);
  }
}

void Engine::update_solar_system(double frame_dt) {
  // ── Solar system update ──────────────────────────────────────────────
  // Advance orbital simulation with frame time and build celestial body
  // meshes BEFORE upload_scene so they are uploaded to GPU this frame.
  // WHY before upload: celestial meshes must reach the GPU for the
  // current frame's render; after would cause a 1-frame lag.
  solar_system_time_ += frame_dt;
  solar_system_.update(solar_system_time_);

  if (sky_navigation_mode_) {
    RenderMesh navigation_mesh{};
    const glm::dvec3 planet_orbit_pos =
        solar_system_.body_position(active_body_index_);
    const glm::dvec3 ring_right = glm::dvec3(camera.right());
    const glm::dvec3 ring_up = glm::dvec3(camera.up());
    const glm::dvec3 player_world =
        glm::dvec3(local_player.transform.position);

    for (int32_t i = 0; i < solar_system_.body_count(); ++i) {
      if (!is_sky_navigation_target(i, active_body_index_)) continue;
      const CelestialBody &body = solar_system_.bodies()[static_cast<size_t>(i)];
      const glm::dvec3 body_world = body.position - planet_orbit_pos;
      const double distance = glm::length(body_world - player_world);
      const double ring_radius = std::clamp(
          std::max(6.0, body.orbital.radius * 1.4),
          6.0, std::max(6.0, distance * 0.02));
      const bool selected = i == sky_navigation_target_index_;
      const glm::vec3 ring_color = sky_navigation_locked_ && selected
          ? glm::vec3(1.0f, 0.82f, 0.24f)
          : selected ? glm::vec3(0.35f, 1.0f, 0.88f)
                     : glm::vec3(0.55f, 0.78f, 0.92f);
      append_dashed_ring(
          navigation_mesh, body_world, ring_right, ring_up, ring_radius,
          solar_system_time_ * (selected ? 1.2 : 0.7) + i * 0.8,
          ring_color);
    }

    if (sky_navigation_locked_ &&
        sky_navigation_target_index_ >= 0 &&
        sky_navigation_target_index_ < solar_system_.body_count()) {
      const CelestialBody &target = solar_system_.bodies()[static_cast<size_t>(
          sky_navigation_target_index_)];
      const glm::dvec3 target_world = target.position - planet_orbit_pos;
      append_dashed_line(navigation_mesh, player_world, target_world,
                         glm::vec3(1.0f, 0.82f, 0.24f), 48);
    }

    navigation_mesh.mesh_id = 0;
    navigation_mesh.content_hash = frame_index + 1;
    scene.wireframe_meshes.push_back(std::move(navigation_mesh));
  }
}

void Engine::update_coordinate_frames(double frame_dt) {
  // ── Coordinate frame update ─────────────────────────────────────────
  // Sync frame transforms from solar system orbital positions.
  // Then determine active frame based on vehicle/player altitude.
  frame_manager_.update(solar_system_);

  // Detect active coordinate frame based on altitude.
  // Uses the flight vehicle position when spawned and altitude > 0,
  // otherwise uses player position.
  {
    frame_transition_cooldown_ =
        std::max(0.0, frame_transition_cooldown_ - frame_dt);

    // Determine altitude: use vehicle if in flight, else player position.
    // Planet radius is the block-world sphere radius.
    const double planet_radius = block_world_.planet().radius;
    double altitude = 0.0;
    glm::dvec3 entity_pos = glm::dvec3(0.0);
    const bool vehicle_active = flight_vehicle_spawned_ &&
        flight_vehicle_.state().engine_active;
    if (vehicle_active) {
      const auto& vs = flight_vehicle_.state();
      entity_pos = vs.position;
      altitude = glm::length(vs.position) - planet_radius;
    } else {
      entity_pos = glm::dvec3(local_player.transform.position);
      altitude = glm::length(entity_pos) - planet_radius;
    }

    // Atmosphere height from atmosphere params.
    const double atm_height =
        static_cast<double>(atmosphere_.params().atmosphere_height);

    // Compute desired frame.
    const CoordinateFrame desired_frame =
        frame_manager_.current_frame(altitude, atm_height);

    // Apply hysteresis: require cooldown to expire before frame transition.
    if (desired_frame != active_frame_ &&
        frame_transition_cooldown_ <= 0.0) {
      active_frame_ = desired_frame;
      frame_transition_cooldown_ = k_frame_transition_hysteresis;

      // Log frame transition for debugging.
      switch (active_frame_) {
        case CoordinateFrame::Planet:
          active_frame_label_ = "Planet";
          spdlog::info("Frame transition: Planet (altitude={:.1f}m, atm={:.1f}m)",
                       altitude, atm_height);
          break;
        case CoordinateFrame::Orbital:
          active_frame_label_ = "Orbital";
          spdlog::info("Frame transition: Orbital (altitude={:.1f}m, atm={:.1f}m)",
                       altitude, atm_height);
          break;
        case CoordinateFrame::Solar:
          active_frame_label_ = "Solar";
          spdlog::info("Frame transition: Solar (altitude={:.1f}m, atm={:.1f}m)",
                       altitude, atm_height);
          break;
        default:
          active_frame_label_ = "Local";
          break;
      }
    }

    // ── SOI detection for interplanetary travel ───────────────────────
    // Check if the vehicle/player is in another body's SOI.
    // Convert vehicle position to Solar (heliocentric) frame for SOI check.
    const glm::dvec3 solar_pos = frame_manager_.transform(
        entity_pos, active_frame_, CoordinateFrame::Solar, active_body_index_);
    const int32_t soi_body = frame_manager_.detect_soi(solar_pos, solar_system_);

    // SOI membership is advisory. Re-targeting active_body_index_ here used
    // to move the rendering origin to the new body while the player,
    // collision, and resident voxels stayed in the old body's frame (and
    // bodies without a terrain runtime, like Luna, have no voxels at all).
    // Body switches go through switch_active_planet(), which re-bases
    // everything atomically.
    if (soi_body != soi_body_index_) {
      soi_body_index_ = soi_body;
      if (soi_body >= 0) {
        spdlog::info("SOI: inside {} (body_index={})",
                     solar_system_.bodies()[static_cast<size_t>(soi_body)].name,
                     soi_body);
      }
    }

  }

  // Update sun direction from solar system into atmosphere.
  // WHY: the planet orbits the sun (planet at calculated position,
  // voxel world centred at origin).  We offset the solar-system
  // positions so the planet-centre stays at world (0,0,0) for
  // block-world compatibility, while the sun appears to move.
  {
    const glm::dvec3 planet_orbit_pos =
        solar_system_.body_position(active_body_index_);
    const glm::dvec3 cam_world = glm::dvec3(camera.transform.position);
    const glm::dvec3 sun_planet_centric = solar_system_.sun_position() - planet_orbit_pos;
    const glm::dvec3 sun_dir = glm::normalize(sun_planet_centric - cam_world);
    atmosphere_.set_sun_direction(sun_dir);
  }
}

void Engine::append_celestial_meshes(const RenderSurface &surface) {
  // ── Celestial body rendering ────────────────────────────────────────
  // Retain destination geometry while updating its orbital origin. Only the
  // star and other transient scene objects need to be replaced each frame.
  {
    // Celestial meshes are transient (mesh_id == 0). Remove by ownership,
    // not vector position: streamed chunks may have been appended after them.
    // Positional removal deleted fresh terrain and leaked old spheres.
    scene.opaque_meshes.erase(
        std::remove_if(scene.opaque_meshes.begin(), scene.opaque_meshes.end(),
                       [this](const RenderMesh &mesh) {
                         return mesh.mesh_id == 0 ||
                             (is_celestial_mesh_id(mesh.mesh_id) &&
                              ((mesh.mesh_id >> 16) & 0xffffu) ==
                                  static_cast<uint64_t>(active_body_index_));
                       }),
        scene.opaque_meshes.end());
    last_celestial_mesh_count_ = 0;
    if (flat_world_mode_) {
      return;
    }

    const float screen_height = static_cast<float>(std::max(1, surface.height));
    const int32_t globe_grid = planet_globe_subdivisions(
        block_world_.planet().radius,
        glm::distance(glm::dvec3(camera.transform.position), block_world_.planet().center),
        screen_height, camera.fov_y_radians, global_planet_subdivisions_);
    if (globe_grid != global_planet_subdivisions_) {
      rebuild_global_planet_surface(globe_grid);
    }
    // Keep the complete terrain globe resident at every altitude. Its radial
    // bias places it behind the detailed voxel surface, and it closes holes
    // while chunks are being generated or evicted.
    const auto planet_it = std::find_if(
        scene.opaque_meshes.begin(), scene.opaque_meshes.end(),
        [](const RenderMesh &mesh) {
          return mesh.mesh_id == kGlobalPlanetSurfaceMeshId;
        });
    if (planet_it == scene.opaque_meshes.end()) {
      scene.opaque_meshes.push_back(global_planet_surface_mesh_);
    }

    const glm::dvec3 planet_orbit_pos =
        solar_system_.body_position(active_body_index_);

    for (int32_t i = 0; i < solar_system_.body_count(); ++i) {
      const CelestialBody& body = solar_system_.bodies()[i];
      // Skip the active body — its detailed terrain runtime owns the local
      // surface silhouette after landing.
      if (i == active_body_index_) continue;

      const glm::dvec3 body_world = body.position - planet_orbit_pos;
      const float radius = static_cast<float>(body.orbital.radius);
      if (!body.is_star) {
        // Distant destinations use the same deterministic height source as
        // their landing runtime. Only the double-precision origin moves as
        // they orbit; retained GPU geometry is uploaded on a LOD change.
        int32_t &previous_grid = celestial_subdivisions_[i];
        const int32_t grid = planet_globe_subdivisions(
            body.orbital.radius,
            glm::distance(glm::dvec3(camera.transform.position), body_world),
            screen_height, camera.fov_y_radians, previous_grid);
        previous_grid = grid;
        const uint64_t mesh_id =
            (static_cast<uint64_t>(kCelestialMeshTag) << 32) |
            (static_cast<uint64_t>(i) << 16) | static_cast<uint64_t>(grid);
        const auto resident = std::find_if(
            scene.opaque_meshes.begin(), scene.opaque_meshes.end(),
            [i](const RenderMesh &mesh) {
              return is_celestial_mesh_id(mesh.mesh_id) &&
                  ((mesh.mesh_id >> 16) & 0xffffu) == static_cast<uint64_t>(i);
            });
        if (resident != scene.opaque_meshes.end()) {
          if (resident->mesh_id == mesh_id) {
            resident->world_origin = body_world;
            ++last_celestial_mesh_count_;
            continue;
          }
          scene.opaque_meshes.erase(resident);
        }
        auto &levels = globe_meshes_[i];
        auto it = levels.find(grid);
        if (it == levels.end()) {
          RenderMesh globe = build_compact_planet_surface_mesh(
              *world_for_body(i), grid,
              kPlayablePlanetConfig.global_surface_radial_bias_m);
          it = levels.emplace(grid, std::move(globe)).first;
        }
        RenderMesh globe = it->second;
        globe.mesh_id = mesh_id;
        globe.world_origin = body_world;
        scene.opaque_meshes.push_back(std::move(globe));
        ++last_celestial_mesh_count_;
        continue;
      }
      const uint64_t star_id = 0x5354415200000000ull + static_cast<uint64_t>(i);
      const auto star_it = std::find_if(
          scene.opaque_meshes.begin(), scene.opaque_meshes.end(),
          [star_id](const RenderMesh &mesh) { return mesh.mesh_id == star_id; });
      if (star_it != scene.opaque_meshes.end()) {
        star_it->world_origin = body_world;
      } else {
        RenderMesh sphere = build_debug_sphere_mesh(glm::vec3(0.0f), radius, body.color);
        sphere.mesh_id = star_id;
        sphere.world_origin = body_world;
        scene.opaque_meshes.push_back(std::move(sphere));
      }
      ++last_celestial_mesh_count_;
    }

    append_remote_player_meshes();
  }
}

void Engine::append_remote_player_meshes() {
  // Replicated clients use the same camera-relative coordinate path as
  // planetary terrain, preserving precision at two-million-metre radii.
  // Snapshot positions are the players' feet.
  const glm::dvec3 planet_center = block_world_.planet().center;
  const float dt = static_cast<float>(std::clamp(last_frame_dt, 0.0, 0.1));
  std::unordered_set<uint32_t> present;
  for (const auto &[player_id, state] : net_client_.player_states()) {
    if (player_id == 0 || player_id == net_client_.local_player_id()) {
      continue;
    }
    present.insert(player_id);
    RemoteAvatarState &avatar = remote_avatars_[player_id];
    update_remote_avatar(avatar, glm::dvec3(state.x, state.y, state.z),
                         glm::vec3(state.vx, state.vy, state.vz),
                         planet_center, dt);
    const SkeletonPose pose = SkeletalAnimator::sample_pose(
        static_cast<PlayerAnimState>(state.anim_state), state.anim_phase,
        state.anim_blend);
    RenderMesh player_mesh{};
    SkeletalAnimator::append_blocky_mesh(
        player_mesh, pose,
        camera_relative_position(avatar.feet, scene.camera_origin),
        remote_avatar_orientation(avatar, planet_center),
        player_color_from_network_id(player_id));
    player_mesh.mesh_id = 0;
    player_mesh.world_origin = scene.camera_origin.world_origin;
    scene.opaque_meshes.push_back(std::move(player_mesh));
  }
  std::erase_if(remote_avatars_, [&present](const auto &entry) {
    return present.count(entry.first) == 0;
  });
}

void Engine::update_render_stats(const ProfilingSnapshot &profiling_sample,
                                 const TerrainStreamTimings &terrain_timings,
                                 double gpu_upload_ms) {
  render_stats.frame_ms =
      smooth_metric(render_stats.frame_ms, last_frame_dt * 1000.0, 0.20);
  if (last_frame_dt > 0.0) {
    render_stats.fps = smooth_metric(render_stats.fps, 1.0 / last_frame_dt,
                                     0.20);
  }
  render_stats.fixed_cpu_ms = smooth_metric(
      render_stats.fixed_cpu_ms, game_session.fixed_cpu_ms(), 0.25);
  render_stats.fixed_steps = game_session.fixed_steps_last_frame();
  const NetDebugStats net_stats = net_client_.debug_stats();
  render_stats.net_connected = net_client_.is_connected();
  render_stats.net_local_player_id = net_client_.local_player_id();
  render_stats.net_remote_count =
      static_cast<uint32_t>(net_client_.player_states().size());
  render_stats.net_tx_packets_per_sec = net_stats.tx_packets_per_sec;
  render_stats.net_rx_packets_per_sec = net_stats.rx_packets_per_sec;
  render_stats.net_tx_bytes_per_sec = net_stats.tx_bytes_per_sec;
  render_stats.net_rx_bytes_per_sec = net_stats.rx_bytes_per_sec;
  render_stats.streamed_chunk_count =
      static_cast<uint32_t>(block_world_.chunk_count());
  render_stats.profiling.gameplay_cpu_ms = smooth_metric(
      render_stats.profiling.gameplay_cpu_ms, profiling_sample.gameplay_cpu_ms,
      0.25);
  render_stats.profiling.animation_cpu_ms =
      smooth_metric(render_stats.profiling.animation_cpu_ms,
                    profiling_sample.animation_cpu_ms, 0.25);
  render_stats.profiling.physics_cpu_ms = smooth_metric(
      render_stats.profiling.physics_cpu_ms, profiling_sample.physics_cpu_ms,
      0.25);
  render_stats.profiling.fixed_event_drain_cpu_ms =
      smooth_metric(render_stats.profiling.fixed_event_drain_cpu_ms,
                    profiling_sample.fixed_event_drain_cpu_ms, 0.25);
  render_stats.profiling.frame_event_drain_cpu_ms =
      smooth_metric(render_stats.profiling.frame_event_drain_cpu_ms,
                    profiling_sample.frame_event_drain_cpu_ms, 0.25);
  const MemoryStats memory_stats = engine_memory_stats();
  render_stats.profiling.memory_current_allocations =
      memory_stats.current_allocations;
  render_stats.profiling.memory_total_allocations =
      memory_stats.total_allocations;
  render_stats.profiling.memory_current_bytes = memory_stats.current_bytes;
  render_stats.profiling.memory_total_bytes = memory_stats.total_bytes;

  // ── Frame profiler: smooth per-stage timings ─────────────────────────
  // WHY: expose chunk gen, mesh build, and GPU upload costs for
  // bottleneck identification in the dev HUD (F2). Smoothing prevents
  // flickering numbers from frame-to-frame variance.
  render_stats.chunk_gen_ms =
      smooth_metric(render_stats.chunk_gen_ms, terrain_timings.chunk_gen_ms);
  render_stats.mesh_build_ms =
      smooth_metric(render_stats.mesh_build_ms,
                    terrain_timings.mesh_build_ms);
  render_stats.gpu_upload_ms =
      smooth_metric(render_stats.gpu_upload_ms, gpu_upload_ms);

  // Accumulate vertex/index counts from chunk meshes for HUD display.
  // These represent application-level geometry for the voxel terrain.
  uint32_t opaque_verts = 0;
  uint32_t opaque_idxs = 0;
  for (const RenderMesh &mesh : scene.opaque_meshes) {
    opaque_verts += static_cast<uint32_t>(mesh.vertices.size());
    if (mesh.use_16_bit_indices) {
      opaque_idxs += static_cast<uint32_t>(mesh.indices16.size());
    } else {
      opaque_idxs += static_cast<uint32_t>(mesh.indices.size());
    }
  }
  render_stats.total_vertices = opaque_verts;
  render_stats.total_indices = opaque_idxs;
}

void Engine::update_sky_color(double camera_altitude) {
  // ── Atmosphere computation ──────────────────────────────────────────
  // Compute sky color for the camera view direction.  This is used as the
  // clear color (background sky).  The fragment shader applies aerial
  // perspective (transmittance) for terrain fragments.
  if (atmosphere_enabled_) {
    const glm::dvec3 cam_world_pos = glm::dvec3(camera.transform.position);
    const glm::dvec3 cam_dir = glm::dvec3(camera.forward());
    atmosphere_state_ = atmosphere_.compute_sky_color(cam_world_pos, cam_dir);
    const float inside_atmosphere = static_cast<float>(std::clamp(
        1.0 - camera_altitude / atmosphere_.params().atmosphere_height,
        0.0, 1.0));
    // HDR daylight target; Reinhard tone mapping later produces the saturated
    // blue sky and strong terrain silhouette seen in the Meese reference.
    const glm::vec3 daylight_sky(0.80f, 1.55f, 7.0f);
    glm::vec3 physical_sky = atmosphere_state_.sky_color;
    for (int component = 0; component < 3; ++component) {
      if (!std::isfinite(physical_sky[component]) ||
          physical_sky[component] < 0.0f) {
        physical_sky[component] = 0.0f;
      }
    }
    physical_sky = glm::min(physical_sky, glm::vec3(4.0f));
    atmosphere_state_.sky_color = glm::mix(
        physical_sky, daylight_sky,
        0.72f * inside_atmosphere);
  }
}

float Engine::loading_alpha() const {
  if (!loading_active_) {
    return 0.0f;
  }
  if (loading_preview_ || title_state_ == TitleCardState::Loading ||
      title_state_ == TitleCardState::Ready) {
    return 1.0f;
  }
  constexpr float kFadeOutSeconds = 0.45f;
  const float t = std::clamp(1.0f - title_fade_elapsed_ / kFadeOutSeconds, 0.0f, 1.0f);
  return t * t * (3.0f - 2.0f * t);
}

float Engine::loading_ring_alpha() const {
  if (!loading_active_) {
    return 0.0f;
  }
  if (loading_preview_) {
    return 1.0f;
  }
  if (title_state_ == TitleCardState::Loading) {
    constexpr float kFade = 0.35f;
    const float remaining = loading_duration_ - loading_elapsed_;
    if (remaining < kFade) {
      return std::clamp(remaining / kFade, 0.0f, 1.0f);
    }
    return 1.0f;
  }
  return 0.0f;
}

RenderFrameContext Engine::build_render_context(double frame_dt,
                                                const RenderSurface &surface) {
  const FixedStep &fixed = game_session.fixed_step();
  RenderFrameContext ctx{};
  ctx.frame_index = frame_index++;
  ctx.alpha = fixed.accumulator / fixed.fixed_dt;
  ctx.delta_seconds = frame_dt;
  ctx.aspect_ratio = static_cast<float>(surface.width) /
                     static_cast<float>(std::max(1, surface.height));
  ctx.camera_origin = scene.camera_origin;
  ctx.view_count = 1u;
  ctx.views[0].camera = camera;
  ctx.views[0].viewport = glm::vec4(0.0f, 0.0f, 1.0f, 1.0f);
  ctx.debug_xray = false;
  ctx.grayscale_view = sky_navigation_mode_;
  ctx.blocky_sky = atmosphere_enabled_;
  ctx.loading.active = loading_active_;
  ctx.loading.time_seconds = loading_elapsed_;
  ctx.loading.alpha = loading_alpha();
  ctx.loading.ring_alpha = loading_ring_alpha();
  ctx.loading.instance_count = 20;
  ctx.loading.word_voxel_count = 302;
  ctx.loading.half_extent_y = 0.095f;
  ctx.loading.square_half_size_y = 0.0085f;
  ctx.loading.speed = 0.24f;

  // ── Atmosphere uniforms for GPU ─────────────────────────────────────
  // WHY camera-relative: terrain vertices are stored as offsets from
  // camera_snap_origin_ for float32 precision.  Atmosphere params must
  // use the same coordinate frame so the fragment shader can compute
  // transmittance correctly.  Planet center at world (0,0,0) maps to
  // (-snap_origin) in camera-relative space.
  {
    const auto& atm = atmosphere_.params();
    const glm::vec3 rel_center = -glm::vec3(camera_snap_origin_);
    ctx.atmosphere.planet_center_radius = flat_world_mode_
        ? glm::vec4(0.0f, 0.0f, 0.0f, 0.0f)
        : glm::vec4(rel_center, static_cast<float>(atm.planet_radius));
    ctx.atmosphere.atm_params_1 = glm::vec4(
        static_cast<float>(atm.atmosphere_height),
        static_cast<float>(atm.rayleigh_scale_height),
        static_cast<float>(atm.mie_scale_height),
        static_cast<float>(atm.mie_asymmetry));
    ctx.atmosphere.rayleigh_scatter = glm::vec4(
        glm::vec3(atm.rayleigh_scattering), 0.0f);
    ctx.atmosphere.mie_scatter = glm::vec4(
        static_cast<float>(atm.mie_scattering), 0.0f, 0.0f, 0.0f);
    ctx.atmosphere.sun_dir_intensity = glm::vec4(
        glm::vec3(atm.sun_direction),
        static_cast<float>(atm.sun_intensity));

    // Sky color for clear color (tone-map from HDR).
    // Simple Reinhard tone mapping: color / (1 + color).
    glm::vec3 sc = atmosphere_state_.sky_color;
    glm::vec3 tm = sc / (glm::vec3(1.0f) + sc);
    if (sky_navigation_mode_) {
      const float luma = glm::dot(
          tm, glm::vec3(0.2126f, 0.7152f, 0.0722f));
      tm = glm::vec3(luma);
    }
    ctx.atmosphere.sky_color = glm::vec4(tm, 1.0f);
  }
  return ctx;
}

void Engine::open_character_editor() {
  character_editor_open_ = true;
  use_custom_character_ = true;
  session_state_.selected_character = GuiMenu::Character::Custom;
  session_state_.menu_open = false;
  editor_anim_phase_ = 0.0f;
  editor_yaw_deg_ = 28.0f;
  if (const char *pose_env = std::getenv("VOXOV_EDITOR_POSE")) {
    editor_auto_spin_ = false;
    editor_yaw_deg_ = 68.0f; // side 3/4 view to inspect knee & elbow bends clearly
    if (std::string(pose_env) == "walk") { editor_pose_mode_ = 1; editor_anim_phase_ = 1.15f; }
    else if (std::string(pose_env) == "run") { editor_pose_mode_ = 2; editor_anim_phase_ = 1.25f; }
    else if (std::string(pose_env) == "jump") { editor_pose_mode_ = 3; editor_anim_phase_ = 0.6f; }
    else { editor_pose_mode_ = 0; }
  }
  third_person_camera_initialized_ = false;
}

void Engine::close_character_editor_and_save() {
  character_editor_open_ = false;
  use_custom_character_ = true;
  session_state_.selected_character = GuiMenu::Character::Custom;
  local_player.camera_rig.distance = third_person_distance_;
  third_person_camera_initialized_ = false;
  std::string err;
  if (!save_character_design(platform_services, custom_character_, err)) {
    spdlog::warn("Character design save failed: {}", err);
  } else {
    spdlog::info("Saved custom character design");
  }
}

void Engine::append_character_editor_mesh(RenderMesh &dst) {
  PlayerAnimState pose_state = PlayerAnimState::Idle;
  if (editor_pose_mode_ == 1) pose_state = PlayerAnimState::LocomotionWalk;
  else if (editor_pose_mode_ == 2) pose_state = PlayerAnimState::LocomotionRun;
  else if (editor_pose_mode_ == 3) pose_state = PlayerAnimState::JumpLoop;

  const SkeletonPose pose = SkeletalAnimator::sample_pose(
      pose_state, editor_anim_phase_, editor_pose_mode_ == 0 ? 0.5f : 0.85f);
  const glm::vec3 base = local_player.transform.position;
  const glm::vec3 up = flat_world_mode_
      ? glm::vec3(0.0f, 1.0f, 0.0f)
      : glm::normalize(base - glm::vec3(block_world_.planet().center));
  const glm::quat spin = glm::angleAxis(glm::radians(editor_yaw_deg_), up);
  const glm::quat orient = glm::normalize(spin * local_player.transform.rotation);

  // Subtle dark graphite voxel turntable pedestal beneath the character.
  append_mesh(dst, build_debug_aabb_mesh(
      base - glm::vec3(0.68f, 0.15f, 0.68f),
      base + glm::vec3(0.68f, -0.01f, 0.68f),
      glm::vec3(0.07f, 0.07f, 0.08f)));
  append_mesh(dst, build_debug_aabb_mesh(
      base - glm::vec3(0.72f, 0.02f, 0.72f),
      base + glm::vec3(0.72f, 0.00f, 0.72f),
      glm::vec3(0.34f, 0.34f, 0.36f)));

  SkeletalAnimator::append_custom_mesh(dst, pose, base, orient, custom_character_);
}

void Engine::draw_character_editor_ui(UiContext &ui) {
  const float w = ui.width();
  const float h = ui.height();

  auto draw_chip = [&](UiRect r, const std::string &lbl, bool active, bool primary = false) -> bool {
    const bool hov = ui.hovered(r);
    const glm::vec3 border = active ? ui.theme().accent : (hov ? glm::vec3(0.72f) : ui.theme().panel_border);
    const glm::vec3 bg = primary
        ? (hov ? glm::vec3(0.24f) : glm::vec3(0.14f))
        : (active ? glm::vec3(0.18f) : (hov ? glm::vec3(0.10f) : glm::vec3(0.04f)));
    ui.rect(r, border, 0.96f);
    ui.rect({r.x + 1.0f, r.y + 1.0f, std::max(0.0f, r.w - 2.0f), std::max(0.0f, r.h - 2.0f)}, bg, 0.96f);
    ui.text_centered(lbl, r, 12.0f, active || primary ? glm::vec3(1.0f) : ui.theme().text_muted);
    return hov && ui.clicked();
  };

  // Top-left title badge over open 3D preview space.
  ui.panel({16.0f, 16.0f, 250.0f, 52.0f}, ui.theme().accent, 1.0f);
  ui.text("CHARACTER STUDIO", 28.0f, 26.0f, 14.0f, ui.theme().text_primary);
  ui.text("LIVE 3D PREVIEW", 28.0f, 46.0f, 11.0f, ui.theme().text_muted);

  // Bottom-left turntable controls under the character.
  const float left_bar_y = h - 58.0f;
  const float left_x = 16.0f;
  if (draw_chip({left_x, left_bar_y, 44.0f, 38.0f}, "<", false)) {
    editor_auto_spin_ = false;
    editor_yaw_deg_ -= 30.0f;
  }
  if (draw_chip({left_x + 52.0f, left_bar_y, 44.0f, 38.0f}, ">", false)) {
    editor_auto_spin_ = false;
    editor_yaw_deg_ += 30.0f;
  }
  if (draw_chip({left_x + 104.0f, left_bar_y, 82.0f, 38.0f},
                editor_auto_spin_ ? "SPIN ON" : "SPIN OFF", editor_auto_spin_)) {
    editor_auto_spin_ = !editor_auto_spin_;
  }
  static constexpr const char *kPoseNames[4] = {"IDLE", "WALK", "RUN", "JUMP"};
  if (draw_chip({left_x + 194.0f, left_bar_y, 92.0f, 38.0f},
                std::string("POSE ") + kPoseNames[editor_pose_mode_ % 4], false)) {
    editor_pose_mode_ = (editor_pose_mode_ + 1) % 4;
  }

  // Right-side dark-black customization studio panel.
  const float panel_w = std::clamp(w * 0.36f, 310.0f, 430.0f);
  const float px = w - panel_w - 16.0f;
  const float py = 16.0f;
  const float panel_h = h - 32.0f;
  const float inner_x = px + 16.0f;
  const float inner_w = panel_w - 32.0f;

  ui.panel({px, py, panel_w, panel_h}, ui.theme().accent, 1.0f);
  float cy = py + 16.0f;

  // 1. Part tabs (3x2 grid)
  ui.text("1. SELECT PART", inner_x, cy, 11.0f, ui.theme().text_muted);
  cy += 18.0f;
  const float tab_gap = 6.0f;
  const float tab_w = (inner_w - 2.0f * tab_gap) / 3.0f;
  const float tab_h = 30.0f;
  for (int i = 0; i < static_cast<int>(CharacterPart::Count); ++i) {
    const int row = i / 3;
    const int col = i % 3;
    const CharacterPart part = static_cast<CharacterPart>(i);
    const UiRect tr{inner_x + static_cast<float>(col) * (tab_w + tab_gap),
                    cy + static_cast<float>(row) * (tab_h + tab_gap), tab_w, tab_h};
    if (draw_chip(tr, character_part_label(part), editor_active_part_ == part)) {
      editor_active_part_ = part;
    }
  }
  cy += 2.0f * (tab_h + tab_gap) + 10.0f;

  // 2. 16-swatch color palette (8x2)
  ui.text("2. PAINT COLOR", inner_x, cy, 11.0f, ui.theme().text_muted);
  cy += 18.0f;
  const auto &palette = character_palette();
  const float sw_gap = 6.0f;
  const float sw_w = (inner_w - 7.0f * sw_gap) / 8.0f;
  const float sw_h = std::min(34.0f, sw_w);
  const uint8_t cur_idx = custom_character_.get_color_index(editor_active_part_);
  for (size_t i = 0; i < palette.size(); ++i) {
    const int row = static_cast<int>(i / 8);
    const int col = static_cast<int>(i % 8);
    const UiRect sr{inner_x + static_cast<float>(col) * (sw_w + sw_gap),
                    cy + static_cast<float>(row) * (sw_h + sw_gap), sw_w, sw_h};
    const bool selected = (static_cast<uint8_t>(i) == cur_idx);
    const bool hov = ui.hovered(sr);
    ui.rect(sr, selected ? glm::vec3(1.0f) : (hov ? glm::vec3(0.75f) : glm::vec3(0.24f)), 0.98f);
    ui.rect({sr.x + 2.0f, sr.y + 2.0f, sr.w - 4.0f, sr.h - 4.0f}, palette[i], 0.98f);
    if (hov && ui.clicked()) {
      custom_character_.set_color_index(editor_active_part_, static_cast<uint8_t>(i));
    }
  }
  cy += 2.0f * (sw_h + sw_gap) + 12.0f;

  // 3. Style selectors (< VALUE >)
  ui.text("3. STYLE & GEAR", inner_x, cy, 11.0f, ui.theme().text_muted);
  cy += 18.0f;
  auto draw_cycle_row = [&](const char *title, const char *val, int &cur, int count) {
    const float row_h = 30.0f;
    ui.text(title, inner_x, cy + 8.0f, 12.0f, ui.theme().text_primary);
    const float ctrl_x = inner_x + 86.0f;
    const float ctrl_w = inner_w - 86.0f;
    const float arrow_w = 34.0f;
    if (draw_chip({ctrl_x, cy, arrow_w, row_h}, "<", false)) {
      cur = (cur + count - 1) % count;
    }
    const UiRect mid_r{ctrl_x + arrow_w + 4.0f, cy, ctrl_w - 2.0f * arrow_w - 8.0f, row_h};
    ui.rect(mid_r, ui.theme().panel_border, 0.85f);
    ui.rect({mid_r.x + 1.0f, mid_r.y + 1.0f, mid_r.w - 2.0f, mid_r.h - 2.0f},
            glm::vec3(0.05f), 0.96f);
    ui.text_centered(val, mid_r, 12.0f, ui.theme().text_primary);
    if (draw_chip({ctrl_x + ctrl_w - arrow_w, cy, arrow_w, row_h}, ">", false)) {
      cur = (cur + 1) % count;
    }
    cy += row_h + 7.0f;
  };

  int head_i = static_cast<int>(custom_character_.headgear);
  draw_cycle_row("HEAD", character_headgear_label(custom_character_.headgear),
                 head_i, static_cast<int>(CharacterHeadgear::Count));
  custom_character_.headgear = static_cast<CharacterHeadgear>(head_i);

  int back_i = static_cast<int>(custom_character_.back_item);
  draw_cycle_row("BACK", character_back_item_label(custom_character_.back_item),
                 back_i, static_cast<int>(CharacterBackItem::Count));
  custom_character_.back_item = static_cast<CharacterBackItem>(back_i);

  int torso_i = static_cast<int>(custom_character_.torso_style);
  draw_cycle_row("TORSO", character_torso_style_label(custom_character_.torso_style),
                 torso_i, static_cast<int>(CharacterTorsoStyle::Count));
  custom_character_.torso_style = static_cast<CharacterTorsoStyle>(torso_i);

  int build_i = static_cast<int>(custom_character_.build);
  draw_cycle_row("BUILD", character_build_label(custom_character_.build),
                 build_i, static_cast<int>(CharacterBuild::Count));
  custom_character_.build = static_cast<CharacterBuild>(build_i);

  cy += 6.0f;

  // 4. Quick Presets + Randomize
  ui.text("4. PRESETS", inner_x, cy, 11.0f, ui.theme().text_muted);
  cy += 18.0f;
  const float p_gap = 5.0f;
  const float p_w = (inner_w - 2.0f * p_gap) / 3.0f;
  const float p_h = 28.0f;
  for (int i = 0; i < 5; ++i) {
    const int row = i / 3;
    const int col = i % 3;
    const CharacterPreset preset = static_cast<CharacterPreset>(i);
    if (draw_chip({inner_x + static_cast<float>(col) * (p_w + p_gap),
                   cy + static_cast<float>(row) * (p_h + p_gap), p_w, p_h},
                  character_preset_label(preset), false)) {
      custom_character_ = character_design_preset(preset);
    }
  }
  if (draw_chip({inner_x + 2.0f * (p_w + p_gap), cy + (p_h + p_gap), p_w, p_h},
                "RANDOM", false)) {
    custom_character_ = randomize_character_design(++editor_random_seed_ * 2654435761u);
  }

  // Save & Play CTA pinned at bottom of panel
  const float cta_h = 44.0f;
  const UiRect save_rect{inner_x, py + panel_h - cta_h - 14.0f, inner_w, cta_h};
  if (draw_chip(save_rect, "SAVE & PLAY", true, true)) {
    close_character_editor_and_save();
  }
}

const RenderStats &Engine::stats() const { return render_stats; }

void Engine::set_session_state(const EngineSessionState &state) {
  session_state_ = state;
}

RuntimeSessionSnapshot Engine::session_snapshot() const {
  RuntimeSessionSnapshot snapshot{};
  snapshot.connection_state = net_client_.connection_state();
  snapshot.hosting_local = local_server_running_ && local_server_loopback_;
  snapshot.hosting_lan = local_server_running_ && !local_server_loopback_;
  snapshot.has_session_info = net_client_.has_session_info();
  if (snapshot.has_session_info) {
    snapshot.session_info = net_client_.session_info();
  }
  snapshot.connect_target_host = net_client_.connect_target_host();
  snapshot.connect_target_port = net_client_.connect_target_port();
  return snapshot;
}

void Engine::pump_lan_discovery() { lan_discovery_.pump(); }

bool Engine::pop_discovered_host(LanHostEntry &host) {
  return lan_discovery_.pop_host(host);
}

void Engine::abort_client_session() { stop_client_session(); }

void Engine::host_local_session() {
#if defined(VOXOV_PLATFORM_WEB)
  last_net_status_ = "Browser clients join a native or dedicated server";
#else
  leave_session();
  start_local_server(7777, true);
  (void)connect("127.0.0.1", 7777);
#endif
}

void Engine::host_lan_session() {
#if defined(VOXOV_PLATFORM_WEB)
  last_net_status_ = "Browser hosting is unavailable; join through a gateway";
#else
  leave_session();
  start_local_server(7777, false);
  (void)connect("127.0.0.1", 7777);
  lan_discovery_.start_host(7777, "VOXOV Host");
#endif
}

void Engine::join_nearby_session() {
  stop_client_session();
  if (local_server_running_) {
    local_server_.shutdown();
    local_server_running_ = false;
    local_server_loopback_ = true;
  }
  lan_discovery_.stop();
#if defined(VOXOV_PLATFORM_WEB)
  last_net_status_ = "Use ?server=HOST&port=7777&proxy=ws://HOST:8080";
#else
  lan_discovery_.start_client();
#endif
}

void Engine::leave_session() {
  stop_client_session();
  lan_discovery_.stop();
  if (local_server_running_) {
    local_server_.shutdown();
    local_server_running_ = false;
  }
  local_server_loopback_ = true;
}

void Engine::sync_network_state(uint32_t sim_tick,
                                const InputState &input) {
  if (!net_client_.is_connected()) {
    return;
  }

  NetTickInput tick_input{};
  tick_input.tick = sim_tick;
  tick_input.body_id = static_cast<uint32_t>(active_body_index_);
  tick_input.move_x = input.move.x;
  tick_input.move_y = input.move.y;
  tick_input.camera_yaw_deg = local_player.camera_rig.yaw;
  if (input.jump_held) {
    tick_input.action_flags |= net_flag(NetInputFlags::JumpHeld);
  }
  if (input.jump_pressed) {
    tick_input.action_flags |= net_flag(NetInputFlags::JumpPressed);
  }
  if (input.sprint_held) {
    tick_input.action_flags |= net_flag(NetInputFlags::SprintHeld);
  }
  if (input.crouch_held) {
    tick_input.action_flags |= net_flag(NetInputFlags::CrouchHeld);
  }
  net_client_.send_input(tick_input);

  NetSnapshot snapshot{};
  if (net_client_.poll_snapshot(snapshot) &&
      snapshot.world.body_id == static_cast<uint32_t>(active_body_index_) &&
      !piloting_ship_ && !debug_fly_mode_) {
    net_reconcile_player_snapshot(local_player, snapshot);
  }

  NetBlockEdit remote_edit{};
  while (net_client_.poll_block_edit(remote_edit)) {
    if (remote_edit.chunk.body_id != static_cast<uint32_t>(active_body_index_) ||
        remote_edit.chunk.face >= 6u) {
      continue;
    }
    BlockAddress addr{};
    addr.sector = static_cast<PlanetFace>(remote_edit.chunk.face);
    addr.shell = static_cast<int32_t>(remote_edit.chunk.shell);
    addr.chunk = glm::ivec3(remote_edit.chunk.x, remote_edit.chunk.y,
                            remote_edit.chunk.z);
    addr.block = glm::ivec3(remote_edit.local_x, remote_edit.local_y,
                            remote_edit.local_z);
    VoxelChunk &chunk = block_world_.get_or_generate_chunk(addr);
    const VoxelMaterial mat = static_cast<VoxelMaterial>(remote_edit.material);
    const bool is_solid = remote_edit.solid != 0;
    chunk.set_material(addr.block.x, addr.block.y, addr.block.z,
                       is_solid ? mat : VoxelMaterial::Air);
    chunk.set_solid(addr.block.x, addr.block.y, addr.block.z, is_solid);
    record_block_edit(active_body_index_, addr,
                      is_solid ? mat : VoxelMaterial::Air, is_solid);
    invalidate_block_meshes(addr);
  }
}

void Engine::consume_gameplay_sfx(uint32_t &out_breaks, uint32_t &out_places,
                                  uint8_t &out_footstep_material) {
  out_breaks = pending_block_break_sfx_;
  out_places = pending_block_place_sfx_;
  out_footstep_material = pending_footstep_material_sfx_;
  pending_block_break_sfx_ = 0;
  pending_block_place_sfx_ = 0;
  pending_footstep_material_sfx_ = 0;
}

void Engine::reset_camera() {
  local_player.camera_rig.yaw = 180.0f;
  local_player.camera_rig.pitch = -10.0f;
  third_person_camera_initialized_ = false;
}

GuiMenu::Character Engine::preferred_character() const {
  return session_state_.selected_character;
}

void Engine::rebuild_global_planet_surface(int32_t subdivisions) {
  auto &levels = globe_meshes_[active_body_index_];
  auto it = levels.find(subdivisions);
  if (it == levels.end()) {
    it = levels.emplace(subdivisions, build_compact_planet_surface_mesh(
        block_world_, subdivisions,
        kPlayablePlanetConfig.global_surface_radial_bias_m)).first;
  }
  global_planet_surface_mesh_ = it->second;
  global_planet_subdivisions_ = subdivisions;
  global_planet_surface_mesh_.mesh_id = kGlobalPlanetSurfaceMeshId;
  // This is a recessed safety shell for the brief interval while a detailed
  // chunk is being generated. Render both faces so oblique approach rays can
  // never look through a missing chunk into the sky.
  global_planet_surface_mesh_.double_sided = true;
  // append_celestial_meshes() only inserts the globe when it is missing, so
  // drop the scene's copy; otherwise the previous body's globe survived a
  // planet switch and enclosed the new, smaller body in a green shell.
  scene.opaque_meshes.erase(
      std::remove_if(scene.opaque_meshes.begin(), scene.opaque_meshes.end(),
                     [](const RenderMesh &mesh) {
                       return mesh.mesh_id == kGlobalPlanetSurfaceMeshId;
                     }),
      scene.opaque_meshes.end());
}

void Engine::switch_active_planet(int32_t body_index) {
  if (body_index == active_body_index_) {
    return;
  }
  if (!has_terrain_runtime(body_index)) {
    last_hud_message_ = "Terrain runtime unavailable for destination";
    return;
  }

  // Swap complete body-local runtimes, including resident chunks. This keeps
  // edits and collision data alive on both planets without pretending that a
  // single global voxel cache can represent two different surfaces.
  ++terrain_job_epoch_;
  chunk_jobs_.wait_idle();
  {
    std::lock_guard<std::mutex> lock(completed_chunks_mutex_);
    completed_chunk_jobs_.clear();
  }
  pending_chunk_jobs_.clear();

  PlanetTerrainRuntime &incoming = parked_runtime(body_index);
  std::swap(block_world_, incoming.world);
  std::swap(collision_world, incoming.collision);
  // `incoming` now holds the departing body's runtime; re-key it.
  PlanetTerrainRuntime departing = std::move(incoming);
  parked_planets_.erase(body_index);
  parked_planets_[active_body_index_] = std::move(departing);
  install_active_surface_collider();

  active_body_index_ = body_index;
  third_person_camera_initialized_ = false;
  if (net_client_.is_connected()) {
    NetChunkInterest interest{};
    interest.body_id = static_cast<uint32_t>(body_index);
    interest.radius = 2;
    net_client_.set_chunk_interest(interest);
  }
  active_frame_ = CoordinateFrame::Planet;
  active_frame_label_ = "Planet";
  frame_transition_cooldown_ = k_frame_transition_hysteresis;

  wireframe_planet_ = block_world_.planet();
  wireframe_planet_dirty_ = true;
  atmosphere_wireframe_mesh_ = build_atmosphere_wireframe_mesh(
      wireframe_planet_, kPlayablePlanetConfig.atmosphere_height_m);
  rebuild_global_planet_surface();

  AtmosphereParams atmosphere_params = compact_planet_atmosphere(
      block_world_.planet().radius,
      std::max(kPlayablePlanetConfig.atmosphere_height_m *
                   block_world_.planet().radius / kPlayablePlanetConfig.radius_m,
               block_world_.max_surface_height_above_base() * 2.0 +
                   block_world_.config().block_size));
  atmosphere_params.sun_direction = atmosphere_.params().sun_direction;
  atmosphere_.init(atmosphere_params);
  last_chunk_center_hash_ = 0;
  snap_origin_dirty_ = true;
}

BlockWorld *Engine::world_for_body(int32_t body_index) {
  if (body_index == active_body_index_) {
    return &block_world_;
  }
  if (!has_terrain_runtime(body_index)) {
    return nullptr;
  }
  return &parked_runtime(body_index).world;
}

bool Engine::has_terrain_runtime(int32_t body_index) const {
  if (body_index < 0 || body_index >= solar_system_.body_count()) {
    return false;
  }
  return !solar_system_.bodies()[static_cast<size_t>(body_index)].is_star;
}

BlockWorldConfig Engine::terrain_config_for_body(int32_t body_index) const {
  return make_body_block_world_config(base_terrain_config_, solar_system_,
                                      body_index);
}

Engine::PlanetTerrainRuntime &Engine::parked_runtime(int32_t body_index) {
  auto it = parked_planets_.find(body_index);
  if (it == parked_planets_.end()) {
    it = parked_planets_.emplace(body_index, PlanetTerrainRuntime{}).first;
    it->second.world.init(terrain_config_for_body(body_index));
  }
  return it->second;
}

void Engine::install_active_surface_collider() {
  install_planet_surface_collider(collision_world, block_world_);
}

void Engine::record_block_edit(int32_t body_index,
                               const BlockAddress &address,
                               VoxelMaterial material, bool solid) {
  const auto existing = std::find_if(
      persistent_block_edits_.begin(), persistent_block_edits_.end(),
      [&](const PersistentBlockEdit &edit) {
        return edit.body_index == body_index && edit.address == address;
      });
  const PersistentBlockEdit replacement{
      .body_index = body_index,
      .address = address,
      .material = material,
      .solid = solid,
  };
  if (existing != persistent_block_edits_.end()) {
    *existing = replacement;
  } else {
    persistent_block_edits_.push_back(replacement);
  }
}

void Engine::load_persistent_game() {
  persistent_block_edits_.clear();
  PersistentGameState state{};
  std::string error;
  if (!load_persistent_game_state(platform_services, state, error)) {
    if (std::filesystem::exists(platform_services.session_state_path())) {
      spdlog::warn("Could not load save state: {}", error);
    }
    return;
  }

  for (const PersistentBlockEdit &edit : state.block_edits) {
    BlockWorld *world = world_for_body(edit.body_index);
    if (world == nullptr || edit.address.shell < 0 ||
        edit.address.shell >= world->shell_count()) {
      continue;
    }
    const int32_t chunk_size = world->config().chunk_size;
    const ShellConfig &shell = world->shell_config(edit.address.shell);
    const int32_t horizontal_chunks =
        (shell.horizontal_res + chunk_size - 1) / chunk_size;
    const int32_t vertical_chunks =
        (shell.vertical_layers + chunk_size - 1) / chunk_size;
    const bool valid_chunk = edit.address.chunk.x >= 0 &&
        edit.address.chunk.x < horizontal_chunks &&
        edit.address.chunk.z >= 0 &&
        edit.address.chunk.z < horizontal_chunks &&
        edit.address.chunk.y >= 0 &&
        edit.address.chunk.y < vertical_chunks;
    const bool valid_block = edit.address.block.x >= 0 &&
        edit.address.block.x < chunk_size && edit.address.block.y >= 0 &&
        edit.address.block.y < chunk_size && edit.address.block.z >= 0 &&
        edit.address.block.z < chunk_size;
    if (!valid_chunk || !valid_block) {
      continue;
    }
    VoxelChunk &chunk = world->get_or_generate_chunk(edit.address);
    chunk.set_material(edit.address.block.x, edit.address.block.y,
                       edit.address.block.z, edit.material);
    chunk.set_solid(edit.address.block.x, edit.address.block.y,
                    edit.address.block.z, edit.solid);
    persistent_block_edits_.push_back(edit);
  }

  (void)expedition_mission_.restore(state.expedition_stage);
  session_state_.selected_character = state.character;
  if (state.active_body_index != active_body_index_) {
    switch_active_planet(state.active_body_index);
  }
  local_player.transform.position = glm::vec3(state.player_local_position);
  third_person_camera_initialized_ = false;
  local_player_prev_position = local_player.transform.position;
  camera_snap_origin_ = state.player_local_position;
  snap_origin_dirty_ = true;
  spdlog::info("Loaded save: body={}, edits={}, expedition={}",
               active_body_index_, persistent_block_edits_.size(),
               static_cast<int>(expedition_mission_.stage()));
}

void Engine::append_target_outline(RenderMesh &mesh) const {
  if (!targeted_addr_.has_value() || session_state_.menu_open ||
      sky_navigation_mode_) {
    return;
  }
  const std::array<glm::dvec3, 8> corners =
      block_world_.block_corners(*targeted_addr_);
  glm::dvec3 center(0.0);
  for (const glm::dvec3 &corner : corners) {
    center += corner * 0.125;
  }
  // Push the edges slightly outward so they aren't z-fighting the faces.
  constexpr double kInflate = 1.02;
  constexpr int kEdges[12][2] = {{0, 1}, {2, 3}, {4, 5}, {6, 7},
                                 {0, 2}, {1, 3}, {4, 6}, {5, 7},
                                 {0, 4}, {1, 5}, {2, 6}, {3, 7}};
  const glm::vec3 color(0.06f, 0.07f, 0.08f);
  for (const auto &edge : kEdges) {
    const glm::vec3 a(center + (corners[edge[0]] - center) * kInflate);
    const glm::vec3 b(center + (corners[edge[1]] - center) * kInflate);
    append_mesh(mesh, build_debug_line_mesh(a, b, 0.018f, color));
  }
}

SpaceshipEnvironment Engine::ship_environment() const {
  SpaceshipEnvironment environment{};
  environment.body_center = block_world_.planet().center;
  environment.body_radius = block_world_.planet().radius;
  environment.surface_gravity = 9.81;
  environment.atmosphere_height = atmosphere_.params().atmosphere_height;
  environment.ground_radius = [this](const glm::dvec3 &direction) {
    return block_world_.surface_radial_distance(direction);
  };
  return environment;
}

void Engine::place_ship_near_player() {
  const glm::dvec3 center = block_world_.planet().center;
  const glm::dvec3 feet(local_player.transform.position);
  glm::dvec3 up = feet - center;
  up = glm::dot(up, up) > 1.0e-9 ? glm::normalize(up)
                                 : glm::dvec3(0.0, 1.0, 0.0);
  glm::dvec3 heading(camera.forward());
  heading -= up * glm::dot(heading, up);
  if (glm::dot(heading, heading) < 1.0e-9) {
    heading = glm::abs(up.y) < 0.99 ? glm::dvec3(0.0, 1.0, 0.0)
                                     : glm::dvec3(0.0, 0.0, 1.0);
    heading -= up * glm::dot(heading, up);
  }
  heading = glm::normalize(heading);
  // Park it ahead and to the right of the player, facing the same way.
  const glm::dvec3 right = glm::normalize(glm::cross(heading, up));
  const glm::dvec3 spot = glm::normalize(feet + heading * 7.0 + right * 6.0 -
                                         center);
  const glm::dvec3 ground =
      center + spot * block_world_.surface_radial_distance(spot);
  // Sit the hull on the ground rather than half inside it.
  ship_tuning_.hull_clearance = double(spaceship_hull_extents().y) * 0.5 + 0.6;
  ship_ = make_landed_spaceship(ground, center, heading, ship_tuning_);
  ship_body_index_ = active_body_index_;
  piloting_ship_ = false;
}

bool Engine::player_near_ship() const {
  if (ship_body_index_ != active_body_index_) {
    return false;
  }
  constexpr double kBoardingRange = 5.0;
  return spaceship_hull_distance(
             ship_, glm::dvec3(local_player.transform.position)) < kBoardingRange;
}

void Engine::update_ship_controls(InputState &gameplay_input,
                                  double frame_dt) {
  ship_transfer_cooldown_ = std::max(0.0, ship_transfer_cooldown_ - frame_dt);
  // Automated capture: VOXOV_CAPTURE_SHIP=<body index> boards the ship and
  // flies it toward that body so takeoff, frame transfer, and arrival can be
  // screenshot without a pilot.
  static const char *capture_target_env = std::getenv("VOXOV_CAPTURE_SHIP");
  const int32_t capture_target =
      capture_target_env != nullptr ? std::atoi(capture_target_env) : -1;
  if (capture_target >= 0 && !piloting_ship_ && frame_index > 10 &&
      ship_body_index_ == active_body_index_) {
    piloting_ship_ = true;
    ship_camera_initialized_ = false;
  }
  if (!piloting_ship_) {
    if (gameplay_input.interact_pressed && player_near_ship()) {
      piloting_ship_ = true;
      ship_camera_initialized_ = false;
      gameplay_input.interact_pressed = false;
      last_hud_message_ = "Ship: W/S thrust, mouse steer, SPACE lift, E exit";
    }
    return;
  }

  // Exit only when parked or nearly so, onto the ground beside the hatch.
  if (gameplay_input.interact_pressed) {
    const double altitude = spaceship_altitude(ship_, ship_environment());
    if (ship_.landed ||
        (altitude < ship_tuning_.hull_clearance + 2.0 &&
         glm::length(ship_.velocity) < 3.0)) {
      const glm::dvec3 center = block_world_.planet().center;
      const glm::dvec3 up = glm::normalize(ship_.position - center);
      const glm::dvec3 side = glm::normalize(
          glm::cross(up, spaceship_forward(ship_)));
      const double exit_offset = double(spaceship_hull_extents().x) * 0.5 + 3.5;
      const glm::dvec3 spot =
          glm::normalize(ship_.position + side * exit_offset - center);
      local_player.transform.position = glm::vec3(
          center + spot * (block_world_.surface_radial_distance(spot) + 0.3));
      local_player.controller.velocity = glm::vec3(0.0f);
      local_player.locomotion.vertical_velocity = 0.0f;
      local_player_prev_position = local_player.transform.position;
      piloting_ship_ = false;
      third_person_camera_initialized_ = false;
      last_hud_message_ = "Left the ship";
    } else {
      last_hud_message_ = "Land before leaving the ship";
    }
    gameplay_input.interact_pressed = false;
    if (!piloting_ship_) {
      return;
    }
  }

  const float sensitivity =
      glm::radians(local_player.camera_rig.sensitivityMouse) * 0.55f;
  ship_input_ = SpaceshipInput{};
  ship_input_.pitch_delta = std::clamp(
      -gameplay_input.look_delta.y * sensitivity, -0.08f, 0.08f);
  ship_input_.yaw_delta = std::clamp(
      gameplay_input.look_delta.x * sensitivity, -0.08f, 0.08f);
  ship_input_.roll_axis = gameplay_input.move.x;
  ship_input_.thrust_axis = gameplay_input.move.y;
  ship_input_.lift = gameplay_input.jump_held;
  ship_input_.descend = gameplay_input.crouch_held;
  ship_input_.boost = gameplay_input.sprint_held;
  if (capture_target >= 0 && capture_target < solar_system_.body_count()) {
    ship_input_ = autopilot_input(capture_target, frame_dt);
  } else if (sky_navigation_mode_ && sky_navigation_locked_ &&
             gameplay_input.key_w && session_state_.gameplay_started &&
             !session_state_.menu_open &&
             has_terrain_runtime(sky_navigation_target_index_)) {
    ship_input_ = autopilot_input(sky_navigation_target_index_, frame_dt);
  }
  steer_spaceship(ship_, ship_input_, ship_tuning_, frame_dt);

  // The pilot's body rides along; nothing else reacts to flight input.
  disable_gameplay_actions(gameplay_input);
  gameplay_input.look_delta = glm::vec2(0.0f);
  gameplay_input.zoom_delta = 0.0f;
}

void Engine::step_ship(double dt) {
  const bool was_landed = ship_.landed;
  step_spaceship(ship_, ship_input_, ship_environment(), ship_tuning_, dt);
  local_player.transform.position = glm::vec3(ship_.position);
  local_player.controller.velocity = glm::vec3(ship_.velocity);
  local_player.controller.grounded = ship_.landed;
  if (ship_.landed && !was_landed) {
    if (sky_navigation_mode_ && sky_navigation_target_index_ == active_body_index_) {
      sky_navigation_locked_ = false;
    }
    // Flying there counts as plotting the course for the expedition.
    expedition_mission_.on_course_locked(active_body_index_);
    expedition_mission_.on_landed(active_body_index_);
    request_save();
    last_hud_message_ = "Landed on " +
        solar_system_.bodies()[static_cast<size_t>(active_body_index_)].name;
  }
}

SpaceshipInput Engine::autopilot_input(int32_t target_body, double dt) const {
  // Velocity-matching approach: aim the nose along (desired - current)
  // velocity, where the desired velocity heads for the target's surface at a
  // speed that can still be braked away. Cancels sideways drift too.
  SpaceshipInput input{};
  const SpaceshipEnvironment environment = ship_environment();
  const double altitude = spaceship_altitude(ship_, environment);
  const CelestialBody &target =
      solar_system_.bodies()[static_cast<size_t>(target_body)];
  const glm::dvec3 target_center =
      target_body == active_body_index_
          ? environment.body_center
          : target.position - solar_system_.body_position(active_body_index_);
  const glm::dvec3 to_target = target_center - ship_.position;
  const double target_distance = glm::length(to_target);
  const glm::dvec3 direction = target_distance > 1.0e-9
      ? to_target / target_distance : -spaceship_up(ship_);
  const glm::dvec3 target_velocity = target_body == active_body_index_
      ? glm::dvec3(0.0)
      : target.velocity - solar_system_.bodies()[
            static_cast<size_t>(active_body_index_)].velocity;
  const double landing_radius = target_body == active_body_index_
      ? environment.ground_radius(-direction) + ship_tuning_.hull_clearance
      : target.orbital.radius + 12.0;
  const double range = std::max(
      0.0, target_distance - landing_radius);
  const double brake_accel =
      ship_tuning_.thrust_accel * ship_tuning_.boost_multiplier * 0.5;
  const double approach_speed = std::min(
      ship_tuning_.max_speed * 0.9, std::sqrt(2.0 * brake_accel * range));
  // Match the destination's orbital velocity before entering its frame.
  // Aiming only at its current position leaves a sideways arrival impulse.
  const glm::dvec3 desired = target_velocity + direction * approach_speed;

  if (target_body == active_body_index_ && range < 1.0 &&
      glm::length(ship_.velocity) < 4.0) {
    input.descend = altitude > 3.0; // settle onto the surface
    return input;
  }
  input = spaceship_velocity_guidance(ship_, desired, dt);
  input.lift = ship_.landed || (altitude < 10.0 && target_body != active_body_index_);
  return input;
}

void Engine::transfer_ship_between_bodies() {
  if (!piloting_ship_ || ship_transfer_cooldown_ > 0.0) {
    return;
  }
  const glm::dvec3 solar_position =
      ship_.position + solar_system_.body_position(active_body_index_);
  const int32_t soi = frame_manager_.detect_soi(solar_position, solar_system_);
  if (soi < 0 || soi == active_body_index_ || !has_terrain_runtime(soi)) {
    return;
  }
  const int32_t from = active_body_index_;
  const CelestialBody &from_body =
      solar_system_.bodies()[static_cast<size_t>(from)];
  const CelestialBody &to_body =
      solar_system_.bodies()[static_cast<size_t>(soi)];
  const glm::dvec3 offset = from_body.position - to_body.position;
  const glm::dvec3 relative_velocity = from_body.velocity - to_body.velocity;

  switch_active_planet(soi);
  if (active_body_index_ != soi) {
    return;
  }
  ship_.position += offset;
  ship_.velocity += relative_velocity;
  ship_body_index_ = soi;
  ship_camera_eye_ += offset;
  local_player.transform.position = glm::vec3(ship_.position);
  local_player_prev_position = local_player.transform.position;
  ship_transfer_cooldown_ = 2.0;
  last_hud_message_ = "Entering " + to_body.name + " space";
  spdlog::info("Ship transfer: {} -> {}", from_body.name, to_body.name);
}

void Engine::update_ship_camera(double frame_dt) {
  const glm::dvec3 forward = spaceship_forward(ship_);
  const glm::dvec3 roof = spaceship_up(ship_);
  const double speed = glm::length(ship_.velocity);
  // Frame the hull whatever its size, then pull back a little more as speed
  // builds so the planet stays readable. A fixed 13 m sat inside anything
  // larger than the original hand-built fuselage.
  const glm::vec3 hull = spaceship_hull_extents();
  const double distance =
      double(hull.z) * 1.1 + 6.0 + std::min(speed * 0.05, 8.0);
  glm::dvec3 desired =
      ship_.position - forward * distance + roof * (double(hull.y) * 0.8 + 2.0);
  const glm::dvec3 center = block_world_.planet().center;
  const glm::dvec3 desired_dir = glm::normalize(desired - center);
  const double floor =
      block_world_.surface_radial_distance(desired_dir) + 1.5;
  if (glm::length(desired - center) < floor) {
    desired = center + desired_dir * floor;
  }
  if (!ship_camera_initialized_) {
    ship_camera_eye_ = desired;
    ship_camera_initialized_ = true;
  } else {
    const double alpha = 1.0 - std::exp(-7.0 * std::max(frame_dt, 0.0));
    ship_camera_eye_ += (desired - ship_camera_eye_) * alpha;
  }
  const glm::dvec3 target = ship_.position + forward * 8.0 + roof * 1.5;
  const glm::dvec3 view_dir = glm::normalize(target - ship_camera_eye_);
  const glm::mat4 view = glm::lookAt(glm::vec3(ship_camera_eye_),
                                     glm::vec3(target), glm::vec3(roof));
  camera.set_view_override(view);
  camera.transform.position = glm::vec3(ship_camera_eye_);
  camera.transform.euler_radians.y =
      static_cast<float>(std::atan2(view_dir.x, -view_dir.z));
  camera.transform.euler_radians.x =
      static_cast<float>(-std::asin(std::clamp(view_dir.y, -1.0, 1.0)));
  camera.transform.euler_radians.z = 0.0f;
}

void Engine::append_ship_mesh() {
  const auto resident =
      std::find_if(scene.opaque_meshes.begin(), scene.opaque_meshes.end(),
                   [](const RenderMesh &m) { return m.mesh_id == kShipMeshId; });
  if (ship_body_index_ != active_body_index_) {
    if (resident != scene.opaque_meshes.end()) {
      scene.opaque_meshes.erase(resident);
    }
    return;
  }

  // The hull is built relative to the ship itself, so moving the ship or the
  // camera only moves world_origin. It is rebuilt and re-uploaded only when
  // the ship turns or its exhaust glow changes, so a parked ship costs
  // nothing per frame. The glow is quantised so a fading exhaust settles.
  SpaceshipState pose = ship_;
  pose.thrust_level =
      std::round(std::clamp(ship_.thrust_level, 0.0f, 1.0f) * 64.0f) / 64.0f;
  uint64_t hash = 1469598103934665603ull;
  const auto mix = [&hash](const void *data, size_t size) {
    const auto *bytes = static_cast<const uint8_t *>(data);
    for (size_t i = 0; i < size; ++i) {
      hash = (hash ^ bytes[i]) * 1099511628211ull;
    }
  };
  mix(&pose.orientation, sizeof(pose.orientation));
  mix(&pose.thrust_level, sizeof(pose.thrust_level));
  hash = hash == 0 ? 1 : hash;

  if (resident != scene.opaque_meshes.end() && resident->content_hash == hash) {
    resident->world_origin = ship_.position;
    return;
  }
  RenderMesh mesh = build_spaceship_mesh(pose, ship_.position);
  mesh.mesh_id = kShipMeshId;
  mesh.content_hash = hash;
  mesh.world_origin = ship_.position;
  if (resident != scene.opaque_meshes.end()) {
    *resident = std::move(mesh);
  } else {
    scene.opaque_meshes.push_back(std::move(mesh));
  }
}

void Engine::request_save() {
  persistence_dirty_ = true;
}

void Engine::flush_pending_save(double frame_dt) {
  constexpr double kSaveDebounceSeconds = 2.0;
  seconds_since_save_ += std::max(0.0, frame_dt);
  if (!persistence_dirty_ || seconds_since_save_ < kSaveDebounceSeconds) {
    return;
  }
  if (save_persistent_game()) {
    persistence_dirty_ = false;
  }
  seconds_since_save_ = 0.0;
}

void Engine::invalidate_block_meshes(const BlockAddress &addr) {
  terrain_stream_settled_ = false;
  std::unordered_set<uint64_t> stale;
  for (const BlockAddress &chunk : chunks_touching_block(block_world_, addr)) {
    stale.insert(BlockWorld::chunk_mesh_id(chunk));
    stale.insert(vegetation::mesh_id(chunk));
  }
  scene.opaque_meshes.erase(
      std::remove_if(scene.opaque_meshes.begin(), scene.opaque_meshes.end(),
                     [&stale](const RenderMesh &mesh) {
                       return stale.count(mesh.mesh_id) != 0;
                     }),
      scene.opaque_meshes.end());
}

void Engine::update_block_interaction(const InputState &input) {
  if (piloting_ship_) {
    targeted_addr_.reset();
    return;
  }
  if (flat_world_mode_) {
    targeted_addr_.reset();
    constexpr float k_reach = 7.0f;
    const glm::vec3 eye = local_player.transform.position + glm::vec3(0.0f, 1.6f, 0.0f);
    const glm::vec3 ray_origin = camera.transform.position;
    const glm::vec3 ray_dir = glm::normalize(camera.forward());
    float hit_dist = 0.0f;
    if (!collision_world.raycast(ray_origin, ray_dir,
                                 glm::length(eye - ray_origin) + k_reach, hit_dist)) {
      return;
    }
    const glm::vec3 hit_pt = ray_origin + ray_dir * hit_dist;
    if (glm::distance(eye, hit_pt) > k_reach) {
      return;
    }
    auto mark_voxel_dirty = [&](int32_t wx, int32_t wz) {
      const int32_t cx = floor_div_i32(wx, VoxelChunk::CHUNK_X);
      const int32_t cz = floor_div_i32(wz, VoxelChunk::CHUNK_Z);
      flat_dirty_chunks_.insert(flat_chunk_key(cx, cz));
      const int32_t lx = wx - cx * VoxelChunk::CHUNK_X;
      const int32_t lz = wz - cz * VoxelChunk::CHUNK_Z;
      if (lx == 0) flat_dirty_chunks_.insert(flat_chunk_key(cx - 1, cz));
      if (lx == VoxelChunk::CHUNK_X - 1) flat_dirty_chunks_.insert(flat_chunk_key(cx + 1, cz));
      if (lz == 0) flat_dirty_chunks_.insert(flat_chunk_key(cx, cz - 1));
      if (lz == VoxelChunk::CHUNK_Z - 1) flat_dirty_chunks_.insert(flat_chunk_key(cx, cz + 1));
    };
    if (input.left_click_pressed) {
      const glm::vec3 in_pt = hit_pt + ray_dir * 0.02f;
      const int32_t wx = static_cast<int32_t>(std::floor(in_pt.x));
      const int32_t wy = static_cast<int32_t>(std::floor(in_pt.y));
      const int32_t wz = static_cast<int32_t>(std::floor(in_pt.z));
      if (wy >= 0 && wy < VoxelChunk::CHUNK_Y) {
        const int32_t cx = floor_div_i32(wx, VoxelChunk::CHUNK_X);
        const int32_t cz = floor_div_i32(wz, VoxelChunk::CHUNK_Z);
        const auto it = flat_chunks_.find(flat_chunk_key(cx, cz));
        if (it != flat_chunks_.end()) {
          it->second.set_material(wx - cx * VoxelChunk::CHUNK_X, wy, wz - cz * VoxelChunk::CHUNK_Z, VoxelMaterial::Air);
          it->second.set_solid(wx - cx * VoxelChunk::CHUNK_X, wy, wz - cz * VoxelChunk::CHUNK_Z, false);
          mark_voxel_dirty(wx, wz);
          rebuild_flat_collision_world();
          ++pending_block_break_sfx_;
        }
      }
      return;
    }
    if (input.right_click_pressed) {
      const glm::vec3 out_pt = hit_pt - ray_dir * 0.02f;
      const int32_t wx = static_cast<int32_t>(std::floor(out_pt.x));
      const int32_t wy = static_cast<int32_t>(std::floor(out_pt.y));
      const int32_t wz = static_cast<int32_t>(std::floor(out_pt.z));
      if (wy >= 0 && wy < VoxelChunk::CHUNK_Y) {
        const int32_t cx = floor_div_i32(wx, VoxelChunk::CHUNK_X);
        const int32_t cz = floor_div_i32(wz, VoxelChunk::CHUNK_Z);
        const auto it = flat_chunks_.find(flat_chunk_key(cx, cz));
        if (it != flat_chunks_.end()) {
          const int32_t lx = wx - cx * VoxelChunk::CHUNK_X;
          const int32_t lz = wz - cz * VoxelChunk::CHUNK_Z;
          if (!it->second.solid(lx, wy, lz)) {
            const VoxelMaterial mat = kBlockHotbar[hotbar_slot_].material;
            it->second.set_material(lx, wy, lz, mat, 63);
            it->second.set_solid(lx, wy, lz, true);
            mark_voxel_dirty(wx, wz);
            rebuild_flat_collision_world();
            ++pending_block_place_sfx_;
          }
        }
      }
    }
    return;
  }
  if (false) {
    targeted_addr_.reset();
    return;
  }
  // Pick along the crosshair ray, but measure reach from the player's eye so
  // the third-person orbit distance neither extends nor shortens it.
  constexpr float k_reach = 7.0f;
  constexpr float k_eye_height = 1.6f;
  const glm::vec3 feet = local_player.transform.position;
  const glm::vec3 player_up = glm::dot(feet, feet) > 1.0e-6f
                                  ? glm::normalize(feet)
                                  : glm::vec3(0.0f, 1.0f, 0.0f);
  const glm::vec3 eye = feet + player_up * k_eye_height;
  const glm::vec3 ray_origin = camera.transform.position;
  const BlockPick pick = pick_block(
      block_world_, ray_origin, camera.forward(), eye, k_reach,
      glm::length(eye - ray_origin) + k_reach);

  targeted_addr_ = pick.hit;
  targeted_hit_pos_ = pick.hit.has_value()
                          ? block_world_.world_from_address(*pick.hit)
                          : glm::dvec3(0.0);
  targeted_face_normal_ = pick.face_normal;
  if (!pick.hit.has_value()) {
    return;
  }

  if (input.left_click_pressed) {
    const BlockAddress addr = *pick.hit;
    VoxelChunk &chunk = block_world_.get_or_generate_chunk(addr);
    chunk.set_material(addr.block.x, addr.block.y, addr.block.z,
                       VoxelMaterial::Air);
    chunk.set_solid(addr.block.x, addr.block.y, addr.block.z, false);
    expedition_mission_.on_block_removed(active_body_index_);
    record_block_edit(active_body_index_, addr, VoxelMaterial::Air, false);
    if (net_client_.is_connected()) {
      NetBlockEdit net_edit{};
      net_edit.chunk.body_id = static_cast<uint32_t>(active_body_index_);
      net_edit.chunk.face = static_cast<uint8_t>(addr.sector);
      net_edit.chunk.shell = static_cast<uint8_t>(addr.shell);
      net_edit.chunk.x = static_cast<int16_t>(addr.chunk.x);
      net_edit.chunk.y = static_cast<int16_t>(addr.chunk.y);
      net_edit.chunk.z = static_cast<int16_t>(addr.chunk.z);
      net_edit.local_x = static_cast<int16_t>(addr.block.x);
      net_edit.local_y = static_cast<int16_t>(addr.block.y);
      net_edit.local_z = static_cast<int16_t>(addr.block.z);
      net_edit.material = static_cast<uint8_t>(VoxelMaterial::Air);
      net_edit.solid = 0;
      net_client_.send_block_edit(net_edit);
    }
    ++pending_block_break_sfx_;
    particles_.emit_burst(
        camera_relative_position(targeted_hit_pos_, scene.camera_origin),
        player_up, glm::vec3(0.65f), 10, 4.0f);
    request_save();
    invalidate_block_meshes(addr);
    return;
  }

  if (!input.right_click_pressed || !pick.place.has_value() ||
      block_overlaps_capsule(block_world_, *pick.place,
                             glm::dvec3(local_player.transform.position),
                             local_player.controller.capsuleRadius,
                             local_player.controller.capsuleHeight)) {
    return;
  }
  const BlockAddress place = *pick.place;
  VoxelChunk &chunk = block_world_.get_or_generate_chunk(place);
  if (chunk.material(place.block.x, place.block.y, place.block.z) !=
      VoxelMaterial::Air) {
    return;
  }
  const VoxelMaterial material = kBlockHotbar[hotbar_slot_].material;
  chunk.set_material(place.block.x, place.block.y, place.block.z, material);
  chunk.set_solid(place.block.x, place.block.y, place.block.z, true);
  expedition_mission_.on_block_placed(active_body_index_);
  record_block_edit(active_body_index_, place, material, true);
  if (net_client_.is_connected()) {
    NetBlockEdit net_edit{};
    net_edit.chunk.body_id = static_cast<uint32_t>(active_body_index_);
    net_edit.chunk.face = static_cast<uint8_t>(place.sector);
    net_edit.chunk.shell = static_cast<uint8_t>(place.shell);
    net_edit.chunk.x = static_cast<int16_t>(place.chunk.x);
    net_edit.chunk.y = static_cast<int16_t>(place.chunk.y);
    net_edit.chunk.z = static_cast<int16_t>(place.chunk.z);
    net_edit.local_x = static_cast<int16_t>(place.block.x);
    net_edit.local_y = static_cast<int16_t>(place.block.y);
    net_edit.local_z = static_cast<int16_t>(place.block.z);
    net_edit.material = static_cast<uint8_t>(material);
    net_edit.solid = 1;
    net_client_.send_block_edit(net_edit);
  }
  ++pending_block_place_sfx_;
  particles_.emit_burst(
      camera_relative_position(block_world_.world_from_address(place),
                               scene.camera_origin),
      player_up, kBlockHotbar[hotbar_slot_].swatch, 6, 2.5f);
  request_save();
  invalidate_block_meshes(place);
}

bool Engine::save_persistent_game() {
  PersistentGameState state{};
  state.expedition_stage = expedition_mission_.stage();
  state.character = session_state_.selected_character;
  state.active_body_index = active_body_index_;
  state.player_local_position = glm::dvec3(local_player.transform.position);
  state.block_edits = persistent_block_edits_;
  std::string error;
  if (!save_persistent_game_state(platform_services, state, error)) {
    spdlog::warn("Could not save game state: {}", error);
    return false;
  }
  return true;
}

void Engine::update_first_person_camera(PlayerEntity &player,
                                        Camera &out_camera, float dt) {
  update_first_person_camera(player, player.transform.position, out_camera, dt);
}

void Engine::update_first_person_camera(PlayerEntity &player,
                                         const glm::vec3 &render_position,
                                         Camera &out_camera, float dt) {
  // WHY use view override: The Camera class computes view from
  // yawPitchRoll which assumes world-Y-up. On a sphere planet the local "up"
  // varies by position. We compute the view matrix directly with glm::lookAt
  // in the local tangent frame, then set it as an override so the renderer
  // uses the correct orientation regardless of planet curvature.

  glm::vec3 local_up(0.0f, 1.0f, 0.0f);
  glm::vec3 north(0.0f, 0.0f, 1.0f);
  glm::vec3 east(1.0f, 0.0f, 0.0f);
  if (collision_world.has_planet_surface_collider()) {
    local_up = glm::normalize(render_position);
    if (glm::length(local_up) < 0.1f) local_up = glm::vec3(0.0f, 1.0f, 0.0f);
    north = player_surface_orientation::reference_forward(player.camera_rig, local_up);
    east = player_surface_orientation::east_from_forward(north, local_up);
  }

  const float yaw_rad = glm::radians(player.camera_rig.yaw);
  const float pitch_rad = glm::radians(player.camera_rig.pitch);

  // View direction: yaw rotates in tangent plane, pitch tilts up/down.
  // Positive pitch = look up (away from surface), negative = look down.
  const glm::vec3 view_dir = glm::normalize(
      std::cos(pitch_rad) * (std::sin(yaw_rad) * east + std::cos(yaw_rad) * north)
      + std::sin(pitch_rad) * local_up);

  // Camera at player eye position: 1.6m above feet along radial up.
  // In third-person (distance > 0) the eye orbits backwards along -view_dir
  // around a pivot at pivotHeight above the feet.
  constexpr float k_eye_height = 1.6f;
  const bool third_person = player.camera_rig.distance > 0.0f;
  const float pivot_height =
      third_person ? player.camera_rig.pivotHeight : k_eye_height;
  glm::vec3 pivot = render_position + local_up * pivot_height;
  if (third_person) {
    // Over-the-right-shoulder framing keeps the crosshair (and the pick ray)
    // off the avatar's back. The offset shrinks when zoomed in and stops
    // short of any wall beside the player.
    constexpr float k_shoulder_offset = 0.65f;
    const glm::vec3 right = glm::cross(view_dir, local_up);
    if (glm::dot(right, right) > 1.0e-6f) {
      const glm::vec3 right_dir = glm::normalize(right);
      float offset = k_shoulder_offset *
                     std::clamp(player.camera_rig.distance / 2.5f, 0.0f, 1.0f);
      float hit_distance = 0.0f;
      if (collision_world.has_planet_surface_collider() &&
          collision_world.raycast(pivot, right_dir, offset + 0.3f,
                                  hit_distance)) {
        offset = std::clamp(hit_distance - 0.3f, 0.0f, offset);
      }
      pivot += right_dir * offset;
    }
  }
  glm::vec3 orbit_origin = pivot;
  float orbit_distance = player.camera_rig.distance;
  if (third_person) {
    constexpr float k_position_alpha = 12.0f;
    constexpr float k_distance_alpha = 7.0f;
    if (!third_person_camera_initialized_) {
      third_person_pivot_ = pivot;
      third_person_smoothed_distance_ = orbit_distance;
      third_person_camera_initialized_ = true;
    } else {
      const float position_alpha =
          1.0f - std::exp(-k_position_alpha * std::max(dt, 0.0f));
      const float distance_alpha =
          1.0f - std::exp(-k_distance_alpha * std::max(dt, 0.0f));
      third_person_pivot_ += (pivot - third_person_pivot_) * position_alpha;
      third_person_smoothed_distance_ +=
          (player.camera_rig.distance - third_person_smoothed_distance_) *
          distance_alpha;
    }
    orbit_origin = third_person_pivot_;
    orbit_distance = third_person_smoothed_distance_;
  }
  glm::vec3 eye_pos = orbit_origin - view_dir * orbit_distance;

  if (third_person && collision_world.has_planet_surface_collider()) {
    const float k_padding = out_camera.z_near + 0.08f;
    constexpr int k_ray_count = 5;
    const glm::vec3 to_camera = -view_dir;
    const glm::vec3 side = glm::normalize(
        std::fabs(glm::dot(to_camera, local_up)) < 0.98f
            ? glm::cross(to_camera, local_up)
            : glm::cross(to_camera, glm::vec3(0.0f, 1.0f, 0.0f)));
    const glm::vec3 vertical = glm::normalize(glm::cross(side, to_camera));
    float best_hit = orbit_distance;
    for (int i = 0; i < k_ray_count; ++i) {
      const bool center = i == 0;
      const float ring = center ? 0.0f : 0.32f;
      const float angle = 1.5707964f * static_cast<float>(i - 1);
      const glm::vec3 offset = center
          ? glm::vec3(0.0f)
          : glm::normalize(side * std::cos(angle) +
                           vertical * std::sin(angle)) * ring;
      const glm::vec3 ray_origin = pivot + offset;
      const glm::vec3 ray_direction =
          glm::normalize(to_camera + offset * 0.5f);
      const float max_range = orbit_distance + glm::length(offset);
      float hit_distance = 0.0f;
      if (collision_world.raycast(ray_origin, ray_direction, max_range,
                                  hit_distance)) {
        best_hit = std::min(best_hit, hit_distance - glm::length(offset));
      }
    }
    // Pull the camera in front of any terrain between the pivot and the
    // desired eye so it never clips into voxels behind the player.
    if (best_hit < orbit_distance) {
      orbit_distance = std::max(0.0f, best_hit - k_padding);
      eye_pos = orbit_origin - view_dir * orbit_distance;
      third_person_smoothed_distance_ = orbit_distance;
    }
  }
  const glm::vec3 camera_position = eye_pos;

  // Build view matrix from local tangent frame using glm::lookAt.
  // This correctly handles any position on the sphere — camera up is
  // always the local radial direction.
  const glm::mat4 view_matrix = glm::lookAt(
      glm::vec3(camera_position),
      glm::vec3(camera_position + view_dir),
      glm::vec3(local_up));

  out_camera.set_view_override(view_matrix);
  out_camera.transform.position = camera_position;
  // euler_radians unused when view override is active, but keep in sync
  // for any debug display that reads them.
  out_camera.transform.euler_radians.y = std::atan2(view_dir.x, -view_dir.z);
  out_camera.transform.euler_radians.x =
      -std::asin(std::clamp(view_dir.y, -1.0f, 1.0f));
  out_camera.transform.euler_radians.z = 0.0f;
}

void Engine::append_ship_hud() {
  const SpaceshipEnvironment environment = ship_environment();
  const CelestialBody &here =
      solar_system_.bodies()[static_cast<size_t>(active_body_index_)];
  const auto metres = [](double value) {
    return value >= 1000.0
        ? std::to_string(static_cast<int>(value / 100.0) / 10) + "." +
              std::to_string(static_cast<int>(value / 100.0) % 10) + "KM"
        : std::to_string(static_cast<int>(value)) + "M";
  };
  append_screen_rect(scene.debug_screen, 0.40f, -0.60f, 0.96f, -0.94f,
                     glm::vec3(0.02f, 0.02f, 0.02f));
  append_screen_label(scene.debug_screen, "SHIP  " + uppercase_ascii(here.name),
                      0.44f, -0.66f, 0.0048f, glm::vec3(1.0f, 0.86f, 0.40f));
  append_screen_label(
      scene.debug_screen,
      "SPEED " + std::to_string(static_cast<int>(glm::length(ship_.velocity))) +
          " M/S   ALT " +
          metres(std::max(0.0, spaceship_altitude(ship_, environment))),
      0.44f, -0.74f, 0.0042f, glm::vec3(0.92f, 0.96f, 1.0f));
  append_screen_label(scene.debug_screen,
                      ship_.landed ? "LANDED  SPACE LIFT  E EXIT"
                                   : "W/S THRUST  MOUSE STEER  A/D ROLL",
                      0.44f, -0.82f, 0.0036f, glm::vec3(0.70f, 0.80f, 0.90f));
  append_screen_label(scene.debug_screen,
                      "SPACE/CTRL LIFT  SHIFT BOOST",
                      0.44f, -0.89f, 0.0036f, glm::vec3(0.70f, 0.80f, 0.90f));

  // Destination markers: every other non-star body, labelled with range.
  const glm::mat4 vp = camera.projection(sky_navigation_aspect_ratio_) *
                       camera.view();
  const glm::dvec3 origin = solar_system_.body_position(active_body_index_);
  std::vector<glm::vec2> placed_labels;
  for (int32_t i = 0; i < solar_system_.body_count(); ++i) {
    const CelestialBody &body = solar_system_.bodies()[static_cast<size_t>(i)];
    if (i == active_body_index_ || body.is_star) {
      continue;
    }
    const glm::dvec3 relative = body.position - origin;
    glm::vec4 clip = vp * glm::vec4(glm::vec3(relative), 1.0f);
    const bool behind = clip.w <= 0.0f;
    if (behind) {
      // Mirror targets behind the camera so their marker pins to the edge
      // on the side you'd turn toward.
      clip = glm::vec4(-clip.x, -clip.y, clip.z, std::max(0.001f, -clip.w));
    }
    glm::vec2 marker(clip.x / clip.w, clip.y / clip.w);
    if (behind || std::fabs(marker.x) > 0.9f || marker.y > 0.9f ||
        marker.y < -0.5f) {
      const float scale = std::max(
          {std::fabs(marker.x) / 0.9f, marker.y / 0.9f, -marker.y / 0.5f,
           1.0f});
      marker /= scale;
    }
    const float x = marker.x;
    float y = marker.y;
    // Stack labels that would overlap (bodies in nearly the same direction).
    for (bool moved = true; moved;) {
      moved = false;
      for (const glm::vec2 &other : placed_labels) {
        if (std::fabs(other.x - x) < 0.3f && std::fabs(other.y - y) < 0.05f) {
          y -= 0.06f;
          moved = true;
        }
      }
    }
    placed_labels.push_back(glm::vec2(x, y));
    const double range =
        std::max(0.0, glm::length(relative - ship_.position) -
                          body.orbital.radius);
    append_screen_cursor(scene.debug_screen, glm::vec2(x, y),
                         glm::vec3(0.40f, 1.0f, 0.86f));
    append_screen_label(scene.debug_screen,
                        uppercase_ascii(body.name) + " " + metres(range),
                        x + 0.02f, y - 0.03f, 0.0040f,
                        glm::vec3(0.40f, 1.0f, 0.86f));
  }
}

void Engine::refresh_overlay_text() {
  scene.debug_screen = RenderMesh{};
  scene.debug_screen.content_hash = frame_index + 1;

  UiContext ui;
  ui.begin(scene.debug_screen, last_surface_.width, last_surface_.height,
           last_surface_.dpi_scale, ui_cursor_pos_,
           ui_left_click_pressed_);

  if (loading_active_) {
    const float alpha = loading_alpha();
    const float ring_a = loading_ring_alpha();
    const float w = ui.width();
    const float h = ui.height();
    const float cx = w * 0.5f;
    const float cy = h * 0.5f;

    // Pure black deep-space backdrop for the monumental 3D voxel title card.
    const glm::vec3 black(0.0f, 0.0f, 0.0f);
    ui.rect({0.0f, 0.0f, w, h}, black, alpha);

    // Lower zone positioned over the receding 3D space floor underneath VOXOV.
    const float lower_cy = cy + 0.34f * 0.5f * h;
    if (title_state_ == TitleCardState::Loading || loading_preview_) {
      // Account for perspective scale (cam_z=2.10, ring z=0.25 => 1.135x).
      const float ring_bottom_y = cy + (0.34f + 0.095f) * 1.135f * 0.5f * h;
      const int dot_count = static_cast<int>(loading_elapsed_ * 3.0f) % 4;
      const std::string label =
          std::string("LOADING") + std::string(static_cast<size_t>(dot_count), '.');
      const UiRect label_rect{cx - 120.0f, ring_bottom_y + 22.0f, 240.0f, 20.0f};
      ui.text_centered(label, label_rect, 15.0f,
                       glm::vec3(0.72f) * (alpha * ring_a));
    } else if (title_state_ == TitleCardState::Ready) {
      const float btn_w = std::min(200.0f, std::max(145.0f, w * 0.16f));
      const float btn_gap = 14.0f;
      const float btn_h = 46.0f;
      const float total_w = btn_w * 2.0f + btn_gap;
      const UiRect play_rect{cx - total_w * 0.5f, lower_cy - btn_h * 0.5f, btn_w, btn_h};
      const UiRect char_rect{play_rect.x + btn_w + btn_gap, lower_cy - btn_h * 0.5f, btn_w, btn_h};

      const bool play_hovered = ui.hovered(play_rect);
      ui.rect(play_rect, play_hovered ? glm::vec3(1.0f) : glm::vec3(0.86f), 0.96f * alpha);
      ui.rect({play_rect.x + 1.5f, play_rect.y + 1.5f,
               play_rect.w - 3.0f, play_rect.h - 3.0f},
              play_hovered ? glm::vec3(0.20f) : glm::vec3(0.08f), 0.96f * alpha);
      ui.text_centered("PLAY", play_rect, 16.0f, glm::vec3(0.98f) * alpha);
      if (play_hovered && ui.clicked()) {
        title_play_clicked_ = true;
      }

      const bool char_hovered = ui.hovered(char_rect);
      ui.rect(char_rect, char_hovered ? glm::vec3(0.95f) : glm::vec3(0.42f), 0.96f * alpha);
      ui.rect({char_rect.x + 1.5f, char_rect.y + 1.5f,
               char_rect.w - 3.0f, char_rect.h - 3.0f},
              char_hovered ? glm::vec3(0.14f) : glm::vec3(0.03f), 0.96f * alpha);
      ui.text_centered("CHARACTER", char_rect, 15.0f, glm::vec3(0.86f) * alpha);
      if (char_hovered && ui.clicked()) {
        title_character_clicked_ = true;
      }

      const UiRect hint_rect{cx - 220.0f, lower_cy + btn_h * 0.5f + 22.0f, 440.0f, 18.0f};
      ui.text_centered("ENTER / SPACE / CLICK TO PLAY", hint_rect, 13.0f,
                       glm::vec3(0.55f) * alpha);
    }
    return;
  }

  if (character_editor_open_) {
    draw_character_editor_ui(ui);
    return;
  }

  if (session_state_.menu_open) {
    ui.rect({0.0f, 0.0f, ui.width(), ui.height()}, ui.theme().backdrop,
            ui.theme().backdrop_alpha);

    const GuiMenuView &menu = session_state_.menu_view;
    const float panel_w = std::min(480.0f, std::max(280.0f, ui.width() - 48.0f));
    constexpr float kPad = 24.0f;
    constexpr float kBtnH = 40.0f;
    constexpr float kBtnGap = 8.0f;
    constexpr float kHeaderH = 66.0f;
    const float guide_h =
        menu.guide_lines.empty()
            ? 0.0f
            : (14.0f + static_cast<float>(menu.guide_lines.size()) * 20.0f);
    const float status_h = menu.status.empty() ? 0.0f : 34.0f;
    constexpr float kFooterH = 34.0f;
    const float items_h =
        static_cast<float>(menu.items.size()) * kBtnH +
        static_cast<float>(std::max<size_t>(1, menu.items.size()) - 1) * kBtnGap;
    const float panel_h =
        kPad + kHeaderH + items_h + guide_h + status_h + kFooterH + kPad;
    const float px = (ui.width() - panel_w) * 0.5f;
    const float py = std::max(24.0f, (ui.height() - panel_h) * 0.5f);

    ui.panel({px, py, panel_w, panel_h}, ui.theme().accent, 1.0f);
    ui.text("VOXOV", px + kPad, py + 16.0f, 12.0f, ui.theme().accent);
    if (!menu.title.empty()) {
      ui.text(menu.title, px + kPad, py + 34.0f, 22.0f,
              ui.theme().text_primary);
    }
    ui.divider(px + kPad, py + kPad + kHeaderH - 10.0f, panel_w - 2.0f * kPad);

    float cy = py + kPad + kHeaderH;
    for (size_t i = 0; i < menu.items.size(); ++i) {
      const UiRect btn_r{px + kPad, cy, panel_w - 2.0f * kPad, kBtnH};
      const bool selected = static_cast<int>(i) == menu.selected;
      const bool is_quit = menu.items[i] == "QUIT GAME";
      if (ui.hovered(btn_r)) {
        pending_menu_hover_index_ = static_cast<int>(i);
      }
      if (ui.button(btn_r, menu.items[i], selected, is_quit)) {
        pending_menu_activate_index_ = static_cast<int>(i);
      }
      cy += kBtnH + kBtnGap;
    }

    if (!menu.guide_lines.empty()) {
      cy += 8.0f;
      for (const std::string &line : menu.guide_lines) {
        ui.text(line, px + kPad, cy, 13.0f, ui.theme().text_muted);
        cy += 20.0f;
      }
    }
    if (!menu.status.empty()) {
      cy += 6.0f;
      ui.rect({px + kPad, cy, panel_w - 2.0f * kPad, 26.0f},
              glm::vec3(0.07f, 0.07f, 0.07f), 0.94f);
      ui.text("STATUS: " + menu.status, px + kPad + 10.0f, cy + 6.0f, 13.0f,
              ui.theme().accent_alt);
      cy += 30.0f;
    }

    ui.text("ESC Resume/Back   Click or Enter Select   Ctrl+Q Quit",
            px + kPad, py + panel_h - 26.0f, 12.0f, ui.theme().text_muted);

    // Touch users tap menu buttons directly; no stray legacy text line.
    return;
  }

  if (sky_navigation_mode_) {
    append_screen_rect(scene.debug_screen, -0.97f, 0.91f, -0.30f, 0.73f,
                       glm::vec3(0.02f, 0.02f, 0.02f));
    append_screen_label(scene.debug_screen, "SKY NAVIGATION", -0.93f, 0.86f,
                        0.0058f, glm::vec3(0.80f, 0.95f, 1.0f));
    append_screen_label(
        scene.debug_screen,
        sky_navigation_locked_
            ? "ENTER UNLOCK   F6 CLOSE"
            : "MOVE CURSOR TO SELECT   ENTER LOCK   F6 CLOSE",
        -0.93f, 0.78f, 0.0042f, glm::vec3(0.65f, 0.78f, 0.86f));
    append_screen_label(scene.debug_screen,
                        std::string(expedition_mission_.status()), -0.93f,
                        0.69f, 0.0043f, glm::vec3(0.92f, 0.95f, 1.0f));

    append_screen_cursor(scene.debug_screen, sky_navigation_cursor_ndc_,
                         glm::vec3(0.95f, 0.98f, 1.0f));

    const glm::mat4 vp = camera.projection(sky_navigation_aspect_ratio_) *
                         camera.view();
    const glm::dvec3 planet_orbit_pos =
        solar_system_.body_position(active_body_index_);
    const glm::dvec3 player_world =
        glm::dvec3(local_player.transform.position);
    for (int32_t i = 0; i < solar_system_.body_count(); ++i) {
      if (!is_sky_navigation_target(i, active_body_index_)) continue;
      const CelestialBody &body = solar_system_.bodies()[static_cast<size_t>(i)];
      const glm::dvec3 body_world = body.position - planet_orbit_pos;
      glm::vec4 clip = vp * glm::vec4(glm::vec3(body_world), 1.0f);
      if (clip.w <= 0.0f) {
        clip.x = -clip.x;
        clip.y = -clip.y;
        clip.w = std::max(0.001f, -clip.w);
      }
      float x = clip.x / clip.w;
      float y = clip.y / clip.w;
      x = std::clamp(x, -0.88f, 0.88f);
      y = std::clamp(y, -0.78f, 0.78f);

      const bool selected = i == sky_navigation_target_index_;
      const glm::vec3 label_color = sky_navigation_locked_ && selected
          ? glm::vec3(1.0f, 0.84f, 0.28f)
          : selected ? glm::vec3(0.38f, 1.0f, 0.86f)
                     : glm::vec3(0.80f, 0.88f, 0.94f);
      const std::string name = uppercase_ascii(body.name);
      const double distance = glm::length(body_world - player_world);
      const std::string distance_text = distance >= 1000.0
          ? std::to_string(static_cast<int>(distance / 1000.0)) + "KM"
          : std::to_string(static_cast<int>(distance)) + "M";
      append_screen_label(scene.debug_screen,
                          (selected ? "> " : "  ") + name + " " + distance_text,
                          x - 0.06f, y, selected ? 0.0058f : 0.0048f,
                          label_color);
    }
    return;
  }

  if (touch_controls_visible_) {
    const TouchHudLayout layout = compute_touch_hud_layout(ui.width(), ui.height());
    auto to_ui = [](TouchRect r) { return UiRect{r.x, r.y, r.w, r.h}; };
    auto touch_pill = [&](TouchRect tr, const std::string &lbl, bool active) {
      const UiRect r = to_ui(tr);
      ui.panel(r, active ? ui.theme().accent : ui.theme().panel_border,
               active ? 1.5f : 1.0f);
      ui.text_centered(lbl, r, 13.0f,
                       active ? ui.theme().text_selected : ui.theme().text_primary);
    };
    touch_pill(layout.menu, "MENU", false);
    touch_pill(layout.cam, "CAM", local_player.camera_rig.distance > 0.1f);
    touch_pill(layout.debug, "DBG", session_state_.devhud_enabled);

    // Virtual movement pad with crisp crosshair guide lines.
    const UiRect mp = to_ui(layout.move_pad);
    ui.panel(mp, ui.theme().panel_border, 1.0f);
    ui.rect({mp.x + mp.w * 0.5f - 0.5f, mp.y + 12.0f, 1.0f, mp.h - 24.0f},
            ui.theme().panel_border, 0.35f);
    ui.rect({mp.x + 12.0f, mp.y + mp.h * 0.5f - 0.5f, mp.w - 24.0f, 1.0f},
            ui.theme().panel_border, 0.35f);
    ui.text_centered("MOVE", mp, 12.0f, ui.theme().text_muted);

    touch_pill(layout.jump, "JUMP", true);
    touch_pill(layout.run, "RUN",
               last_touch_run_active_);
    touch_pill(layout.dig, "DIG", false);
    touch_pill(layout.use, "USE", false);
    touch_pill(layout.crouch, "CROUCH",
               last_touch_crouch_active_);
  }

  if (piloting_ship_) {
    append_ship_hud();
  } else {
    constexpr float kSlot = 44.0f;
    constexpr float kGap = 8.0f;
    const float total_w = static_cast<float>(kBlockHotbarSize) * kSlot +
                          static_cast<float>(kBlockHotbarSize - 1) * kGap;
    const float bar_w = total_w + 24.0f;
    const float bar_h = kSlot + 42.0f;
    const float bar_x = (ui.width() - bar_w) * 0.5f;
    const float bar_y = ui.height() - bar_h - 18.0f;
    ui.panel({bar_x, bar_y, bar_w, bar_h}, ui.theme().accent, 1.5f);
    ui.text_centered(kBlockHotbar[hotbar_slot_].label,
                     {bar_x, bar_y + 6.0f, bar_w, 18.0f}, 13.0f,
                     ui.theme().text_primary);
    const float slots_x = bar_x + 12.0f;
    const float slots_y = bar_y + 26.0f;
    for (size_t i = 0; i < kBlockHotbarSize; ++i) {
      const float sx = slots_x + static_cast<float>(i) * (kSlot + kGap);
      const bool active = i == hotbar_slot_;
      ui.rect({sx - 2.0f, slots_y - 2.0f, kSlot + 4.0f, kSlot + 4.0f},
              active ? ui.theme().accent : glm::vec3(0.26f, 0.26f, 0.26f),
              active ? 0.98f : 0.78f);
      const glm::vec3 swatch =
          glm::pow(kBlockHotbar[i].swatch, glm::vec3(0.75f));
      ui.rect({sx, slots_y, kSlot, kSlot}, swatch, 0.96f);
      ui.text(std::to_string(i + 1), sx + 4.0f, slots_y + 3.0f, 11.0f,
              active ? glm::vec3(1.0f, 1.0f, 1.0f)
                     : glm::vec3(0.84f, 0.84f, 0.84f));
    }
    if (player_near_ship()) {
      ui.text_centered("E  BOARD SHIP",
                       {0.0f, bar_y - 32.0f, ui.width(), 22.0f}, 14.0f,
                       glm::vec3(1.0f, 0.88f, 0.45f));
    }
  }

  {
    const float cx = ui.width() * 0.5f;
    const float cy = ui.height() * 0.5f;
    constexpr float kArm = 8.0f;
    constexpr float kThick = 2.0f;
    constexpr float kPad = 1.0f;
    const glm::vec3 shadow(0.04f, 0.06f, 0.09f);
    const glm::vec3 fg(0.96f, 0.98f, 1.0f);
    ui.rect({cx - kArm - kPad, cy - kThick * 0.5f - kPad,
             (kArm + kPad) * 2.0f, kThick + kPad * 2.0f},
            shadow, 0.72f);
    ui.rect({cx - kThick * 0.5f - kPad, cy - kArm - kPad,
             kThick + kPad * 2.0f, (kArm + kPad) * 2.0f},
            shadow, 0.72f);
    ui.rect({cx - kArm, cy - kThick * 0.5f, kArm * 2.0f, kThick}, fg, 0.96f);
    ui.rect({cx - kThick * 0.5f, cy - kArm, kThick, kArm * 2.0f}, fg, 0.96f);
  }

  if (!session_state_.devhud_enabled) {
    if (touch_controls_visible_) {
      return;
    }
    const std::string hint = "ESC Menu   F3 Debug   1-7 / Wheel Blocks";
    const float hint_w = ui.measure_text_width(hint, 12.0f) + 24.0f;
    ui.panel({16.0f, ui.height() - 44.0f, hint_w, 28.0f},
             ui.theme().panel_border, 1.0f);
    ui.text(hint, 28.0f, ui.height() - 36.0f, 12.0f, ui.theme().text_muted);
    return;
  }

  const ProfilingSnapshot &profiling = render_stats.profiling;
  const BlockAddress player_dbg_addr =
      block_world_.address_from_world(
          glm::dvec3(local_player.transform.position));

  auto fmt_ms = [](double v) -> std::string {
    return std::to_string(v).substr(0, 5);
  };
  auto fmt_f2 = [](double v) -> std::string {
    return std::to_string(static_cast<int>(v * 100.0) / 100.0).substr(0, 5);
  };

  std::vector<std::string> perf_lines;
  perf_lines.push_back(
      "FPS " + std::to_string(static_cast<int>(render_stats.fps + 0.5)) +
      "   FRAME " + fmt_ms(render_stats.frame_ms) + "ms   CPU " +
      fmt_ms(render_stats.cpu_ms) + "ms");
  perf_lines.push_back(
      "RENDER " + fmt_ms(render_stats.render_cpu_ms) + "ms   FIXED " +
      fmt_ms(render_stats.fixed_cpu_ms) + "ms x" +
      std::to_string(render_stats.fixed_steps));
  perf_lines.push_back(
      "GEN " + fmt_ms(render_stats.chunk_gen_ms) + "ms  MESH " +
      fmt_ms(render_stats.mesh_build_ms) + "ms  GPU " +
      fmt_ms(render_stats.gpu_upload_ms) + "ms");
  perf_lines.push_back(
      "GAME " + fmt_ms(profiling.gameplay_cpu_ms) + "ms  ANIM " +
      fmt_ms(profiling.animation_cpu_ms) + "ms  PHYS " +
      fmt_ms(profiling.physics_cpu_ms) + "ms");
  perf_lines.push_back(
      "DRAWS " + std::to_string(render_stats.draw_call_count) +
      "  OPAQUES " + std::to_string(scene.opaque_meshes.size()) +
      "  VERTS " + std::to_string(render_stats.total_vertices));
  perf_lines.push_back(
      "CHUNKS " + std::to_string(render_stats.streamed_chunk_count) +
      "   LOD " + std::to_string(render_stats.lod_chunk_count[0]) + "/" +
      std::to_string(render_stats.lod_chunk_count[1]) + "/" +
      std::to_string(render_stats.lod_chunk_count[2]) + "/" +
      std::to_string(render_stats.lod_chunk_count[3]));
  perf_lines.push_back(
      "MEM " + std::to_string(bytes_to_kib(profiling.memory_current_bytes)) +
      "/" + std::to_string(bytes_to_kib(profiling.memory_total_bytes)) +
      " KiB (" + std::to_string(profiling.memory_current_allocations) + "/" +
      std::to_string(profiling.memory_total_allocations) + ")");
  perf_lines.push_back(
      "EVENTS " + std::to_string(presentation_frame_events_seen_) +
      "  COL " + std::to_string(collision_count_) +
      "  NET " + std::to_string(net_events_seen_));
  perf_lines.push_back("NET STATUS: " + last_net_status_);

  std::vector<std::string> world_lines;
  const glm::vec3 local_up = glm::normalize(local_player.transform.position);
  world_lines.push_back(
      "POS (" +
      std::to_string(static_cast<int>(local_player.transform.position.x)) + ", " +
      std::to_string(static_cast<int>(local_player.transform.position.y)) + ", " +
      std::to_string(static_cast<int>(local_player.transform.position.z)) +
      ")  TERRAIN H " +
      std::to_string(block_world_.terrain_height_at(glm::dvec3(local_up))));
  world_lines.push_back(
      "SECTOR " + std::to_string(static_cast<int>(player_dbg_addr.sector)) +
      "  SHELL " + std::to_string(player_dbg_addr.shell) +
      "  CHUNK (" + std::to_string(player_dbg_addr.chunk.x) + "," +
      std::to_string(player_dbg_addr.chunk.y) + "," +
      std::to_string(player_dbg_addr.chunk.z) + ")");
  world_lines.push_back(
      std::string("GROUNDED ") +
      (local_player.controller.grounded ? "YES" : "NO") +
      "  VEL " + std::to_string(static_cast<int>(
          glm::length(local_player.controller.velocity))) +
      "  " + player_locomotion_state_name(local_player.locomotion.state));
  world_lines.push_back(
      "CAM YAW " + std::to_string(static_cast<int>(local_player.camera_rig.yaw)) +
      "  PITCH " + std::to_string(static_cast<int>(local_player.camera_rig.pitch)) +
      "  DIST " + std::to_string(static_cast<int>(local_player.camera_rig.distance)));
  if (targeted_addr_.has_value()) {
    const BlockAddress &ta = *targeted_addr_;
    world_lines.push_back(
        "TARGET (" + std::to_string(ta.block.x) + "," +
        std::to_string(ta.block.y) + "," + std::to_string(ta.block.z) +
        ")  N(" + std::to_string(static_cast<int>(targeted_face_normal_.x)) +
        "," + std::to_string(static_cast<int>(targeted_face_normal_.y)) +
        "," + std::to_string(static_cast<int>(targeted_face_normal_.z)) + ")");
  } else {
    world_lines.push_back("TARGET NONE");
  }
  world_lines.push_back(
      std::string("FLY [F4] ") + (debug_fly_mode_ ? "ON" : "OFF") +
      "   VEG [F5] " + vegetation::vegetation_style_name(vegetation_style_));

  std::string body_name = "?";
  {
    const auto &bodies = solar_system_.bodies();
    if (active_body_index_ >= 0 &&
        active_body_index_ < static_cast<int32_t>(bodies.size())) {
      body_name = bodies[static_cast<size_t>(active_body_index_)].name;
    }
  }
  const double planet_radius = block_world_.planet().radius;
  const double altitude =
      (flight_vehicle_spawned_ && flight_vehicle_.state().engine_active)
          ? glm::length(flight_vehicle_.state().position) - planet_radius
          : glm::length(glm::dvec3(local_player.transform.position)) -
                planet_radius;
  world_lines.push_back(
      "BODY " + uppercase_ascii(body_name) + " (" + active_frame_label_ +
      ")  ALT " + std::to_string(static_cast<int>(altitude)) + "m");
  world_lines.push_back(
      std::string("ATMO ") + (atmosphere_enabled_ ? "ON" : "OFF") +
      "  SUN COS " + fmt_f2(atmosphere_state_.sun_angle_cos) +
      "  T " + std::to_string(static_cast<int>(solar_system_time_)) + "s");

  if (flight_vehicle_spawned_) {
    const auto &vs = flight_vehicle_.state();
    world_lines.push_back(
        std::string("SHIP ENG ") + (vs.engine_active ? "ON(T)" : "OFF(T)") +
        "  THR " + std::to_string(static_cast<int>(vs.throttle * 100)) + "%" +
        "  SPD " + std::to_string(static_cast<int>(glm::length(vs.velocity))) +
        "m/s");
  }
  if (!last_hud_message_.empty()) {
    world_lines.push_back(last_hud_message_);
  }

  auto draw_debug_card = [&](float x_px, float w_px, const std::string &title,
                             const std::vector<std::string> &lines,
                             const glm::vec3 &accent) {
    constexpr float kTop = 16.0f;
    constexpr float kPad = 14.0f;
    constexpr float kLineH = 18.0f;
    constexpr float kHeaderH = 30.0f;
    const float h_px =
        kHeaderH + static_cast<float>(lines.size()) * kLineH + kPad;
    ui.panel({x_px, kTop, w_px, h_px}, accent, 1.0f);
    ui.text(title, x_px + kPad, kTop + 9.0f, 13.0f, accent);
    ui.divider(x_px + kPad, kTop + kHeaderH - 2.0f, w_px - 2.0f * kPad);
    std::string body;
    for (size_t i = 0; i < lines.size(); ++i) {
      if (i > 0) body += "\n";
      body += lines[i];
    }
    ui.text(body, x_px + kPad, kTop + kHeaderH + 4.0f, 12.0f,
            ui.theme().text_primary, 1.18f);
  };

  const float card_w = std::min(430.0f, std::max(260.0f, ui.width() * 0.36f));
  draw_debug_card(16.0f, card_w, "PERF & ENGINE  [F3]", perf_lines,
                  ui.theme().accent);
  draw_debug_card(ui.width() - card_w - 16.0f, card_w, "WORLD & PLAYER",
                  world_lines, ui.theme().accent_alt);
}


bool Engine::consume_menu_interaction(int &out_hover_index,
                                      int &out_activate_index) {
  out_hover_index = pending_menu_hover_index_;
  out_activate_index = pending_menu_activate_index_;
  pending_menu_hover_index_ = -1;
  pending_menu_activate_index_ = -1;
  return out_hover_index >= 0 || out_activate_index >= 0;
}

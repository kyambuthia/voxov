#include "engine_gameplay/animation/skeletal_animator.hpp"

#include "engine_render/debug_draw/debug_draw.hpp"

#include <algorithm>
#include <array>
#include <cmath>

namespace {
constexpr size_t J(SkeletonJoint joint) {
    return static_cast<size_t>(joint);
}

constexpr float kThighLen = 0.44f;
constexpr float kShinLen = 0.42f;
constexpr float kUpperArmLen = 0.30f;
constexpr float kForeArmLen = 0.27f;

// True forward kinematics for a leg: knee_bend >= 0 ALWAYS bends the shin backward
// behind the knee (never hyperextends/inverts).
void place_leg_fk(SkeletonPose &pose,
                  SkeletonJoint hip_j,
                  SkeletonJoint knee_j,
                  SkeletonJoint foot_j,
                  float hip_pitch_rad,
                  float knee_bend_rad) {
    const float kb = std::max(0.02f, knee_bend_rad);
    const glm::vec3 hip = pose.local_joints[J(hip_j)];
    const glm::vec3 knee = hip + glm::vec3(
        0.0f,
        -std::cos(hip_pitch_rad) * kThighLen,
        std::sin(hip_pitch_rad) * kThighLen);
    const float shin_ang = hip_pitch_rad - kb;
    const glm::vec3 foot = knee + glm::vec3(
        0.0f,
        -std::cos(shin_ang) * kShinLen,
        std::sin(shin_ang) * kShinLen);
    pose.local_joints[J(knee_j)] = knee;
    pose.local_joints[J(foot_j)] = foot;
}

// True forward kinematics for an arm: elbow_bend >= 0 ALWAYS bends the forearm
// forward/upward at the elbow (never hyperextends backward).
void place_arm_fk(SkeletonPose &pose,
                  SkeletonJoint sh_j,
                  SkeletonJoint el_j,
                  SkeletonJoint ha_j,
                  float side_sign,
                  float shoulder_pitch_rad,
                  float elbow_bend_rad,
                  float splay_out_rad = 0.14f) {
    const float eb = std::max(0.04f, elbow_bend_rad);
    const glm::vec3 sh = pose.local_joints[J(sh_j)];
    const float out_x = side_sign * std::sin(splay_out_rad) * kUpperArmLen;
    const float cy = -std::cos(shoulder_pitch_rad) * std::cos(splay_out_rad) * kUpperArmLen;
    const float cz = std::sin(shoulder_pitch_rad) * kUpperArmLen;
    const glm::vec3 elbow = sh + glm::vec3(out_x, cy, cz);
    const float fore_ang = shoulder_pitch_rad + eb;
    const glm::vec3 hand = elbow + glm::vec3(
        side_sign * 0.02f,
        -std::cos(fore_ang) * kForeArmLen,
        std::sin(fore_ang) * kForeArmLen);
    pose.local_joints[J(el_j)] = elbow;
    pose.local_joints[J(ha_j)] = hand;
}

void apply_standing_pose(SkeletonPose &pose) {
    pose.local_joints[J(SkeletonJoint::Pelvis)] = glm::vec3(0.0f, 0.94f, 0.0f);
    pose.local_joints[J(SkeletonJoint::Spine)]  = glm::vec3(0.0f, 1.19f, 0.0f);
    pose.local_joints[J(SkeletonJoint::Chest)]  = glm::vec3(0.0f, 1.44f, 0.01f);
    pose.local_joints[J(SkeletonJoint::Head)]   = glm::vec3(0.0f, 1.77f, 0.01f);

    pose.local_joints[J(SkeletonJoint::ShoulderL)] = glm::vec3(-0.27f, 1.42f, 0.01f);
    pose.local_joints[J(SkeletonJoint::ShoulderR)] = glm::vec3( 0.27f, 1.42f, 0.01f);
    pose.local_joints[J(SkeletonJoint::HipL)]      = glm::vec3(-0.15f, 0.94f, 0.0f);
    pose.local_joints[J(SkeletonJoint::HipR)]      = glm::vec3( 0.15f, 0.94f, 0.0f);

    // Relaxed athletic stance: slight natural knee & elbow bend (never locked/inverted).
    place_arm_fk(pose, SkeletonJoint::ShoulderL, SkeletonJoint::ElbowL, SkeletonJoint::HandL, -1.0f, 0.02f, 0.22f, 0.16f);
    place_arm_fk(pose, SkeletonJoint::ShoulderR, SkeletonJoint::ElbowR, SkeletonJoint::HandR,  1.0f, 0.02f, 0.22f, 0.16f);
    place_leg_fk(pose, SkeletonJoint::HipL, SkeletonJoint::KneeL, SkeletonJoint::FootL, 0.06f, 0.10f);
    place_leg_fk(pose, SkeletonJoint::HipR, SkeletonJoint::KneeR, SkeletonJoint::FootR, 0.06f, 0.10f);
}

void apply_idle_motion(SkeletonPose &pose, float phase, float blend) {
    const float s = std::sin(phase);
    const float c = std::cos(phase * 0.5f);
    const float w = 0.25f + 0.75f * std::clamp(blend, 0.0f, 1.0f);

    pose.local_joints[J(SkeletonJoint::Pelvis)].y += 0.010f * c * w;
    pose.local_joints[J(SkeletonJoint::Chest)].y  += 0.012f * c * w;
    pose.local_joints[J(SkeletonJoint::Head)].y   += 0.014f * c * w;
    pose.local_joints[J(SkeletonJoint::ShoulderL)].y += 0.012f * c * w;
    pose.local_joints[J(SkeletonJoint::ShoulderR)].y += 0.012f * c * w;

    place_arm_fk(pose, SkeletonJoint::ShoulderL, SkeletonJoint::ElbowL, SkeletonJoint::HandL,
                 -1.0f, 0.03f + 0.05f * s * w, 0.24f + 0.06f * c * w, 0.16f);
    place_arm_fk(pose, SkeletonJoint::ShoulderR, SkeletonJoint::ElbowR, SkeletonJoint::HandR,
                  1.0f, 0.03f - 0.05f * s * w, 0.24f + 0.06f * c * w, 0.16f);
    place_leg_fk(pose, SkeletonJoint::HipL, SkeletonJoint::KneeL, SkeletonJoint::FootL,
                 0.06f + 0.02f * c * w, 0.10f + 0.03f * c * w);
    place_leg_fk(pose, SkeletonJoint::HipR, SkeletonJoint::KneeR, SkeletonJoint::FootR,
                 0.06f + 0.02f * c * w, 0.10f + 0.03f * c * w);
}

void apply_walk_or_run(SkeletonPose &pose, float phase, float stride_scale) {
    const float s = std::sin(phase);
    const float c = std::cos(phase);
    const float is_run = std::clamp((stride_scale - 0.95f) / 0.45f, 0.0f, 1.0f);

    const float hip_amp   = glm::mix(0.52f, 0.88f, is_run);
    const float sh_amp    = glm::mix(0.46f, 0.84f, is_run);
    const float bounce    = glm::mix(0.035f, 0.075f, is_run) * std::fabs(c);
    const float lean_z    = glm::mix(0.03f, 0.11f, is_run);

    pose.local_joints[J(SkeletonJoint::Pelvis)].y += bounce - 0.03f;
    pose.local_joints[J(SkeletonJoint::Spine)].z  += lean_z * 0.55f;
    pose.local_joints[J(SkeletonJoint::Chest)].z  += lean_z;
    pose.local_joints[J(SkeletonJoint::Chest)].y  += bounce;
    pose.local_joints[J(SkeletonJoint::Head)].z   += lean_z * 1.1f;
    pose.local_joints[J(SkeletonJoint::Head)].y   += bounce;
    pose.local_joints[J(SkeletonJoint::ShoulderL)].z += lean_z;
    pose.local_joints[J(SkeletonJoint::ShoulderR)].z += lean_z;
    pose.local_joints[J(SkeletonJoint::ShoulderL)].y += bounce;
    pose.local_joints[J(SkeletonJoint::ShoulderR)].y += bounce;
    pose.local_joints[J(SkeletonJoint::HipL)].y += bounce - 0.03f;
    pose.local_joints[J(SkeletonJoint::HipR)].y += bounce - 0.03f;

    // Legs: knee bends naturally back during swing-through (c > 0 / c < 0) and push-off.
    const float l_hip = hip_amp * s + 0.08f;
    const float r_hip = -hip_amp * s + 0.08f;
    const float l_swing = std::max(0.0f, c);
    const float r_swing = std::max(0.0f, -c);
    const float l_knee = glm::mix(0.18f, 0.42f, is_run) + glm::mix(0.62f, 1.10f, is_run) * l_swing;
    const float r_knee = glm::mix(0.18f, 0.42f, is_run) + glm::mix(0.62f, 1.10f, is_run) * r_swing;

    place_leg_fk(pose, SkeletonJoint::HipL, SkeletonJoint::KneeL, SkeletonJoint::FootL, l_hip, l_knee);
    place_leg_fk(pose, SkeletonJoint::HipR, SkeletonJoint::KneeR, SkeletonJoint::FootR, r_hip, r_knee);

    // Opposite arms with crisp forward-bent elbows (higher bend when running & driving forward).
    const float l_sh = -sh_amp * s;
    const float r_sh =  sh_amp * s;
    const float base_el = glm::mix(0.38f, 1.15f, is_run);
    const float l_el = base_el + glm::mix(0.32f, 0.45f, is_run) * std::max(0.0f, -s);
    const float r_el = base_el + glm::mix(0.32f, 0.45f, is_run) * std::max(0.0f,  s);

    place_arm_fk(pose, SkeletonJoint::ShoulderL, SkeletonJoint::ElbowL, SkeletonJoint::HandL,
                 -1.0f, l_sh, l_el, 0.14f);
    place_arm_fk(pose, SkeletonJoint::ShoulderR, SkeletonJoint::ElbowR, SkeletonJoint::HandR,
                  1.0f, r_sh, r_el, 0.14f);
}

void apply_jump(SkeletonPose &pose, float phase) {
    const float t = std::sin(phase * 0.5f);
    const float rise = 0.22f + 0.06f * t;
    for (glm::vec3 &joint : pose.local_joints) {
        joint.y += rise;
    }

    pose.local_joints[J(SkeletonJoint::Chest)].z += 0.05f;
    pose.local_joints[J(SkeletonJoint::Head)].z += 0.06f;

    // Classic tucked jump pose: knees forward & sharply bent, arms raised forward & bent.
    place_leg_fk(pose, SkeletonJoint::HipL, SkeletonJoint::KneeL, SkeletonJoint::FootL, 0.85f, 1.15f);
    place_leg_fk(pose, SkeletonJoint::HipR, SkeletonJoint::KneeR, SkeletonJoint::FootR, 0.42f, 0.72f);
    place_arm_fk(pose, SkeletonJoint::ShoulderL, SkeletonJoint::ElbowL, SkeletonJoint::HandL, -1.0f, 1.10f, 0.95f, 0.30f);
    place_arm_fk(pose, SkeletonJoint::ShoulderR, SkeletonJoint::ElbowR, SkeletonJoint::HandR,  1.0f, 0.75f, 1.10f, 0.30f);
}

void apply_crawl(SkeletonPose &pose, float phase) {
    const float s = std::sin(phase);
    const float c = std::cos(phase);
    for (glm::vec3 &joint : pose.local_joints) {
        joint.y *= 0.48f;
        joint.z += 0.18f;
    }

    pose.local_joints[J(SkeletonJoint::Pelvis)].y -= 0.05f;
    pose.local_joints[J(SkeletonJoint::Spine)].z += 0.14f;
    pose.local_joints[J(SkeletonJoint::Chest)].z += 0.22f;
    pose.local_joints[J(SkeletonJoint::Head)].z += 0.32f;
    pose.local_joints[J(SkeletonJoint::Head)].y += 0.03f;

    pose.local_joints[J(SkeletonJoint::HandL)].z += 0.30f + 0.10f * s;
    pose.local_joints[J(SkeletonJoint::HandR)].z += 0.30f - 0.10f * s;
    pose.local_joints[J(SkeletonJoint::ElbowL)].z += 0.15f + 0.065f * s;
    pose.local_joints[J(SkeletonJoint::ElbowR)].z += 0.15f - 0.065f * s;
    pose.local_joints[J(SkeletonJoint::HandL)].y += 0.05f * std::max(0.0f, s);
    pose.local_joints[J(SkeletonJoint::HandR)].y += 0.05f * std::max(0.0f, -s);

    pose.local_joints[J(SkeletonJoint::FootL)].z += -0.24f - 0.08f * s;
    pose.local_joints[J(SkeletonJoint::FootR)].z += -0.24f + 0.08f * s;
    pose.local_joints[J(SkeletonJoint::KneeL)].z += -0.19f - 0.04f * c;
    pose.local_joints[J(SkeletonJoint::KneeR)].z += -0.19f + 0.04f * c;
    pose.local_joints[J(SkeletonJoint::KneeL)].y += 0.05f * std::max(0.0f, -s);
    pose.local_joints[J(SkeletonJoint::KneeR)].y += 0.05f * std::max(0.0f, s);
    pose.local_joints[J(SkeletonJoint::Pelvis)].x += 0.022f * s;
    pose.local_joints[J(SkeletonJoint::Chest)].x -= 0.03f * s;
    pose.local_joints[J(SkeletonJoint::Head)].x -= 0.038f * s;
}

glm::mat3 block_frame(const glm::vec3 &a, const glm::vec3 &b) {
    const glm::vec3 delta = b - a;
    if (glm::dot(delta, delta) < 0.000001f) {
        return glm::mat3(1.0f);
    }
    const glm::vec3 up = glm::normalize(delta);
    const glm::vec3 reference = std::fabs(up.z) < 0.95f
        ? glm::vec3(0.0f, 0.0f, 1.0f) : glm::vec3(1.0f, 0.0f, 0.0f);
    const glm::vec3 right = glm::normalize(glm::cross(up, reference));
    return glm::mat3(right, up, glm::cross(right, up));
}

void append_block(RenderMesh &dst, const glm::vec3 &center,
                  const glm::vec3 &half, const glm::mat3 &frame,
                  const glm::vec3 &color) {
    const glm::vec3 corners[8] = {
        {-half.x, -half.y, -half.z}, {half.x, -half.y, -half.z},
        {-half.x, half.y, -half.z}, {half.x, half.y, -half.z},
        {-half.x, -half.y, half.z}, {half.x, -half.y, half.z},
        {-half.x, half.y, half.z}, {half.x, half.y, half.z}
    };
    constexpr uint32_t faces[6][4] = {
        {0, 2, 3, 1}, {4, 5, 7, 6}, {0, 4, 6, 2},
        {1, 3, 7, 5}, {2, 6, 7, 3}, {0, 1, 5, 4}
    };
    for (const auto &face : faces) {
        const glm::vec3 normal = glm::normalize(frame * glm::cross(
            corners[face[1]] - corners[face[0]],
            corners[face[2]] - corners[face[0]]));
        const uint32_t base = static_cast<uint32_t>(dst.vertices.size());
        for (uint32_t index : face) {
            dst.vertices.push_back({center + frame * corners[index], color, normal});
        }
        dst.indices.insert(dst.indices.end(),
                           {base, base + 1, base + 2, base, base + 2, base + 3});
    }
}

void append_joint(RenderMesh &dst, const glm::vec3 &p, float r, const glm::vec3 &color) {
    append_mesh(dst, build_debug_sphere_mesh(p, r, color));
}
}

SkeletonPose SkeletalAnimator::sample_pose(PlayerAnimState state, float phase, float blend) {
    SkeletonPose pose{};
    apply_standing_pose(pose);
    const float clamped_blend = std::clamp(blend, 0.0f, 1.0f);
    apply_idle_motion(pose, phase, clamped_blend);

    if (player_anim_is_walk_cycle(state) ||
        state == PlayerAnimState::StartMove ||
        state == PlayerAnimState::PivotLeft ||
        state == PlayerAnimState::PivotRight ||
        state == PlayerAnimState::TurnInPlaceLeft ||
        state == PlayerAnimState::TurnInPlaceRight ||
        state == PlayerAnimState::MovingTurn) {
        apply_walk_or_run(pose, phase, 0.82f + 0.24f * clamped_blend);
    } else if (player_anim_is_run_cycle(state)) {
        apply_walk_or_run(pose, phase, 1.15f + 0.34f * clamped_blend);
    } else if (state == PlayerAnimState::JumpTakeoff ||
               state == PlayerAnimState::JumpLoop ||
               state == PlayerAnimState::FallLoop ||
               state == PlayerAnimState::LandSoft ||
               state == PlayerAnimState::LandHard) {
        apply_jump(pose, phase);
    } else if (state == PlayerAnimState::StopMove ||
               state == PlayerAnimState::Recovery) {
        apply_crawl(pose, phase);
    } else {
        // Idle keeps standing pose.
    }

    return pose;
}

void SkeletalAnimator::append_blocky_mesh(
    RenderMesh &dst,
    const SkeletonPose &pose,
    const glm::vec3 &feet_position,
    const glm::quat &orientation,
    const glm::vec3 &color) {
    const glm::mat3 frame = glm::mat3_cast(orientation);
    const auto world = [&](SkeletonJoint joint) {
        return feet_position + frame * pose.local_joints[J(joint)];
    };
    const glm::vec3 forward = frame * glm::vec3(0.0f, 0.0f, 1.0f);
    const glm::vec3 right_axis = frame * glm::vec3(1.0f, 0.0f, 0.0f);
    const glm::vec3 up_axis = frame * glm::vec3(0.0f, 1.0f, 0.0f);

    const glm::vec3 jacket = color * glm::vec3(0.92f, 0.94f, 0.96f);
    const glm::vec3 jacket_trim = color * glm::vec3(0.68f, 0.76f, 0.88f);
    const glm::vec3 trousers = glm::vec3(0.24f, 0.28f, 0.36f);
    const glm::vec3 boots = glm::vec3(0.14f, 0.15f, 0.19f);
    const glm::vec3 accent = color * glm::vec3(1.0f, 0.82f, 0.42f);
    const glm::vec3 skin = glm::vec3(0.92f, 0.76f, 0.62f);
    const glm::vec3 visor = glm::vec3(0.12f, 0.18f, 0.26f);

    const glm::vec3 pelvis = world(SkeletonJoint::Pelvis);
    const glm::vec3 chest = world(SkeletonJoint::Chest);
    const glm::vec3 head = world(SkeletonJoint::Head);
    const glm::vec3 spine_mid = 0.5f * (pelvis + chest);
    const glm::vec3 neck = 0.5f * (chest + head) + up_axis * 0.02f;

    const glm::vec3 shoulder_l = world(SkeletonJoint::ShoulderL);
    const glm::vec3 elbow_l = world(SkeletonJoint::ElbowL);
    const glm::vec3 hand_l = world(SkeletonJoint::HandL);
    const glm::vec3 shoulder_r = world(SkeletonJoint::ShoulderR);
    const glm::vec3 elbow_r = world(SkeletonJoint::ElbowR);
    const glm::vec3 hand_r = world(SkeletonJoint::HandR);
    const glm::vec3 hip_l = world(SkeletonJoint::HipL);
    const glm::vec3 knee_l = world(SkeletonJoint::KneeL);
    const glm::vec3 foot_l = world(SkeletonJoint::FootL);
    const glm::vec3 hip_r = world(SkeletonJoint::HipR);
    const glm::vec3 knee_r = world(SkeletonJoint::KneeR);
    const glm::vec3 foot_r = world(SkeletonJoint::FootR);

    // Pelvis + belt + torso + jacket chest
    append_block(dst, pelvis, glm::vec3(0.19f, 0.10f, 0.125f), frame, trousers);
    append_block(dst, pelvis + up_axis * 0.085f, glm::vec3(0.205f, 0.032f, 0.135f), frame, boots);
    append_block(dst, pelvis + up_axis * 0.085f + forward * 0.138f, glm::vec3(0.045f, 0.028f, 0.015f), frame, accent);
    append_block(dst, spine_mid, glm::vec3(0.20f, 0.20f, 0.135f), frame, jacket);
    append_block(dst, chest, glm::vec3(0.23f, 0.16f, 0.15f), frame, jacket);
    append_block(dst, chest + up_axis * 0.15f, glm::vec3(0.14f, 0.03f, 0.12f), frame, jacket_trim);

    // Neck + head + recessed visor/helmet cap
    append_block(dst, neck, glm::vec3(0.065f, 0.075f, 0.065f), frame, skin);
    append_block(dst, head, glm::vec3(0.135f, 0.145f, 0.135f), frame, skin);
    append_block(dst, head + up_axis * 0.10f, glm::vec3(0.145f, 0.06f, 0.145f), frame, jacket_trim);
    append_block(dst, head + forward * 0.132f + up_axis * 0.015f, glm::vec3(0.105f, 0.045f, 0.022f), frame, visor);
    append_block(dst, head + forward * 0.138f + up_axis * 0.02f - right_axis * 0.055f, glm::vec3(0.022f, 0.018f, 0.012f), frame, accent);
    append_block(dst, head + forward * 0.138f + up_axis * 0.02f + right_axis * 0.055f, glm::vec3(0.022f, 0.018f, 0.012f), frame, accent);

    // Explorer backpack
    const glm::vec3 pack_center = chest - forward * 0.175f - up_axis * 0.02f;
    append_block(dst, pack_center, glm::vec3(0.145f, 0.18f, 0.065f), frame, jacket_trim);
    append_block(dst, pack_center - forward * 0.062f + up_axis * 0.08f, glm::vec3(0.11f, 0.03f, 0.015f), frame, accent);

    const auto append_limb = [&](const glm::vec3 &a, const glm::vec3 &b,
                                 float thickness, const glm::vec3 &limb_color) {
        const glm::mat3 limb_frame = block_frame(a, b);
        const glm::vec3 mid = 0.5f * (a + b);
        const glm::vec3 half(thickness, 0.5f * glm::length(b - a) + 0.015f, thickness);
        append_block(dst, mid, half, limb_frame, limb_color);
    };

    // Arms + shoulder pads + gloves
    append_block(dst, shoulder_l, glm::vec3(0.072f, 0.06f, 0.072f), frame, jacket_trim);
    append_limb(shoulder_l, elbow_l, 0.056f, jacket);
    append_limb(elbow_l, hand_l, 0.048f, jacket_trim);
    append_block(dst, hand_l, glm::vec3(0.056f), block_frame(elbow_l, hand_l), accent);

    append_block(dst, shoulder_r, glm::vec3(0.072f, 0.06f, 0.072f), frame, jacket_trim);
    append_limb(shoulder_r, elbow_r, 0.056f, jacket);
    append_limb(elbow_r, hand_r, 0.048f, jacket_trim);
    append_block(dst, hand_r, glm::vec3(0.056f), block_frame(elbow_r, hand_r), accent);

    // Legs + boots
    append_limb(hip_l, knee_l, 0.072f, trousers);
    append_limb(knee_l, foot_l, 0.062f, trousers);
    append_block(dst, foot_l + up_axis * 0.04f + forward * 0.025f,
                 glm::vec3(0.082f, 0.048f, 0.125f), frame, boots);

    append_limb(hip_r, knee_r, 0.072f, trousers);
    append_limb(knee_r, foot_r, 0.062f, trousers);
    append_block(dst, foot_r + up_axis * 0.04f + forward * 0.025f,
                 glm::vec3(0.082f, 0.048f, 0.125f), frame, boots);
}

void SkeletalAnimator::append_debug_skeleton(
    RenderMesh &dst,
    const SkeletonPose &pose,
    const glm::vec3 &feet_position,
    const glm::quat &orientation,
    const glm::vec3 &color,
    float line_thickness) {
    const glm::mat3 frame = glm::mat3_cast(orientation);
    const glm::vec3 forward = frame * glm::vec3(0.0f, 0.0f, 1.0f);
    const glm::vec3 right_axis = frame * glm::vec3(1.0f, 0.0f, 0.0f);
    const glm::vec3 up_axis = frame * glm::vec3(0.0f, 1.0f, 0.0f);

    std::array<glm::vec3, static_cast<size_t>(SkeletonJoint::Count)> world{};
    for (size_t i = 0; i < world.size(); ++i) {
        world[i] = feet_position + orientation * pose.local_joints[i];
    }

    const glm::vec3 bone_shade = color * glm::vec3(0.86f, 0.84f, 0.78f);
    const glm::vec3 socket_dark(0.10f, 0.11f, 0.14f);
    const float r_bone = std::max(0.024f, line_thickness * 0.78f);

    const auto append_bone_seg = [&](SkeletonJoint a, SkeletonJoint b, float radius) {
        const glm::vec3 pa = world[J(a)];
        const glm::vec3 pb = world[J(b)];
        const glm::mat3 bf = block_frame(pa, pb);
        const glm::vec3 mid = 0.5f * (pa + pb);
        const float half_len = 0.5f * glm::length(pb - pa);
        append_block(dst, mid, glm::vec3(radius, half_len, radius), bf, color);
    };

    // Skull + jaw + eye sockets
    const glm::vec3 head = world[J(SkeletonJoint::Head)];
    append_block(dst, head + up_axis * 0.02f, glm::vec3(0.125f, 0.12f, 0.125f), frame, color);
    append_block(dst, head - up_axis * 0.09f + forward * 0.03f, glm::vec3(0.085f, 0.04f, 0.095f), frame, bone_shade);
    append_block(dst, head + forward * 0.122f + up_axis * 0.02f - right_axis * 0.048f, glm::vec3(0.026f, 0.026f, 0.014f), frame, socket_dark);
    append_block(dst, head + forward * 0.122f + up_axis * 0.02f + right_axis * 0.048f, glm::vec3(0.026f, 0.026f, 0.014f), frame, socket_dark);

    // Spine + ribcage + pelvis
    append_bone_seg(SkeletonJoint::Pelvis, SkeletonJoint::Spine, r_bone * 1.05f);
    append_bone_seg(SkeletonJoint::Spine, SkeletonJoint::Chest, r_bone * 1.05f);
    append_bone_seg(SkeletonJoint::Chest, SkeletonJoint::Head, r_bone * 0.90f);

    const glm::vec3 chest = world[J(SkeletonJoint::Chest)];
    const glm::vec3 spine = world[J(SkeletonJoint::Spine)];
    const glm::vec3 pelvis = world[J(SkeletonJoint::Pelvis)];
    for (int r = 0; r < 3; ++r) {
        const float t = static_cast<float>(r) * 0.35f;
        const glm::vec3 rib_pos = glm::mix(chest, spine, t);
        const float rib_w = 0.165f - 0.018f * static_cast<float>(r);
        append_block(dst, rib_pos, glm::vec3(rib_w, 0.022f, 0.105f), frame, bone_shade);
    }
    append_block(dst, pelvis, glm::vec3(0.175f, 0.055f, 0.095f), frame, bone_shade);

    // Collarbone + arms
    append_bone_seg(SkeletonJoint::Chest, SkeletonJoint::ShoulderL, r_bone * 0.85f);
    append_bone_seg(SkeletonJoint::ShoulderL, SkeletonJoint::ElbowL, r_bone * 0.85f);
    append_bone_seg(SkeletonJoint::ElbowL, SkeletonJoint::HandL, r_bone * 0.72f);

    append_bone_seg(SkeletonJoint::Chest, SkeletonJoint::ShoulderR, r_bone * 0.85f);
    append_bone_seg(SkeletonJoint::ShoulderR, SkeletonJoint::ElbowR, r_bone * 0.85f);
    append_bone_seg(SkeletonJoint::ElbowR, SkeletonJoint::HandR, r_bone * 0.72f);

    // Hips + legs + bony feet
    append_bone_seg(SkeletonJoint::Pelvis, SkeletonJoint::HipL, r_bone);
    append_bone_seg(SkeletonJoint::HipL, SkeletonJoint::KneeL, r_bone);
    append_bone_seg(SkeletonJoint::KneeL, SkeletonJoint::FootL, r_bone * 0.85f);
    append_block(dst, world[J(SkeletonJoint::FootL)] + up_axis * 0.025f + forward * 0.03f,
                 glm::vec3(0.052f, 0.024f, 0.095f), frame, bone_shade);

    append_bone_seg(SkeletonJoint::Pelvis, SkeletonJoint::HipR, r_bone);
    append_bone_seg(SkeletonJoint::HipR, SkeletonJoint::KneeR, r_bone);
    append_bone_seg(SkeletonJoint::KneeR, SkeletonJoint::FootR, r_bone * 0.85f);
    append_block(dst, world[J(SkeletonJoint::FootR)] + up_axis * 0.025f + forward * 0.03f,
                 glm::vec3(0.052f, 0.024f, 0.095f), frame, bone_shade);

    const float jr = r_bone * 1.25f;
    append_joint(dst, world[J(SkeletonJoint::ShoulderL)], jr, bone_shade);
    append_joint(dst, world[J(SkeletonJoint::ElbowL)], jr * 0.9f, bone_shade);
    append_joint(dst, world[J(SkeletonJoint::HandL)], jr * 0.8f, color);
    append_joint(dst, world[J(SkeletonJoint::ShoulderR)], jr, bone_shade);
    append_joint(dst, world[J(SkeletonJoint::ElbowR)], jr * 0.9f, bone_shade);
    append_joint(dst, world[J(SkeletonJoint::HandR)], jr * 0.8f, color);
    append_joint(dst, world[J(SkeletonJoint::HipL)], jr, bone_shade);
    append_joint(dst, world[J(SkeletonJoint::KneeL)], jr * 0.95f, bone_shade);
    append_joint(dst, world[J(SkeletonJoint::HipR)], jr, bone_shade);
    append_joint(dst, world[J(SkeletonJoint::KneeR)], jr * 0.95f, bone_shade);
}

void SkeletalAnimator::append_custom_mesh(
    RenderMesh &dst,
    const SkeletonPose &pose,
    const glm::vec3 &feet_position,
    const glm::quat &orientation,
    const CharacterDesign &design) {
    const glm::mat3 frame = glm::mat3_cast(orientation);
    const auto world = [&](SkeletonJoint joint) {
        return feet_position + frame * pose.local_joints[J(joint)];
    };
    const glm::vec3 forward = frame * glm::vec3(0.0f, 0.0f, 1.0f);
    const glm::vec3 right_axis = frame * glm::vec3(1.0f, 0.0f, 0.0f);
    const glm::vec3 up_axis = frame * glm::vec3(0.0f, 1.0f, 0.0f);

    float w_scale = 1.0f;
    if (design.build == CharacterBuild::Chunky) w_scale = 1.18f;
    else if (design.build == CharacterBuild::Slim) w_scale = 0.84f;

    const glm::vec3 skin = design.part_color(CharacterPart::Skin);
    const glm::vec3 hair = design.part_color(CharacterPart::Hair);
    const glm::vec3 torso = design.part_color(CharacterPart::Torso);
    const glm::vec3 accent = design.part_color(CharacterPart::Accent);
    const glm::vec3 pants = design.part_color(CharacterPart::Pants);
    const glm::vec3 boots = design.part_color(CharacterPart::Boots);
    const glm::vec3 eye_dark(0.07f, 0.08f, 0.10f);

    const glm::vec3 pelvis = world(SkeletonJoint::Pelvis);
    const glm::vec3 chest = world(SkeletonJoint::Chest);
    const glm::vec3 head = world(SkeletonJoint::Head);
    const glm::vec3 torso_mid = 0.5f * (pelvis + chest);
    const glm::vec3 neck = 0.5f * (chest + head) + up_axis * 0.02f;

    const glm::vec3 shoulder_l = world(SkeletonJoint::ShoulderL);
    const glm::vec3 elbow_l = world(SkeletonJoint::ElbowL);
    const glm::vec3 hand_l = world(SkeletonJoint::HandL);
    const glm::vec3 shoulder_r = world(SkeletonJoint::ShoulderR);
    const glm::vec3 elbow_r = world(SkeletonJoint::ElbowR);
    const glm::vec3 hand_r = world(SkeletonJoint::HandR);
    const glm::vec3 hip_l = world(SkeletonJoint::HipL);
    const glm::vec3 knee_l = world(SkeletonJoint::KneeL);
    const glm::vec3 foot_l = world(SkeletonJoint::FootL);
    const glm::vec3 hip_r = world(SkeletonJoint::HipR);
    const glm::vec3 knee_r = world(SkeletonJoint::KneeR);
    const glm::vec3 foot_r = world(SkeletonJoint::FootR);

    auto append_limb = [&](const glm::vec3 &a, const glm::vec3 &b, float thick, float depth, const glm::vec3 &col) {
        const glm::vec3 d = b - a;
        const float half_len = std::max(0.04f, glm::length(d) * 0.52f);
        append_block(dst, 0.5f * (a + b), glm::vec3(thick, half_len, depth), block_frame(a, b), col);
    };

    // Head & face
    const float hs = 0.155f * (0.94f + 0.06f * w_scale);
    append_block(dst, neck, glm::vec3(0.078f, 0.115f, 0.078f), frame, skin * 0.90f);
    append_block(dst, head, glm::vec3(hs, 0.165f, hs), frame, skin);
    // Crisp voxel eyes
    append_block(dst, head + forward * (hs + 0.008f) + up_axis * 0.015f - right_axis * 0.055f,
                 glm::vec3(0.025f, 0.028f, 0.010f), frame, eye_dark);
    append_block(dst, head + forward * (hs + 0.008f) + up_axis * 0.015f + right_axis * 0.055f,
                 glm::vec3(0.025f, 0.028f, 0.010f), frame, eye_dark);

    // Headgear attachments
    switch (design.headgear) {
    case CharacterHeadgear::Hair:
        append_block(dst, head + up_axis * 0.155f, glm::vec3(hs + 0.015f, 0.048f, hs + 0.015f), frame, hair);
        append_block(dst, head - forward * (hs * 0.72f) + up_axis * 0.02f, glm::vec3(hs + 0.012f, 0.135f, 0.055f), frame, hair);
        append_block(dst, head + forward * (hs - 0.01f) + up_axis * 0.105f, glm::vec3(hs + 0.01f, 0.032f, 0.035f), frame, hair);
        break;
    case CharacterHeadgear::Cap:
        append_block(dst, head + up_axis * 0.145f, glm::vec3(hs + 0.022f, 0.055f, hs + 0.022f), frame, hair);
        append_block(dst, head + forward * (hs + 0.085f) + up_axis * 0.095f, glm::vec3(hs + 0.018f, 0.022f, 0.105f), frame, accent);
        break;
    case CharacterHeadgear::Visor:
        append_block(dst, head + up_axis * 0.02f + forward * (hs + 0.016f), glm::vec3(hs + 0.016f, 0.058f, 0.032f), frame, accent);
        append_block(dst, head + up_axis * 0.155f, glm::vec3(hs + 0.020f, 0.048f, hs + 0.020f), frame, hair);
        append_block(dst, head - right_axis * (hs + 0.025f) + up_axis * 0.02f, glm::vec3(0.025f, 0.065f, 0.065f), frame, hair);
        append_block(dst, head + right_axis * (hs + 0.025f) + up_axis * 0.02f, glm::vec3(0.025f, 0.065f, 0.065f), frame, hair);
        break;
    case CharacterHeadgear::Crown:
        append_block(dst, head + up_axis * 0.18f, glm::vec3(hs + 0.016f, 0.032f, hs + 0.016f), frame, accent);
        append_block(dst, head + up_axis * 0.24f - right_axis * (hs - 0.01f) + forward * (hs - 0.01f), glm::vec3(0.032f, 0.042f, 0.032f), frame, accent);
        append_block(dst, head + up_axis * 0.24f + right_axis * (hs - 0.01f) + forward * (hs - 0.01f), glm::vec3(0.032f, 0.042f, 0.032f), frame, accent);
        append_block(dst, head + up_axis * 0.26f + forward * hs, glm::vec3(0.032f, 0.055f, 0.032f), frame, accent);
        append_block(dst, head + up_axis * 0.24f - forward * (hs - 0.01f), glm::vec3(0.040f, 0.042f, 0.032f), frame, accent);
        break;
    case CharacterHeadgear::Horns:
        append_block(dst, head + up_axis * 0.145f, glm::vec3(hs + 0.014f, 0.040f, hs + 0.014f), frame, hair);
        append_block(dst, head + up_axis * 0.21f - right_axis * (hs + 0.035f), glm::vec3(0.040f, 0.065f, 0.040f), frame, accent);
        append_block(dst, head + up_axis * 0.21f + right_axis * (hs + 0.035f), glm::vec3(0.040f, 0.065f, 0.040f), frame, accent);
        append_block(dst, head + up_axis * 0.29f - right_axis * (hs + 0.055f), glm::vec3(0.028f, 0.055f, 0.028f), frame, accent);
        append_block(dst, head + up_axis * 0.29f + right_axis * (hs + 0.055f), glm::vec3(0.028f, 0.055f, 0.028f), frame, accent);
        break;
    case CharacterHeadgear::None:
    default:
        break;
    }

    // Torso
    const float tw = 0.215f * w_scale;
    const float td = 0.125f * w_scale;
    append_block(dst, torso_mid, glm::vec3(tw, 0.255f, td), frame, torso);
    append_block(dst, pelvis + up_axis * 0.03f, glm::vec3(tw + 0.008f, 0.042f, td + 0.008f), frame, accent);

    if (design.torso_style == CharacterTorsoStyle::Striped) {
        append_block(dst, torso_mid + up_axis * 0.08f, glm::vec3(tw + 0.006f, 0.038f, td + 0.006f), frame, accent);
        append_block(dst, torso_mid - up_axis * 0.06f, glm::vec3(tw + 0.006f, 0.038f, td + 0.006f), frame, accent);
    } else if (design.torso_style == CharacterTorsoStyle::Jacket) {
        append_block(dst, torso_mid + forward * (td + 0.006f), glm::vec3(0.040f, 0.245f, 0.014f), frame, accent);
        append_block(dst, chest + up_axis * 0.045f, glm::vec3(tw * 0.85f, 0.042f, td + 0.012f), frame, accent * 0.92f);
    } else if (design.torso_style == CharacterTorsoStyle::Armor) {
        append_block(dst, chest - up_axis * 0.05f + forward * (td + 0.018f),
                     glm::vec3(tw * 0.86f, 0.125f, 0.025f), frame, accent);
        append_block(dst, shoulder_l + up_axis * 0.045f, glm::vec3(0.095f * w_scale, 0.055f, 0.105f * w_scale), frame, accent);
        append_block(dst, shoulder_r + up_axis * 0.045f, glm::vec3(0.095f * w_scale, 0.055f, 0.105f * w_scale), frame, accent);
    }

    // Back item attachment
    switch (design.back_item) {
    case CharacterBackItem::Backpack:
        append_block(dst, torso_mid - forward * (td + 0.085f) + up_axis * 0.02f,
                     glm::vec3(tw * 0.78f, 0.19f, 0.075f), frame, accent * 0.92f);
        append_block(dst, torso_mid - forward * (td + 0.165f) - up_axis * 0.04f,
                     glm::vec3(tw * 0.56f, 0.095f, 0.032f), frame, hair);
        break;
    case CharacterBackItem::Cape:
        append_block(dst, torso_mid - forward * (td + 0.05f) - up_axis * 0.14f,
                     glm::vec3(tw * 1.02f, 0.36f, 0.028f), frame, accent);
        append_block(dst, pelvis - forward * (td + 0.085f) - up_axis * 0.28f,
                     glm::vec3(tw * 0.94f, 0.16f, 0.024f), frame, accent * 0.84f);
        break;
    case CharacterBackItem::Jetpack:
        append_block(dst, torso_mid - forward * (td + 0.075f) - right_axis * (tw * 0.45f),
                     glm::vec3(0.068f, 0.185f, 0.068f), frame, accent);
        append_block(dst, torso_mid - forward * (td + 0.075f) + right_axis * (tw * 0.45f),
                     glm::vec3(0.068f, 0.185f, 0.068f), frame, accent);
        append_block(dst, torso_mid - forward * (td + 0.065f) + up_axis * 0.05f,
                     glm::vec3(tw * 0.72f, 0.065f, 0.045f), frame, torso * 0.8f);
        append_block(dst, pelvis - forward * (td + 0.075f) - right_axis * (tw * 0.45f) + up_axis * 0.03f,
                     glm::vec3(0.045f, 0.055f, 0.045f), frame, eye_dark);
        append_block(dst, pelvis - forward * (td + 0.075f) + right_axis * (tw * 0.45f) + up_axis * 0.03f,
                     glm::vec3(0.045f, 0.055f, 0.045f), frame, eye_dark);
        break;
    case CharacterBackItem::None:
    default:
        break;
    }

    // Arms, bent-elbow joint caps & forearm-aligned hands
    const float aw = 0.072f * w_scale;
    const glm::vec3 sleeve = (design.torso_style == CharacterTorsoStyle::Plain) ? torso : torso * 0.92f;
    const glm::mat3 fore_l_frame = block_frame(elbow_l, hand_l);
    const glm::mat3 fore_r_frame = block_frame(elbow_r, hand_r);

    append_block(dst, shoulder_l, glm::vec3(aw * 1.02f), frame, sleeve);
    append_limb(shoulder_l, elbow_l, aw, aw, sleeve);
    append_block(dst, elbow_l, glm::vec3(aw * 0.96f), fore_l_frame, sleeve * 0.95f);
    append_limb(elbow_l, hand_l, aw * 0.90f, aw * 0.90f, accent);
    append_block(dst, hand_l, glm::vec3(aw * 0.94f, aw * 0.98f, aw * 0.94f), fore_l_frame, skin);

    append_block(dst, shoulder_r, glm::vec3(aw * 1.02f), frame, sleeve);
    append_limb(shoulder_r, elbow_r, aw, aw, sleeve);
    append_block(dst, elbow_r, glm::vec3(aw * 0.96f), fore_r_frame, sleeve * 0.95f);
    append_limb(elbow_r, hand_r, aw * 0.90f, aw * 0.90f, accent);
    append_block(dst, hand_r, glm::vec3(aw * 0.94f, aw * 0.98f, aw * 0.94f), fore_r_frame, skin);

    // Legs, knee joint caps & boots
    const float lw = 0.088f * w_scale;
    const glm::mat3 shin_l_frame = block_frame(knee_l, foot_l);
    const glm::mat3 shin_r_frame = block_frame(knee_r, foot_r);

    append_limb(hip_l, knee_l, lw, lw, pants);
    append_block(dst, knee_l, glm::vec3(lw * 0.96f), shin_l_frame, pants * 0.96f);
    append_limb(knee_l, foot_l, lw * 0.92f, lw * 0.92f, pants * 0.94f);
    append_block(dst, foot_l + forward * 0.045f - up_axis * 0.020f,
                 glm::vec3(lw * 1.05f, 0.078f, lw * 1.45f), frame, boots);

    append_limb(hip_r, knee_r, lw, lw, pants);
    append_block(dst, knee_r, glm::vec3(lw * 0.96f), shin_r_frame, pants * 0.96f);
    append_limb(knee_r, foot_r, lw * 0.92f, lw * 0.92f, pants * 0.94f);
    append_block(dst, foot_r + forward * 0.045f - up_axis * 0.020f,
                 glm::vec3(lw * 1.05f, 0.078f, lw * 1.45f), frame, boots);
}

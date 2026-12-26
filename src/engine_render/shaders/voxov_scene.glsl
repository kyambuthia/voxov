@module voxov_scene
@ctype mat4 glm::mat4
@ctype vec3 glm::vec3

@vs vs
layout(binding=0) uniform vs_params {
    mat4 mvp;
    mat4 model;
    vec4 vegetation_params; // x=time, y=vegetation enable
};

in vec3 position;
in vec3 color0;
in vec3 normal;
in vec3 texcoord0;

out vec3 v_color;
out vec3 v_normal;
out vec3 v_world_pos;
out vec3 v_texcoord;

void main() {
    vec3 animated_position = position;
    if (vegetation_params.y > 0.5) {
        vec3 up = normalize(normal);
        vec3 wind_reference = normalize(vec3(0.73, 0.19, 0.61));
        vec3 wind_direction = wind_reference - up * dot(wind_reference, up);
        if (dot(wind_direction, wind_direction) < 0.001) {
            wind_direction = normalize(cross(up, vec3(1.0, 0.0, 0.0)));
        } else {
            wind_direction = normalize(wind_direction);
        }
        // UV.y runs from the planted base to the blade tip. Weighting wind by
        // the horizontal coordinate shears one side of the billboard and
        // makes the plant look disconnected from its voxel block.
        float weight = clamp(1.0 - texcoord0.y, 0.0, 1.0);
        float phase = dot(position, vec3(0.17, 0.11, 0.13)) +
                      texcoord0.y * 6.2831853;
        float gust = sin(vegetation_params.x * 2.2 + phase) * 0.5 +
                     sin(vegetation_params.x * 0.83 + phase * 0.47) * 0.25;
            animated_position += wind_direction * gust * 0.06 * weight * weight;
    }

    vec4 world_pos = model * vec4(animated_position, 1.0);
    mat4 normal_model = model;
    normal_model[3] = vec4(0.0, 0.0, 0.0, 1.0);

    v_color = color0;
    v_normal = mat3(normal_model) * normal;
    v_world_pos = world_pos.xyz;
    v_texcoord = texcoord0;
    gl_Position = mvp * vec4(animated_position, 1.0);
}
@end

@fs fs
layout(binding=1) uniform fs_params {
    vec3 light_direction;
    vec3 light_ambient;
    vec3 light_diffuse;
    vec3 light_specular;
    vec3 material_ambient;
    vec3 material_diffuse;
    vec3 material_specular;
    float material_shininess;
    vec3 camera_pos;
    vec4 render_flags;
};

// ── Atmosphere parameters (binding 2, std140) ────────────────────────
// Rayleigh + Mie scattering for aerial perspective.
// CPU pre-computes sky color; fragment shader attenuates terrain.
layout(binding=2) uniform atm_params {
    vec4 planet_center_radius;      // xyz=planet center, w=radius
    vec4 atm_params_1;              // x=atm_h, y=H_R, z=H_M, w=g
    vec4 rayleigh_scatter_unused;   // xyz=β_R
    vec4 mie_scatter_pad;           // x=β_M
    vec4 sun_dir_intensity;         // xyz=sun_dir, w=intensity
};

layout(binding=0) uniform texture2DArray voxel_texture;
layout(binding=0) uniform sampler voxel_sampler;
layout(binding=1) uniform texture2DArray vegetation_texture;
layout(binding=1) uniform sampler vegetation_sampler;

in vec3 v_color;
in vec3 v_normal;
in vec3 v_world_pos;
in vec3 v_texcoord;
out vec4 frag_color;

vec3 apply_view_treatment(vec3 color) {
    if (render_flags.x > 0.5) {
        const float luma = dot(color, vec3(0.2126, 0.7152, 0.0722));
        return mix(color, vec3(luma), 0.98);
    }
    return color;
}

float impostor_frame_layer(float base_layer) {
    // The plant normal is a billboard-card normal. Together with the radial
    // surface up-vector it forms a stable local frame, so the selected yaw
    // does not change when the planet is viewed from a different cube face.
    vec3 plant_up = normalize(v_world_pos - planet_center_radius.xyz);
    vec3 card_normal = v_normal - plant_up * dot(v_normal, plant_up);
    if (dot(card_normal, card_normal) < 0.001) return base_layer;
    card_normal = normalize(card_normal);
    vec3 card_right = normalize(cross(plant_up, card_normal));
    vec3 view_direction = normalize(camera_pos - v_world_pos);
    vec3 horizontal_view = view_direction -
                           plant_up * dot(view_direction, plant_up);
    if (dot(horizontal_view, horizontal_view) < 0.001) {
        horizontal_view = card_normal;
    } else {
        horizontal_view = normalize(horizontal_view);
    }
    const float kTau = 6.2831853;
    float yaw = atan(dot(horizontal_view, card_right),
                     dot(horizontal_view, card_normal));
    float frame = mod(floor((yaw + 3.14159265) * (8.0 / kTau)), 8.0);
    return base_layer + frame;
}

// ── Atmospheric transmittance ────────────────────────────────────────
// Ray march through atmosphere shell, exponential density falloff.
// Returns transmittance (1=clear, 0=fully attenuated).
vec3 atmosphere_transmittance(vec3 start, vec3 end) {
    vec3 dir = end - start;
    float dist = length(dir);
    if (dist < 4.0) return vec3(1.0);

    float R = planet_center_radius.w;
    if (R <= 0.0) {
        return vec3(exp(-max(0.0, dist - 24.0) * 0.0028));
    }
    vec3 center = planet_center_radius.xyz;
    float Hr = atm_params_1.y;
    float Hm = atm_params_1.z;
    vec3 betaR = rayleigh_scatter_unused.xyz;
    float betaM = mie_scatter_pad.x;

    // Integrate only the segment inside the finite atmosphere. Endpoint
    // averaging fogged empty space on long planet-to-planet sight lines.
    vec3 direction = dir / dist;
    vec3 origin = start - center;
    float b = dot(origin, direction);
    float outer_radius = R + atm_params_1.x;
    float discriminant = b * b - dot(origin, origin) + outer_radius * outer_radius;
    if (discriminant <= 0.0) return vec3(1.0);
    float root = sqrt(discriminant);
    float entry = max(0.0, -b - root);
    float exit_atm = min(dist, -b + root);
    if (exit_atm <= entry) return vec3(1.0);
    float step_length = (exit_atm - entry) * 0.5;
    vec3 optical_depth = vec3(0.0);
    float inv_Hr = 1.0 / max(Hr, 0.001);
    float inv_Hm = 1.0 / max(Hm, 0.001);
    for (int i = 0; i < 2; ++i) {
        float altitude = max(0.0, length(origin + direction *
            (entry + (float(i) + 0.5) * step_length)) - R);
        optical_depth += (betaR * exp(-altitude * inv_Hr) +
            vec3(betaM * 1.1 * exp(-altitude * inv_Hm))) * step_length;
    }
    return exp(-optical_depth);
}

void main() {
    // Debug text carries coverage in texcoord.x and uses a negative texture
    // layer sentinel. Render it as alpha-blended coverage so TTF antialiasing
    // survives rasterization instead of becoming opaque block pixels.
    if (v_texcoord.z < -1.5) {
        frag_color = vec4(v_color, clamp(v_texcoord.x, 0.0, 1.0));
        return;
    }

    // Aerial perspective: attenuate terrain by atmosphere along view ray.
    vec3 atm_trans = atmosphere_transmittance(camera_pos, v_world_pos);
    // Preserve nearby voxel readability at dense, low-altitude sight lines.
    atm_trans = max(atm_trans, vec3(0.35));

    float normal_len2 = dot(v_normal, v_normal);
    if (normal_len2 < 0.001) {
        frag_color = vec4(apply_view_treatment(v_color * atm_trans), 1.0);
        return;
    }

    vec3 base_color = v_color;
    float output_alpha = 1.0;
    if (render_flags.y > 0.5) {
        float vegetation_layer = v_texcoord.z;
        if (vegetation_layer >= 6.0) {
            vegetation_layer = impostor_frame_layer(vegetation_layer);
        }
        vec4 plant_tex = texture(
            sampler2DArray(vegetation_texture, vegetation_sampler),
            vec3(fract(v_texcoord.xy), vegetation_layer));
        float alpha_cutoff = (v_texcoord.z < 6.0) ? 0.50 : 0.35;
        if (plant_tex.a < alpha_cutoff) discard;
        // Fast mobile-friendly approximation of pow(x, 0.78) without transcendental cost.
        base_color = mix(sqrt(max(plant_tex.rgb, vec3(0.0))), plant_tex.rgb, 0.56) * v_color;
        output_alpha = (v_texcoord.z < 6.0) ? 1.0 : plant_tex.a;
        if (v_texcoord.z < 2.0 ||
            (v_texcoord.z >= 6.0 && v_texcoord.z < 14.0)) {
            // Keep generated foliage in the same muted olive family as the
            // voxel grass block instead of letting bright tips dominate it.
            base_color = mix(base_color, vec3(0.34, 0.46, 0.12), 0.22);
        }
    } else if (v_texcoord.z > -1.0 && v_texcoord.z < -0.25) {
        float ripple = sin(v_world_pos.x * 2.5 + render_flags.w * 2.4) *
                       cos(v_world_pos.z * 2.5 - render_flags.w * 1.9);
        base_color = v_color * (0.92 + 0.08 * ripple);
    } else if (v_texcoord.z >= 0.0) {
        vec2 tiled_uv = fract(v_texcoord.xy);
        vec3 texel;
        // Layer 3 is the composite grass side: single texture fetch (half bandwidth on mobile).
        if (v_texcoord.z >= 2.5 && v_texcoord.z < 3.5) {
            float layer = (tiled_uv.y >= 0.78) ? 0.0 : 1.0;
            texel = texture(
                sampler2DArray(voxel_texture, voxel_sampler),
                vec3(tiled_uv, layer)).rgb;
        } else {
            texel = texture(
                sampler2DArray(voxel_texture, voxel_sampler),
                vec3(tiled_uv, v_texcoord.z)).rgb;
        }
        base_color = mix(sqrt(max(texel, vec3(0.0))), texel, 0.56) *
                     mix(vec3(1.0), v_color, 0.18);
    }

    vec3 n = normalize(v_normal);
    vec3 sun_dir = normalize(sun_dir_intensity.xyz);
    vec3 l = normalize(light_direction);
    vec3 v = normalize(camera_pos - v_world_pos);
    vec3 h = normalize(sun_dir + v);

    float ndl = render_flags.y > 0.5
        ? clamp(abs(dot(n, l)) * 0.35 + abs(dot(n, sun_dir)) * 0.90,
                0.0, 1.25)
        : clamp(max(dot(n, l), 0.0) * 0.35 +
                max(dot(n, sun_dir), 0.0) * 0.90, 0.0, 1.25);
    float ndh = max(dot(n, h), 0.0);
    float spec_norm = (material_shininess + 8.0) * 0.0397887358;
    float spec_factor = spec_norm * pow(ndh, material_shininess) * ndl;

    vec3 ambient = light_ambient * material_ambient;
    vec3 diffuse = light_diffuse * material_diffuse * ndl;
    vec3 specular = light_specular * material_specular * spec_factor;
    float sun_boost = max(sun_dir_intensity.w / 20.0, 0.0);
    float translucency = (render_flags.y > 0.5)
        ? pow(max(dot(v, -sun_dir), 0.0), 3.0) * 0.28
        : 0.0;
    vec3 lit = (ambient + diffuse + specular + light_diffuse * translucency) * sun_boost;

    vec3 raw_lit = base_color * lit;
    vec3 terrain_lit = (raw_lit / (vec3(1.0) + raw_lit * 0.22)) * atm_trans;
    float fog_amount = clamp(
        (1.0 - dot(atm_trans, vec3(0.333333))) * 0.55, 0.0, 0.72);
    vec3 aerial_color = vec3(0.42, 0.61, 0.88);
    frag_color = vec4(apply_view_treatment(
        mix(terrain_lit, aerial_color, fog_amount)), output_alpha);
}
@end

@program voxov_scene vs fs

// A background triangle needs no vertex buffer and never writes terrain depth.
@vs sky_vs
layout(binding=0) uniform sky_vs_params {
    mat4 inverse_view_projection;
};
out vec3 sky_ray;
void main() {
    vec2 corner = vec2((gl_VertexIndex & 1) != 0 ? 3.0 : -1.0,
                       (gl_VertexIndex & 2) != 0 ? 3.0 : -1.0);
    // An interior clip depth avoids w=0 when a very distant far plane rounds
    // to infinity in the float projection (the sky-navigation view).
    vec4 ray = inverse_view_projection * vec4(corner, 0.0, 1.0);
    sky_ray = ray.xyz / ray.w;
    gl_Position = vec4(corner, 1.0, 1.0);
}
@end

@fs sky_fs
layout(binding=1) uniform sky_fs_params {
    vec4 sky_camera_radius; // xyz=planet-relative camera, w=radius
    vec4 sky_sun_height;    // xyz=sun direction, w=atmosphere height
    vec4 sky_style;         // x=grayscale, y=time
};
in vec3 sky_ray;
out vec4 frag_color;

float sky_hash(vec3 p) {
    p = fract(p * 0.1031);
    p += dot(p, p.yzx + 33.33);
    return fract((p.x + p.y) * p.z);
}

float sky_noise3(vec3 p) {
    vec3 i = floor(p);
    vec3 f = fract(p);
    f = f * f * (3.0 - 2.0 * f);
    float n000 = sky_hash(i + vec3(0, 0, 0));
    float n100 = sky_hash(i + vec3(1, 0, 0));
    float n010 = sky_hash(i + vec3(0, 1, 0));
    float n110 = sky_hash(i + vec3(1, 1, 0));
    float n001 = sky_hash(i + vec3(0, 0, 1));
    float n101 = sky_hash(i + vec3(1, 0, 1));
    float n011 = sky_hash(i + vec3(0, 1, 1));
    float n111 = sky_hash(i + vec3(1, 1, 1));
    float nx00 = mix(n000, n100, f.x);
    float nx10 = mix(n010, n110, f.x);
    float nx01 = mix(n001, n101, f.x);
    float nx11 = mix(n011, n111, f.x);
    float nxy0 = mix(nx00, nx10, f.y);
    float nxy1 = mix(nx01, nx11, f.y);
    return mix(nxy0, nxy1, f.z);
}

// Solid 2D cloud block occupancy: keeps the same clustered blocky footprint
// without thin stacked horizontal sheets or expensive 3D raymarching.
float cloud_block(vec2 cell_xz) {
    vec2 macro = floor(cell_xz / 3.0);
    float cluster = step(0.62, sky_hash(vec3(macro.x, 0.0, macro.y)));
    if (cluster < 0.5) return 0.0;
    return step(0.28, sky_hash(vec3(cell_xz.x, 1.0, cell_xz.y)));
}

vec2 sky_sphere(vec3 origin, vec3 direction, float radius) {
    float b = dot(origin, direction);
    float d = b * b - dot(origin, origin) + radius * radius;
    if (d < 0.0) return vec2(-1.0);
    float root = sqrt(d);
    return vec2(-b - root, -b + root);
}

void main() {
    vec3 ray = normalize(sky_ray);
    // Angular cells are anchored in world space, so blocks and stars remain
    // still when the camera moves or rolls around a cube-sphere face.
    vec3 cell = floor(ray * 256.0 + 0.5);
    vec3 block_ray = normalize(cell);
    vec3 origin = sky_camera_radius.xyz;
    float radius = sky_camera_radius.w;
    float height = max(sky_sun_height.w, 0.001);
    vec3 sun = normalize(sky_sun_height.xyz);
    if (radius <= 0.0) {
        float up_t = clamp(block_ray.y, 0.0, 1.0);
        vec3 sky_col = mix(vec3(0.54, 0.72, 0.92), vec3(0.16, 0.42, 0.80), pow(up_t, 0.65));
        vec3 sun_right = normalize(cross(sun, abs(sun.y) < 0.95 ? vec3(0, 1, 0) : vec3(0, 0, 1)));
        vec3 sun_up = cross(sun_right, sun);
        float sun_sq = step(max(abs(dot(ray, sun_right)), abs(dot(ray, sun_up))), 0.022) * step(0.0, dot(ray, sun));
        sky_col += vec3(1.8, 1.4, 0.8) * sun_sq;
        // Solid single-slab blocky 3D clouds (Minecraft-style thick blocks via
        // fast 2D DDA — zero flat stacked sheets, ~6x faster on mobile GPUs).
        const float kCloudBot = 56.0;
        const float kCloudTop = 74.0;
        const float kCellSize = 26.0;
        vec2 drift = vec2(sky_style.y * 2.0, sky_style.y * 0.9);
        float denom = (abs(ray.y) > 0.001) ? ray.y : (ray.y >= 0.0 ? 0.001 : -0.001);
        float t_bot = (kCloudBot - origin.y) / denom;
        float t_top = (kCloudTop - origin.y) / denom;
        float t_enter = max(0.0, min(t_bot, t_top));
        float t_exit = min(900.0, max(t_bot, t_top));
        bool in_slab = (origin.y >= kCloudBot && origin.y <= kCloudTop);
        if ((in_slab || (t_exit > t_enter && t_enter < 900.0)) && ray.y > 0.01) {
            float t_cur = in_slab ? 0.0 : t_enter;
            vec2 p2 = (origin.xz + ray.xz * t_cur + drift) / kCellSize;
            vec2 c = floor(p2);
            vec2 step_dir = vec2(ray.x >= 0.0 ? 1.0 : -1.0, ray.z >= 0.0 ? 1.0 : -1.0);
            vec2 t_delta = vec2(
                abs(ray.x) > 1e-4 ? kCellSize / abs(ray.x) : 1e6,
                abs(ray.z) > 1e-4 ? kCellSize / abs(ray.z) : 1e6);
            vec2 t_max = vec2(
                abs(ray.x) > 1e-4
                    ? ((ray.x >= 0.0 ? (c.x + 1.0 - p2.x) : (p2.x - c.x)) * t_delta.x)
                    : 1e6,
                abs(ray.z) > 1e-4
                    ? ((ray.z >= 0.0 ? (c.y + 1.0 - p2.y) : (p2.y - c.y)) * t_delta.y)
                    : 1e6);
            vec3 hit_nrm = (origin.y < kCloudBot) ? vec3(0.0, -1.0, 0.0) : vec3(0.0, 1.0, 0.0);
            bool hit = false;
            float hit_t = t_cur;
            for (int i = 0; i < 6; ++i) {
                if (cloud_block(c) > 0.5) {
                    hit = true;
                    hit_t = t_cur;
                    break;
                }
                if (t_max.x < t_max.y) {
                    t_cur = (in_slab ? 0.0 : t_enter) + t_max.x;
                    if (t_cur > t_exit) break;
                    c.x += step_dir.x;
                    t_max.x += t_delta.x;
                    hit_nrm = vec3(-step_dir.x, 0.0, 0.0);
                } else {
                    t_cur = (in_slab ? 0.0 : t_enter) + t_max.y;
                    if (t_cur > t_exit) break;
                    c.y += step_dir.y;
                    t_max.y += t_delta.y;
                    hit_nrm = vec3(0.0, 0.0, -step_dir.y);
                }
            }
            if (hit) {
                // Clean 3-tone solid cloud block shading (bright top, crisp sides, soft bottom).
                vec3 cloud_col;
                if (hit_nrm.y > 0.5) {
                    cloud_col = vec3(1.00, 1.00, 1.00);
                } else if (hit_nrm.y < -0.5) {
                    cloud_col = vec3(0.76, 0.82, 0.91);
                } else {
                    float sun_face = max(dot(hit_nrm, sun), 0.0);
                    cloud_col = mix(vec3(0.82, 0.87, 0.94), vec3(0.99, 0.99, 1.00), sun_face);
                }
                float dist_fade = 1.0 - smoothstep(260.0, 880.0, hit_t);
                float horizon_fade = smoothstep(0.015, 0.14, ray.y);
                sky_col = mix(sky_col, cloud_col, dist_fade * horizon_fade * 0.94);
            }
        }
        if (sky_style.x > 0.5) sky_col = vec3(dot(sky_col, vec3(0.2126, 0.7152, 0.0722)));
        frag_color = vec4(sky_col, 1.0);
        return;
    }
    vec2 shell = sky_sphere(origin, block_ray, radius + height);
    vec2 ground = sky_sphere(origin, block_ray, radius);
    float entry = max(0.0, shell.x);
    float exit_atm = shell.y;
    if (ground.x > 0.0) exit_atm = min(exit_atm, ground.x);

    vec3 scatter = vec3(0.0);
    float optical_depth = 0.0;
    float step_length = max(0.0, exit_atm - entry) * 0.25;
    float mu = dot(block_ray, sun);
    float phase = 0.75 * (1.0 + mu * mu);
    vec3 rayleigh = vec3(0.28, 0.65, 1.65) * phase;
    vec3 haze = vec3(0.85, 0.68, 0.48) * pow(max(mu, 0.0), 16.0);
    vec3 scatter_coeff = rayleigh + haze;
    float inv_scale_h = 1.0 / (height * 0.25);
    float inv_h = 1.0 / height;
    for (int i = 0; i < 4; ++i) {
        vec3 point = origin + block_ray *
            (entry + (float(i) + 0.5) * step_length);
        float altitude = max(0.0, length(point) - radius);
        float depth = exp(-altitude * inv_scale_h) * step_length * inv_h;
        optical_depth += depth;
        vec2 shadow = sky_sphere(point, sun, radius);
        float lit = shadow.x > 0.001 ? 0.0 : 1.0;
        scatter += scatter_coeff * (lit * depth * exp(-optical_depth));
    }

    vec3 color = vec3(0.002, 0.003, 0.009);
    float star_seed = sky_hash(cell);
    float star = step(0.9985, star_seed);
    float twinkle = 0.78 + 0.22 * sin(sky_style.y * 2.4 + star_seed * 628.3);
    vec3 star_tint = mix(vec3(1.0, 0.84, 0.68), vec3(0.72, 0.85, 1.0),
                         sky_hash(cell + vec3(17.0, 31.0, 7.0)));
    color += star_tint * star * twinkle;
    // The sun is a square in its tangent plane, matching the voxel sky.
    vec3 sun_right = normalize(cross(sun,
        abs(sun.y) < 0.95 ? vec3(0, 1, 0) : vec3(0, 0, 1)));
    vec3 sun_up = cross(sun_right, sun);
    float sun_square = step(max(abs(dot(ray, sun_right)),
                               abs(dot(ray, sun_up))), 0.014) * step(0.0, mu);
    color += vec3(10.0, 7.0, 3.5) * sun_square;
    color = color * exp(-optical_depth * 5.0) + scatter * 4.0;

    // One world-anchored cloud shell, broken into cubical clusters. Sample
    // the first forward intersection so clouds also read from orbit.
    vec2 clouds = sky_sphere(origin, block_ray, radius + height * 0.55);
    float cloud_t = clouds.x > 0.0 ? clouds.x : clouds.y;
    if (cloud_t > 0.0 && (ground.x < 0.0 || cloud_t < ground.x)) {
        vec3 cloud_point = origin + block_ray * cloud_t;
        vec3 cloud_cell = floor((cloud_point +
            vec3(sky_style.y * 0.12, 0.0, sky_style.y * 0.06)) /
            max(height * 0.12, 0.5));
        float cluster = sky_hash(floor(cloud_cell / 3.0));
        float cloud = step(0.60, cluster) * step(0.22, sky_hash(cloud_cell));
        float day = smoothstep(-0.15, 0.2, dot(normalize(cloud_point), sun));
        vec3 cloud_color = mix(vec3(0.018, 0.025, 0.045),
                              vec3(1.8, 1.7, 1.5), day);
        color = mix(color, cloud_color, cloud * exp(-optical_depth * 0.4) * 0.85);
    }
    color = color / (vec3(1.0) + color);
    if (sky_style.x > 0.5) color = vec3(dot(color, vec3(0.2126, 0.7152, 0.0722)));
    frag_color = vec4(color, 1.0);
}
@end
@program blocky_sky sky_vs sky_fs


// GPU-instanced title card & loading indicator (monochrome black/white):
//   - [0 .. ring_count-1]: compact square line of tumbling 3D cubes
//   - [ring_count .. ring_count+141]: static 2-layer extruded 3D voxel "VOXOV"
//   - [ring_count+142 .. ring_count+261]: 15x8 receding 3D space floor nodes
//   - [ring_count+262 .. ring_count+301]: 40 distant 3D starfield voxel cubes
// Rendered in a depth-cleared pass for exact hardware 3D occlusion.
@vs loading_vs
layout(binding=0) uniform loading_vs_params {
    vec4 loading_params0; // x=aspect_ratio, y=time_sec, z=alpha, w=ring_count
    vec4 loading_params1; // x=half_extent_y, y=cube_half_size_y, z=speed, w=ring_alpha
};

out vec2 v_uv;
out vec3 v_normal;
out vec4 v_color;

vec2 square_perimeter(float u, float half_extent) {
    float t = fract(u) * 4.0;
    if (t < 1.0) {
        return vec2(mix(-half_extent, half_extent, t), half_extent);
    } else if (t < 2.0) {
        return vec2(half_extent, mix(half_extent, -half_extent, t - 1.0));
    } else if (t < 3.0) {
        return vec2(mix(half_extent, -half_extent, t - 2.0), -half_extent);
    }
    return vec2(-half_extent, mix(-half_extent, half_extent, t - 3.0));
}

float star_hash(float n) {
    return fract(sin(n * 127.1 + 311.7) * 43758.5453123);
}

mat3 rot_x(float a) {
    float c = cos(a), s = sin(a);
    return mat3(
        1.0, 0.0, 0.0,
        0.0, c,   s,
        0.0, -s,  c
    );
}

mat3 rot_y(float a) {
    float c = cos(a), s = sin(a);
    return mat3(
        c,  0.0, -s,
        0.0, 1.0, 0.0,
        s,  0.0, c
    );
}

void main() {
    float aspect = max(loading_params0.x, 0.01);
    float time_sec = loading_params0.y;
    float global_alpha = clamp(loading_params0.z, 0.0, 1.0);
    int ring_count = max(int(loading_params0.w + 0.5), 0);

    float half_extent = loading_params1.x;
    float base_half = loading_params1.y;
    float speed = loading_params1.z;
    float ring_alpha = clamp(loading_params1.w, 0.0, 1.0);

    int inst_id = int(gl_InstanceIndex);
    int vid = int(gl_VertexIndex);
    int face = vid / 6;
    int corner_id = vid - face * 6;

    vec2 q_uv[6] = vec2[6](
        vec2(0.0, 0.0), vec2(1.0, 0.0), vec2(1.0, 1.0),
        vec2(0.0, 0.0), vec2(1.0, 1.0), vec2(0.0, 1.0)
    );
    v_uv = q_uv[corner_id];

    // Unit cube faces with verified outward CCW winding (Z toward viewer).
    vec3 local_pos = vec3(0.0);
    vec3 local_nrm = vec3(0.0, 0.0, 1.0);
    float s = 1.0;
    if (face == 0) { // +Z front
        vec3 v[6] = vec3[6](vec3(-s,-s,s), vec3(s,-s,s), vec3(s,s,s),
                            vec3(-s,-s,s), vec3(s,s,s), vec3(-s,s,s));
        local_pos = v[corner_id];
        local_nrm = vec3(0.0, 0.0, 1.0);
    } else if (face == 1) { // -Z back
        vec3 v[6] = vec3[6](vec3(s,-s,-s), vec3(-s,-s,-s), vec3(-s,s,-s),
                            vec3(s,-s,-s), vec3(-s,s,-s), vec3(s,s,-s));
        local_pos = v[corner_id];
        local_nrm = vec3(0.0, 0.0, -1.0);
    } else if (face == 2) { // +X right
        vec3 v[6] = vec3[6](vec3(s,-s,s), vec3(s,-s,-s), vec3(s,s,-s),
                            vec3(s,-s,s), vec3(s,s,-s), vec3(s,s,s));
        local_pos = v[corner_id];
        local_nrm = vec3(1.0, 0.0, 0.0);
    } else if (face == 3) { // -X left
        vec3 v[6] = vec3[6](vec3(-s,-s,-s), vec3(-s,-s,s), vec3(-s,s,s),
                            vec3(-s,-s,-s), vec3(-s,s,s), vec3(-s,s,-s));
        local_pos = v[corner_id];
        local_nrm = vec3(-1.0, 0.0, 0.0);
    } else if (face == 4) { // +Y top
        vec3 v[6] = vec3[6](vec3(-s,s,s), vec3(s,s,s), vec3(s,s,-s),
                            vec3(-s,s,s), vec3(s,s,-s), vec3(-s,s,-s));
        local_pos = v[corner_id];
        local_nrm = vec3(0.0, 1.0, 0.0);
    } else { // -Y bottom
        vec3 v[6] = vec3[6](vec3(-s,-s,-s), vec3(s,-s,-s), vec3(s,-s,s),
                            vec3(-s,-s,-s), vec3(s,-s,s), vec3(-s,-s,s));
        local_pos = v[corner_id];
        local_nrm = vec3(0.0, -1.0, 0.0);
    }

    vec3 world_p = vec3(0.0);
    const int word_start = ring_count;
    const int floor_start = ring_count + 142;
    const int star_start = floor_start + 120;

    if (inst_id < word_start) {
        // Compact square line of tumbling monochrome 3D cubes beneath the logo.
        if (ring_alpha <= 0.001) {
            gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
            v_normal = vec3(0.0, 0.0, 1.0);
            v_color = vec4(0.0);
            return;
        }
        float idx = float(inst_id);
        float count = max(float(ring_count), 1.0);
        float base_u = idx / count;
        float u = fract(base_u + time_sec * speed);
        vec2 center = square_perimeter(u, half_extent) + vec2(0.0, -0.34);

        float wave_u = fract(u - time_sec * (speed * 2.2));
        float head = pow(1.0 - wave_u, 2.2);
        float pulse = 0.80 + 0.20 * sin(time_sec * 3.8 + idx * 0.45);
        float corner_dist = min(min(abs(fract(u * 4.0)), abs(1.0 - fract(u * 4.0))), 1.0);
        float corner_boost = 1.0 - smoothstep(0.0, 0.14, corner_dist);

        float scale = mix(0.68, 1.38, head) * mix(0.95, 1.12, corner_boost);
        float ax = 0.58 + sin(time_sec * 2.0 + idx * 0.55) * 0.48 + time_sec * 1.35;
        float ay = 0.65 + time_sec * 2.2 + idx * 0.42;
        mat3 R = rot_y(ay) * rot_x(ax);

        world_p = vec3(center, 0.25) + (R * local_pos) * (base_half * scale);
        v_normal = normalize(R * local_nrm);

        vec3 tail_col = vec3(0.32, 0.32, 0.35);
        vec3 mid_col  = vec3(0.68, 0.68, 0.72);
        vec3 head_col = vec3(1.00, 1.00, 1.00);
        vec3 col = mix(tail_col, mid_col, smoothstep(0.0, 0.62, head));
        col = mix(col, head_col, smoothstep(0.55, 1.0, head) * 0.9 + corner_boost * 0.18);
        float alpha = mix(0.42, 1.0, head) * pulse * ring_alpha * global_alpha;
        v_color = vec4(col, alpha);
    } else if (inst_id < floor_start) {
        // Stationary monumental 2-layer extruded 3D voxel "VOXOV" (no swinging).
        vec2 word_cells[71] = vec2[71](
        vec2(-14.0,3.0), vec2(-10.0,3.0), vec2(-14.0,2.0), vec2(-10.0,2.0), vec2(-14.0,1.0), vec2(-10.0,1.0),
        vec2(-14.0,0.0), vec2(-10.0,0.0), vec2(-14.0,-1.0), vec2(-10.0,-1.0), vec2(-13.0,-2.0), vec2(-11.0,-2.0),
        vec2(-12.0,-3.0), vec2(-7.0,3.0), vec2(-6.0,3.0), vec2(-5.0,3.0), vec2(-8.0,2.0), vec2(-4.0,2.0),
        vec2(-8.0,1.0), vec2(-4.0,1.0), vec2(-8.0,0.0), vec2(-4.0,0.0), vec2(-8.0,-1.0), vec2(-4.0,-1.0),
        vec2(-8.0,-2.0), vec2(-4.0,-2.0), vec2(-7.0,-3.0), vec2(-6.0,-3.0), vec2(-5.0,-3.0), vec2(-2.0,3.0),
        vec2(2.0,3.0), vec2(-2.0,2.0), vec2(2.0,2.0), vec2(-1.0,1.0), vec2(1.0,1.0), vec2(0.0,0.0),
        vec2(-1.0,-1.0), vec2(1.0,-1.0), vec2(-2.0,-2.0), vec2(2.0,-2.0), vec2(-2.0,-3.0), vec2(2.0,-3.0),
        vec2(5.0,3.0), vec2(6.0,3.0), vec2(7.0,3.0), vec2(4.0,2.0), vec2(8.0,2.0), vec2(4.0,1.0),
        vec2(8.0,1.0), vec2(4.0,0.0), vec2(8.0,0.0), vec2(4.0,-1.0), vec2(8.0,-1.0), vec2(4.0,-2.0),
        vec2(8.0,-2.0), vec2(5.0,-3.0), vec2(6.0,-3.0), vec2(7.0,-3.0), vec2(10.0,3.0), vec2(14.0,3.0),
        vec2(10.0,2.0), vec2(14.0,2.0), vec2(10.0,1.0), vec2(14.0,1.0), vec2(10.0,0.0), vec2(14.0,0.0),
        vec2(10.0,-1.0), vec2(14.0,-1.0), vec2(11.0,-2.0), vec2(13.0,-2.0), vec2(12.0,-3.0)
        );
        int local_wi = inst_id - word_start;
        int layer = local_wi / 71;          // 0 = crisp white front, 1 = deep graphite back
        int wi = clamp(local_wi - layer * 71, 0, 70);
        vec2 cell = word_cells[wi];

        float fit = clamp(aspect / 1.55, 0.55, 1.0);
        float step = 0.074 * fit;
        float vox_xy = 0.0325 * fit;
        float vox_z = 0.0400 * fit;

        // Rock-solid architectural 3D tilt (stays completely fixed in place).
        mat3 R_word = rot_x(0.24);

        // Subtle surface sheen sweep only — zero positional wobble.
        float sheen = 0.5 + 0.5 * sin(time_sec * 1.6 - cell.x * 0.26 + cell.y * 0.14);
        float sheen_peak = pow(sheen, 4.0);
        float layer_z = (layer == 0) ? (0.040 * fit) : (-0.040 * fit);

        vec3 cell_pos = vec3(cell.x * step, cell.y * step, layer_z);
        vec3 block_dims = vec3(vox_xy, vox_xy, vox_z);
        world_p = R_word * (cell_pos + local_pos * block_dims) + vec3(0.0, 0.22, 0.0);
        v_normal = normalize(R_word * local_nrm);

        float row_t = clamp((cell.y + 3.0) / 6.0, 0.0, 1.0);
        if (layer == 0) {
            vec3 bot_col = vec3(0.74, 0.75, 0.78);
            vec3 top_col = vec3(0.98, 0.98, 1.00);
            vec3 col = mix(bot_col, top_col, row_t);
            col = mix(col, vec3(1.0), sheen_peak * 0.30);
            v_color = vec4(col, global_alpha);
        } else {
            vec3 back_bot = vec3(0.14, 0.14, 0.16);
            vec3 back_top = vec3(0.26, 0.26, 0.29);
            v_color = vec4(mix(back_bot, back_top, row_t), global_alpha);
        }
    } else if (inst_id < star_start) {
        // 15x8 receding 3D perspective voxel floor underneath the title.
        int fi = inst_id - floor_start;
        int row = fi / 15;
        int col = fi - row * 15;

        float gx = (float(col) - 7.0) * 0.36;
        // Slowly scroll depth rows toward the viewer for subtle 3D space motion.
        float depth_span = 3.2;
        float gz_raw = fract((float(row) / 8.0) - time_sec * 0.045);
        float gz = 0.25 - gz_raw * depth_span;   // +0.25 (near) .. -2.95 (far)
        float floor_y = -0.58;

        float size_xy = 0.014;
        float size_y = 0.0045;
        world_p = vec3(gx, floor_y, gz) + local_pos * vec3(size_xy, size_y, size_xy);
        v_normal = local_nrm;

        float dist_fade = (1.0 - smoothstep(0.05, 0.98, gz_raw));
        float side_fade = 1.0 - smoothstep(1.2, 2.7, abs(gx));
        float alpha = dist_fade * side_fade * 0.58 * global_alpha;
        vec3 node_col = mix(vec3(0.22, 0.22, 0.24), vec3(0.68, 0.68, 0.72), dist_fade);
        v_color = vec4(node_col, alpha);
    } else {
        // 40 distant pinpoint 3D voxel stars drifting softly in deep black space.
        int si = inst_id - star_start;
        float idf = float(si) + 1.0;
        float sx = (star_hash(idf * 1.37) * 2.0 - 1.0) * 2.8 * aspect * 0.6;
        float sy = mix(-0.48, 0.98, star_hash(idf * 2.91));
        float sz_raw = fract(star_hash(idf * 5.13) - time_sec * (0.012 + 0.018 * star_hash(idf * 7.7)));
        float sz = -0.35 - sz_raw * 2.6;

        float st_half = mix(0.004, 0.009, star_hash(idf * 9.3));
        world_p = vec3(sx, sy, sz) + local_pos * st_half;
        v_normal = local_nrm;

        float twinkle = 0.65 + 0.35 * sin(time_sec * (1.2 + star_hash(idf * 3.1) * 2.5) + idf);
        float depth_fade = 1.0 - smoothstep(0.0, 1.0, sz_raw);
        float lum = mix(0.35, 0.92, depth_fade) * twinkle;
        v_color = vec4(vec3(lum), depth_fade * 0.75 * global_alpha);
    }

    // Perspective projection with clean [0, 1] hardware depth range.
    const float cam_z = 2.10;
    float persp = cam_z / max(cam_z - world_p.z, 0.35);
    vec2 screen_p = world_p.xy * persp;
    float depth_z = clamp(0.5 - world_p.z * 0.16, 0.0, 1.0);
    gl_Position = vec4(screen_p.x / aspect, screen_p.y, depth_z, 1.0);
}
@end

@fs loading_fs
in vec2 v_uv;
in vec3 v_normal;
in vec4 v_color;
out vec4 frag_color;

void main() {
    vec3 n = normalize(v_normal);
    vec3 key_dir = normalize(vec3(-0.38, 0.74, 0.56));
    vec3 fill_dir = normalize(vec3(0.55, -0.28, 0.32));
    vec3 rim_dir = normalize(vec3(0.0, 0.82, -0.56));
    float key_ndl = max(dot(n, key_dir), 0.0);
    float fill_ndl = max(dot(n, fill_dir), 0.0);
    float rim_ndl = max(dot(n, rim_dir), 0.0);

    // Sculptural monochrome 3-face value contrast.
    float shade = 0.32 + key_ndl * 0.74 + fill_ndl * 0.22 + rim_ndl * 0.16;

    vec3 half_v = normalize(key_dir + vec3(0.0, 0.0, 1.0));
    float spec = pow(max(dot(n, half_v), 0.0), 22.0) * 0.22;

    // Crisp voxel edge bevel so every individual block reads cleanly up close.
    vec2 edge_d = min(v_uv, 1.0 - v_uv);
    float min_edge = min(edge_d.x, edge_d.y);
    float face_fill = smoothstep(0.045, 0.13, min_edge);
    float bevel = mix(0.72, 1.04, face_fill);

    float top_rim = step(0.88, v_uv.y) * 0.06;

    vec3 col = v_color.rgb * shade * bevel + vec3(spec + top_rim * v_color.a);
    frag_color = vec4(col, v_color.a);
}
@end
@program loading_squares loading_vs loading_fs

#pragma once

#include "platform/platform_services.hpp"

#include <glm/glm.hpp>

#include <array>
#include <cstdint>
#include <string>

enum class CharacterHeadgear : uint8_t {
    None = 0,
    Hair,
    Cap,
    Visor,
    Crown,
    Horns,
    Count
};

enum class CharacterBackItem : uint8_t {
    None = 0,
    Backpack,
    Cape,
    Jetpack,
    Count
};

enum class CharacterTorsoStyle : uint8_t {
    Plain = 0,
    Striped,
    Jacket,
    Armor,
    Count
};

enum class CharacterBuild : uint8_t {
    Standard = 0,
    Chunky,
    Slim,
    Count
};

enum class CharacterPart : uint8_t {
    Skin = 0,
    Hair,
    Torso,
    Accent,
    Pants,
    Boots,
    Count
};

enum class CharacterPreset : uint8_t {
    Classic = 0,
    Explorer,
    Astronaut,
    Knight,
    Stealth,
    Count
};

inline constexpr size_t kCharacterPaletteSize = 16;

struct CharacterDesign {
    static constexpr uint16_t kFormatVersion = 1;

    uint8_t skin_color = 12;
    uint8_t hair_color = 1;
    uint8_t torso_color = 2;
    uint8_t accent_color = 0;
    uint8_t pants_color = 1;
    uint8_t boots_color = 1;

    CharacterHeadgear headgear = CharacterHeadgear::Hair;
    CharacterBackItem back_item = CharacterBackItem::Backpack;
    CharacterTorsoStyle torso_style = CharacterTorsoStyle::Jacket;
    CharacterBuild build = CharacterBuild::Standard;

    uint8_t get_color_index(CharacterPart part) const;
    void set_color_index(CharacterPart part, uint8_t idx);
    glm::vec3 part_color(CharacterPart part) const;
};

const std::array<glm::vec3, kCharacterPaletteSize> &character_palette();
const char *character_part_label(CharacterPart part);
const char *character_headgear_label(CharacterHeadgear gear);
const char *character_back_item_label(CharacterBackItem item);
const char *character_torso_style_label(CharacterTorsoStyle style);
const char *character_build_label(CharacterBuild build);
const char *character_preset_label(CharacterPreset preset);

CharacterDesign character_design_preset(CharacterPreset preset);
CharacterDesign randomize_character_design(uint32_t seed);

bool save_character_design(
    const PlatformServices &platform,
    const CharacterDesign &design,
    std::string &out_error);
bool load_character_design(
    const PlatformServices &platform,
    CharacterDesign &out_design,
    std::string &out_error);

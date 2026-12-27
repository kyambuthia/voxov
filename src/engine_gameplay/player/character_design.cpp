#include "engine_gameplay/player/character_design.hpp"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <vector>

namespace {
constexpr std::array<uint8_t, 8> kMagic{0x56, 0x58, 0x43, 0x48, 0x41, 0x52, 0x30, 0x31};
constexpr const char *kFilename = "voxov_character_design.bin";

const std::array<glm::vec3, kCharacterPaletteSize> kPalette = {{
    glm::vec3(0.95f, 0.95f, 0.96f), // 0  White
    glm::vec3(0.11f, 0.11f, 0.13f), // 1  Obsidian
    glm::vec3(0.32f, 0.35f, 0.40f), // 2  Slate
    glm::vec3(0.84f, 0.22f, 0.24f), // 3  Crimson
    glm::vec3(0.95f, 0.46f, 0.30f), // 4  Coral
    glm::vec3(0.95f, 0.68f, 0.18f), // 5  Amber
    glm::vec3(0.98f, 0.88f, 0.36f), // 6  Gold
    glm::vec3(0.22f, 0.72f, 0.38f), // 7  Emerald
    glm::vec3(0.18f, 0.76f, 0.72f), // 8  Teal
    glm::vec3(0.28f, 0.68f, 0.96f), // 9  Sky
    glm::vec3(0.22f, 0.38f, 0.86f), // 10 Cobalt
    glm::vec3(0.60f, 0.34f, 0.86f), // 11 Violet
    glm::vec3(0.90f, 0.72f, 0.56f), // 12 Light Tan
    glm::vec3(0.56f, 0.36f, 0.22f), // 13 Brown
    glm::vec3(0.92f, 0.52f, 0.68f), // 14 Rose
    glm::vec3(0.54f, 0.92f, 0.76f), // 15 Mint
}};

uint32_t hash_u32(uint32_t x) {
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}
} // namespace

const std::array<glm::vec3, kCharacterPaletteSize> &character_palette() {
    return kPalette;
}

uint8_t CharacterDesign::get_color_index(CharacterPart part) const {
    switch (part) {
    case CharacterPart::Skin:   return skin_color;
    case CharacterPart::Hair:   return hair_color;
    case CharacterPart::Torso:  return torso_color;
    case CharacterPart::Accent: return accent_color;
    case CharacterPart::Pants:  return pants_color;
    case CharacterPart::Boots:  return boots_color;
    default:                    return 0;
    }
}

void CharacterDesign::set_color_index(CharacterPart part, uint8_t idx) {
    const uint8_t c = static_cast<uint8_t>(idx % kCharacterPaletteSize);
    switch (part) {
    case CharacterPart::Skin:   skin_color = c; break;
    case CharacterPart::Hair:   hair_color = c; break;
    case CharacterPart::Torso:  torso_color = c; break;
    case CharacterPart::Accent: accent_color = c; break;
    case CharacterPart::Pants:  pants_color = c; break;
    case CharacterPart::Boots:  boots_color = c; break;
    default: break;
    }
}

glm::vec3 CharacterDesign::part_color(CharacterPart part) const {
    return kPalette[get_color_index(part) % kCharacterPaletteSize];
}

const char *character_part_label(CharacterPart part) {
    switch (part) {
    case CharacterPart::Skin:   return "SKIN";
    case CharacterPart::Hair:   return "HAIR";
    case CharacterPart::Torso:  return "TORSO";
    case CharacterPart::Accent: return "TRIM";
    case CharacterPart::Pants:  return "PANTS";
    case CharacterPart::Boots:  return "BOOTS";
    default:                    return "";
    }
}

const char *character_headgear_label(CharacterHeadgear gear) {
    switch (gear) {
    case CharacterHeadgear::None:  return "NONE";
    case CharacterHeadgear::Hair:  return "HAIR";
    case CharacterHeadgear::Cap:   return "CAP";
    case CharacterHeadgear::Visor: return "VISOR";
    case CharacterHeadgear::Crown: return "CROWN";
    case CharacterHeadgear::Horns: return "HORNS";
    default:                       return "NONE";
    }
}

const char *character_back_item_label(CharacterBackItem item) {
    switch (item) {
    case CharacterBackItem::None:     return "NONE";
    case CharacterBackItem::Backpack: return "PACK";
    case CharacterBackItem::Cape:     return "CAPE";
    case CharacterBackItem::Jetpack:  return "JETPACK";
    default:                          return "NONE";
    }
}

const char *character_torso_style_label(CharacterTorsoStyle style) {
    switch (style) {
    case CharacterTorsoStyle::Plain:   return "PLAIN";
    case CharacterTorsoStyle::Striped: return "STRIPE";
    case CharacterTorsoStyle::Jacket:  return "JACKET";
    case CharacterTorsoStyle::Armor:   return "ARMOR";
    default:                           return "PLAIN";
    }
}

const char *character_build_label(CharacterBuild build) {
    switch (build) {
    case CharacterBuild::Standard: return "STD";
    case CharacterBuild::Chunky:   return "CHUNKY";
    case CharacterBuild::Slim:     return "SLIM";
    default:                       return "STD";
    }
}

const char *character_preset_label(CharacterPreset preset) {
    switch (preset) {
    case CharacterPreset::Classic:   return "CLASSIC";
    case CharacterPreset::Explorer:  return "EXPLOR";
    case CharacterPreset::Astronaut: return "ASTRO";
    case CharacterPreset::Knight:    return "KNIGHT";
    case CharacterPreset::Stealth:   return "STEALTH";
    default:                         return "";
    }
}

CharacterDesign character_design_preset(CharacterPreset preset) {
    CharacterDesign d{};
    switch (preset) {
    case CharacterPreset::Classic:
        d.skin_color = 12;
        d.hair_color = 13;
        d.torso_color = 8;
        d.accent_color = 0;
        d.pants_color = 10;
        d.boots_color = 1;
        d.headgear = CharacterHeadgear::Hair;
        d.back_item = CharacterBackItem::None;
        d.torso_style = CharacterTorsoStyle::Plain;
        d.build = CharacterBuild::Standard;
        break;
    case CharacterPreset::Explorer:
        d.skin_color = 12;
        d.hair_color = 1;
        d.torso_color = 7;
        d.accent_color = 5;
        d.pants_color = 13;
        d.boots_color = 1;
        d.headgear = CharacterHeadgear::Cap;
        d.back_item = CharacterBackItem::Backpack;
        d.torso_style = CharacterTorsoStyle::Jacket;
        d.build = CharacterBuild::Standard;
        break;
    case CharacterPreset::Astronaut:
        d.skin_color = 0;
        d.hair_color = 0;
        d.torso_color = 0;
        d.accent_color = 4;
        d.pants_color = 2;
        d.boots_color = 1;
        d.headgear = CharacterHeadgear::Visor;
        d.back_item = CharacterBackItem::Jetpack;
        d.torso_style = CharacterTorsoStyle::Armor;
        d.build = CharacterBuild::Chunky;
        break;
    case CharacterPreset::Knight:
        d.skin_color = 12;
        d.hair_color = 2;
        d.torso_color = 2;
        d.accent_color = 6;
        d.pants_color = 1;
        d.boots_color = 1;
        d.headgear = CharacterHeadgear::Crown;
        d.back_item = CharacterBackItem::Cape;
        d.torso_style = CharacterTorsoStyle::Armor;
        d.build = CharacterBuild::Chunky;
        break;
    case CharacterPreset::Stealth:
    default:
        d.skin_color = 2;
        d.hair_color = 1;
        d.torso_color = 1;
        d.accent_color = 0;
        d.pants_color = 1;
        d.boots_color = 1;
        d.headgear = CharacterHeadgear::Visor;
        d.back_item = CharacterBackItem::Cape;
        d.torso_style = CharacterTorsoStyle::Jacket;
        d.build = CharacterBuild::Slim;
        break;
    }
    return d;
}

CharacterDesign randomize_character_design(uint32_t seed) {
    uint32_t h = hash_u32(seed + 1337u);
    auto next = [&]() {
        h = hash_u32(h + 0x9e3779b9u);
        return h;
    };
    CharacterDesign d{};
    d.skin_color = static_cast<uint8_t>(next() % kCharacterPaletteSize);
    d.hair_color = static_cast<uint8_t>(next() % kCharacterPaletteSize);
    d.torso_color = static_cast<uint8_t>(next() % kCharacterPaletteSize);
    d.accent_color = static_cast<uint8_t>(next() % kCharacterPaletteSize);
    d.pants_color = static_cast<uint8_t>(next() % kCharacterPaletteSize);
    d.boots_color = static_cast<uint8_t>(next() % kCharacterPaletteSize);
    d.headgear = static_cast<CharacterHeadgear>(next() % static_cast<uint32_t>(CharacterHeadgear::Count));
    d.back_item = static_cast<CharacterBackItem>(next() % static_cast<uint32_t>(CharacterBackItem::Count));
    d.torso_style = static_cast<CharacterTorsoStyle>(next() % static_cast<uint32_t>(CharacterTorsoStyle::Count));
    d.build = static_cast<CharacterBuild>(next() % static_cast<uint32_t>(CharacterBuild::Count));
    return d;
}

bool save_character_design(
    const PlatformServices &platform,
    const CharacterDesign &design,
    std::string &out_error) {
    std::vector<uint8_t> bytes;
    bytes.reserve(20);
    bytes.insert(bytes.end(), kMagic.begin(), kMagic.end());
    bytes.push_back(static_cast<uint8_t>(CharacterDesign::kFormatVersion & 0xffu));
    bytes.push_back(static_cast<uint8_t>((CharacterDesign::kFormatVersion >> 8) & 0xffu));
    bytes.push_back(design.skin_color);
    bytes.push_back(design.hair_color);
    bytes.push_back(design.torso_color);
    bytes.push_back(design.accent_color);
    bytes.push_back(design.pants_color);
    bytes.push_back(design.boots_color);
    bytes.push_back(static_cast<uint8_t>(design.headgear));
    bytes.push_back(static_cast<uint8_t>(design.back_item));
    bytes.push_back(static_cast<uint8_t>(design.torso_style));
    bytes.push_back(static_cast<uint8_t>(design.build));

    const std::filesystem::path path = (platform.session_state_path().parent_path() / kFilename);
    if (!platform.write_binary_file(path, bytes.data(), bytes.size())) {
        out_error = "failed to write character design";
        return false;
    }
    return true;
}

bool load_character_design(
    const PlatformServices &platform,
    CharacterDesign &out_design,
    std::string &out_error) {
    const std::filesystem::path path = (platform.session_state_path().parent_path() / kFilename);
    std::vector<uint8_t> bytes;
    if (!platform.read_binary_file(path, bytes) || bytes.size() != 20) {
        out_error = "no saved character design";
        return false;
    }
    if (!std::equal(kMagic.begin(), kMagic.end(), bytes.begin())) {
        out_error = "invalid character design magic";
        return false;
    }
    CharacterDesign d{};
    d.skin_color = static_cast<uint8_t>(bytes[10] % kCharacterPaletteSize);
    d.hair_color = static_cast<uint8_t>(bytes[11] % kCharacterPaletteSize);
    d.torso_color = static_cast<uint8_t>(bytes[12] % kCharacterPaletteSize);
    d.accent_color = static_cast<uint8_t>(bytes[13] % kCharacterPaletteSize);
    d.pants_color = static_cast<uint8_t>(bytes[14] % kCharacterPaletteSize);
    d.boots_color = static_cast<uint8_t>(bytes[15] % kCharacterPaletteSize);
    d.headgear = static_cast<CharacterHeadgear>(bytes[16] % static_cast<uint8_t>(CharacterHeadgear::Count));
    d.back_item = static_cast<CharacterBackItem>(bytes[17] % static_cast<uint8_t>(CharacterBackItem::Count));
    d.torso_style = static_cast<CharacterTorsoStyle>(bytes[18] % static_cast<uint8_t>(CharacterTorsoStyle::Count));
    d.build = static_cast<CharacterBuild>(bytes[19] % static_cast<uint8_t>(CharacterBuild::Count));
    out_design = d;
    return true;
}

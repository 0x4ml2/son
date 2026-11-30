#include "aimassist.hpp"

#include <android/log.h>
#include <bedrocktools/events/EventBus.hpp>
#include <bedrocktools/memory/Signatures.hpp>
#include <bedrocktools/sdk/Memory.hpp>
#include <bedrocktools/sdk/Offsets.hpp>
#include <bedrocktools/sdk/Types.hpp>
#include <bedrocktools/sdk/offsets/Core.hpp>
#include <bedrocktools/sdk/offsets/Inventory.hpp>
#include <bedrocktools/sdk/render/Block.hpp>
#include <bedrocktools/sdk/world/Actor.hpp>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

using namespace bedrocktools;

namespace {

// Valores dependentes de build. Origem de cada um, dentro do source do BedrockTools:
constexpr float kEyeHeight = 1.62f;  // hitbox.cpp soma 1.62f a position() (pes) para achar o olho
constexpr int kScanRadiusXZ = 5;
constexpr int kScanRadiusY = 3;
constexpr float kMinTargetDistance = 0.6f;
constexpr std::size_t kMaxNameLength = 128;

// lightoverlay.cpp: BlockSource_getBlock_t (region = BlockSource*, devolve Block*)
using GetBlockFn = void* (*)(void* region, const sdk::BlockPos& pos);
// armorhud.cpp: ItemStackBaseGetRawNameIdFn
using GetRawNameIdFn = std::string (*)(void* itemStack);

GetBlockFn getBlock = nullptr;
GetRawNameIdFn getRawNameId = nullptr;

void logWarn(const char* msg) {
    __android_log_print(ANDROID_LOG_WARN, "AimAssist", "%s", msg);
}

// ---- funcoes puras (testaveis sem o jogo) ----

float wrapDegrees(float a) {
    if (!std::isfinite(a)) return 0.f;
    a = std::fmod(a, 360.f);
    if (a >= 180.f) a -= 360.f;
    else if (a < -180.f) a += 360.f;
    return a;
}

std::string_view withoutNamespace(std::string_view n) {
    if (n.starts_with("minecraft:")) n.remove_prefix(10);
    return n;
}

bool isEndCrystalName(std::string_view n) { return withoutNamespace(n) == "end_crystal"; }
bool isObsidianName(std::string_view n) { return withoutNamespace(n) == "obsidian"; }

float distance3(const sdk::Vec3& a, const sdk::Vec3& b) {
    const float dx = b.x - a.x, dy = b.y - a.y, dz = b.z - a.z;
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

// Convencao: yaw em graus, 0 aponta para +Z, 90 para -X; pitch positivo olha para baixo.
// Retorna {pitch, yaw}, a mesma ordem que Player::rotation() (compass.cpp: x = pitch, y = yaw).
bool calcAngle(const sdk::Vec3& from, const sdk::Vec3& to, sdk::Vec2& out) {
    const float dx = to.x - from.x, dy = to.y - from.y, dz = to.z - from.z;
    const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (!std::isfinite(dist) || dist < 0.001f) return false;
    out.y = std::atan2(dz, dx) * (180.f / 3.14159265f) - 90.f;
    out.x = -std::asin(std::clamp(dy / dist, -1.f, 1.f)) * (180.f / 3.14159265f);
    return true;
}

// ---- leitura do jogo ----

// Mesma checagem de PreviewSelection.cpp (validStack).
bool validStack(void* stack) {
    if (!stack) return false;
    namespace inv = sdk::offsets::Inventory;
    if (!sdk::field<std::uint8_t>(stack, inv::ItemStackValid)) return false;
    if (!sdk::field<std::uint8_t>(stack, inv::ItemStackCount)) return false;
    void* counter = sdk::field<void*>(stack, inv::ItemStackItemCounter);
    return counter && sdk::field<void*>(counter, 0);
}

// Mesma chamada de armorhud.cpp (getCarriedItem): funcao virtual PlayerGetCarriedItem.
void* carriedItemStack(sdk::Player* player) {
    if (!player) return nullptr;
    void** vtable = *reinterpret_cast<void***>(player);
    if (!vtable) return nullptr;
    void* fn = vtable[sdk::offsets::VTable::PlayerGetCarriedItem];
    if (!fn) return nullptr;
    return reinterpret_cast<void* (*)(void*)>(fn)(player);
}

bool holdingEndCrystal(sdk::Player* player) {
    void* stack = carriedItemStack(player);
    if (!validStack(stack)) return false;
    const std::string name = getRawNameId(stack);
    return name.size() <= kMaxNameLength && isEndCrystalName(name);
}

bool isObsidian(const void* rawBlock) {
    if (!rawBlock) return false;
    const auto* block = static_cast<const sdk::Block*>(rawBlock);
    const std::string* fullName = block->fullName();
    if (!fullName || fullName->empty() || fullName->size() > 64) return false;
    return isObsidianName(*fullName);
}

}  // namespace

AimAssistModule::AimAssistModule() : Module("AimAssist", "Puxa a mira para obsidian com crystal na mao.") {}

void AimAssistModule::onInit() {
    getBlock = reinterpret_cast<GetBlockFn>(memory::resolve(memory::SignatureId::BlockSourceGetBlock));
    getRawNameId = reinterpret_cast<GetRawNameIdFn>(memory::resolve(memory::SignatureId::ItemStackBaseGetRawNameId));
    if (!getBlock) logWarn("assinatura BlockSourceGetBlock nao resolvida: modulo inativo.");
    if (!getRawNameId) logWarn("assinatura ItemStackBaseGetRawNameId nao resolvida: modulo inativo.");

    events::bus().subscribe<events::LocalPlayerPreTickEvent>([this](auto& event) {
        if (!enabled || !event.player || !getBlock || !getRawNameId) return;
        sdk::Player* player = event.player;

        if (!holdingEndCrystal(player)) return;

        const sdk::Vec3 feet = player->position();
        const sdk::Vec3 eye{feet.x, feet.y + kEyeHeight, feet.z};
        if (!std::isfinite(eye.x) || !std::isfinite(eye.y) || !std::isfinite(eye.z)) return;

        void* rotation = player->rotationComponent();
        if (!rotation) return;
        sdk::Vec2& cur = sdk::field<sdk::Vec2>(rotation, 0);
        if (!std::isfinite(cur.x) || !std::isfinite(cur.y)) return;

        sdk::Dimension* dimension = player->dimension();
        if (!dimension) return;
        sdk::BlockSource* blockSource = dimension->blockSource();
        if (!blockSource) return;

        const int baseX = static_cast<int>(std::floor(eye.x));
        const int baseY = static_cast<int>(std::floor(eye.y));
        const int baseZ = static_cast<int>(std::floor(eye.z));

        sdk::Vec3 best{};
        float bestDistance = m_range;
        bool found = false;
        for (int x = -kScanRadiusXZ; x <= kScanRadiusXZ; ++x)
            for (int y = -kScanRadiusY; y <= kScanRadiusY; ++y)
                for (int z = -kScanRadiusXZ; z <= kScanRadiusXZ; ++z) {
                    const sdk::BlockPos pos{baseX + x, baseY + y, baseZ + z};
                    if (!isObsidian(getBlock(blockSource, pos))) continue;
                    const sdk::Vec3 center{pos.x + 0.5f, pos.y + 0.5f, pos.z + 0.5f};
                    const float d = distance3(eye, center);
                    if (d < bestDistance && d > kMinTargetDistance) {
                        bestDistance = d;
                        best = center;
                        found = true;
                    }
                }
        if (!found) return;

        sdk::Vec2 target{};
        if (!calcAngle(eye, best, target)) return;
        cur.x = std::clamp(cur.x + (target.x - cur.x) * m_strength, -90.f, 90.f);
        cur.y = wrapDegrees(cur.y + wrapDegrees(target.y - cur.y) * m_strength);
    });
}

void AimAssistModule::onMenuRegistered() {}

void AimAssistModule::loadConfig(const nlohmann::json& j) {
    Module::loadConfig(j);
    if (j.contains("range") && j["range"].is_number())
        m_range = std::clamp(j["range"].get<float>(), 1.f, static_cast<float>(kScanRadiusXZ));
    if (j.contains("strength") && j["strength"].is_number())
        m_strength = std::clamp(j["strength"].get<float>(), 0.01f, 1.f);
}

void AimAssistModule::saveConfig(nlohmann::json& j) {
    Module::saveConfig(j);
    j["range"] = m_range;
    j["strength"] = m_strength;
}

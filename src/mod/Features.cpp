#include "Features.h"

#include "Config.h"
#include "Global.h"

#include "ll/api/service/Bedrock.h"
#include "mc/client/game/ClientInstance.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/world/actor/player/Player.h"

#include <iterator>

namespace Stipuleroo {
namespace {

// 本地玩家（灵魂出窍要一个 Player*；命令与快捷键都只在游戏内触发）
Player* localPlayer() {
    auto client = ll::service::getClientInstance();
    return client ? client->getLocalPlayer() : nullptr;
}

// ---- 灵魂出窍的读写（唯一需要玩家对象的功能，单独写两个函数）----
bool getFreecam() { return g_FreeCamEnabled; }
void setFreecam(bool enabled) {
    auto* player = localPlayer();
    if (!player) return;
    if (enabled) {
        EnableFreeCamera(player);
    } else {
        DisableFreeCamera(player);
    }
}

struct FeatureDef {
    char const* name;                // 中文名（命令反馈 / 日志）
    char const* command;             // 命令名（不含 /）
    char const* help;                // 命令描述（不含句号与快捷键提示）
    bool        hidden;              // 命令对玩家隐藏（/fs）
    std::string const& (*keyName)(); // 读配置得到快捷键键名
    bool (*get)();                   // 读运行期状态
    void (*set)(bool);               // 写运行期状态（含该功能自己的副作用清理）
    void (*forceOff)();              // 世界切换时的同步清场（可空）
    bool (*defaultOn)();             // 读配置的"进世界默认开关"（nullptr = 进世界恒关）
};

// ============================================================
//  功能表 —— 新增"开 / 关"型功能只在这里加一行
// ============================================================
//   字段顺序：名称 / 命令 / 描述 / 是否隐藏 / 快捷键 / 读 / 写 / 清场 / 默认开关
//   `defaultOn = nullptr` 的功能没有 `xxxDefault` 配置项：每次进世界一律关闭。
constexpr FeatureDef kFeatures[] = {
    {"灵魂出窍模式",
     "fc",
     "开启或关闭灵魂出窍模式",
     false,
     []() -> std::string const& { return StipulerooConfig::get().freecamKey; },
     getFreecam,
     setFreecam,
     ForceDisableFreeCameraNow,
     nullptr},

    {"自动工具切换",
     "at",
     "开启或关闭自动切换工具",
     false,
     []() -> std::string const& { return StipulerooConfig::get().autoToolKey; },
     [] { return g_AutoToolEnabled; },
     [](bool v) { g_AutoToolEnabled = v; },
     nullptr,
     [] { return StipulerooConfig::get().autoToolDefault; }},

    {"伪潜行",
     "fs",
     "开启或关闭伪潜行（本版本无效果）",
     true, // 隐藏命令（原 /fs 为 Internal 权限）
     []() -> std::string const& { return StipulerooConfig::get().fakeSneakKey; },
     [] { return g_FakeSneakEnabled; },
     [](bool v) { g_FakeSneakEnabled = v; },
     nullptr,
     [] { return StipulerooConfig::get().fakeSneakDefault; }},

    {"夜视去雾",
     "rv",
     "开启或关闭夜视去雾",
     false,
     []() -> std::string const& { return StipulerooConfig::get().nightVisionKey; },
     [] { return g_NightVisionEnabled; },
     [](bool v) { g_NightVisionEnabled = v; },
     nullptr,
     [] { return StipulerooConfig::get().nightVisionDefault; }},

    {"自动搭路",
     "ab",
     "开启或关闭自动搭路",
     false,
     []() -> std::string const& { return StipulerooConfig::get().autoBridgeKey; },
     [] { return g_AutoBridgeEnabled; },
     [](bool v) { g_AutoBridgeEnabled = v; },
     nullptr,
     nullptr},

    {"鞘翅自动切换",
     "ae",
     "鞘翅自动切换",
     false,
     []() -> std::string const& { return StipulerooConfig::get().autoElytraKey; },
     [] { return g_AutoElytraEnabled; },
     [](bool v) { SetAutoElytraEnabled(v); },
     ForceStopAutoElytra,
     [] { return StipulerooConfig::get().autoElytraDefault; }},

    {"自动补货",
     "ar",
     "自动补货：手上物品被耗尽后自动补货",
     false,
     []() -> std::string const& { return StipulerooConfig::get().autoRestockKey; },
     [] { return g_AutoRestockEnabled; },
     [](bool v) { SetAutoRestockEnabled(v); },
     ForceStopAutoRestock,
     [] { return StipulerooConfig::get().autoRestockDefault; }},

    {"移除挖掘冷却",
     "fm",
     "移除挖掘冷却（秒破方块恢复 1 块/gt）",
     false,
     []() -> std::string const& { return StipulerooConfig::get().fastMineKey; },
     [] { return g_FastMineEnabled; },
     [](bool v) { g_FastMineEnabled = v; },
     ForceStopFastMine, // 世界切换：复位"不是主机"的提示状态
     [] { return StipulerooConfig::get().fastMineDefault; }},
};

static_assert(std::size(kFeatures) == kFeatureCount, "功能表与 Feature 枚举对不上：两边要一起改");

FeatureDef const& def(Feature f) { return kFeatures[static_cast<int>(f)]; }

} // namespace

char const* featureCommand(Feature f) { return def(f).command; }
char const* featureName(Feature f) { return def(f).name; }
bool        featureHidden(Feature f) { return def(f).hidden; }
int         featureKeyCode(Feature f) { return keyNameToCode(def(f).keyName()); }
std::string const& featureKeyName(Feature f) { return def(f).keyName(); }

std::string featureDescription(Feature f) {
    auto const&        d   = def(f);
    std::string const& key = d.keyName();
    // 未绑定快捷键时不写"（快捷键: ）"，与旧版命令描述保持一致
    return key.empty() ? fmt::format("{}。", d.help) : fmt::format("{}（快捷键: {}）。", d.help, key);
}

bool isFeatureEnabled(Feature f) { return def(f).get(); }

void setFeatureEnabled(Feature f, bool enabled) {
    def(f).set(enabled);
    SROO_DEBUG("Feature: {} {}", def(f).name, enabled ? "已启用" : "已禁用");
}

bool toggleFeature(Feature f) {
    bool const enabled = !isFeatureEnabled(f);
    setFeatureEnabled(f, enabled);
    return enabled;
}

void resetFeaturesToWorldDefaults() {
    // 第一遍：无条件清场（还原相机、丢弃进行中的交易/缓存）—— 这些不能留到下一个世界
    for (auto const& d : kFeatures) {
        if (d.forceOff) d.forceOff();
    }
    // 第二遍：定状态（有 Default 的按配置，没有的关闭）
    for (auto const& d : kFeatures) {
        bool const on = d.defaultOn && d.defaultOn();
        d.set(on);
        SROO_DEBUG("Feature: 复位 {} = {}", d.name, on ? "开" : "关");
    }
    ForceStopAutoMouse(); // /am：三选一模式，不在表里，进世界恒关
    SROO_DEBUG("Feature: 已复位为各功能的进世界默认状态");
}

void disableAllFeatures() {
    for (auto const& d : kFeatures) {
        if (d.forceOff) d.forceOff();
        d.set(false);
    }
    ForceStopAutoMouse();
}

bool handleFeatureHotkey(int keyCode) {
    if (keyCode <= 0) return false;
    for (int i = 0; i < kFeatureCount; ++i) {
        int const code = keyNameToCode(kFeatures[i].keyName());
        if (code > 0 && code == keyCode) {
            toggleFeature(static_cast<Feature>(i));
            return true;
        }
    }
    return false;
}

} // namespace Stipuleroo

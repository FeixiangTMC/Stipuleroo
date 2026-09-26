#pragma once

#include <string>

// ============================================================
//  功能开关总表（"开 / 关"型功能统一在这里登记）
// ============================================================
// 为什么要有这张表：原先每个功能各自维护
//   `g_XxxEnabled` 变量 + 一条命令 + 一个快捷键监听 + 复位时手写一行，
//   加一个功能要改五六处，还容易漏（复位时忘写、命令描述里的快捷键没更新…）。
// 现在新增功能只在这张表里加一行，下面这些行为会自动保持一致：
//   · 命令的注册与描述（自动带上"（快捷键: X）"提示）；
//   · 快捷键 → 切换（每次按键现读配置，所以热重载后立刻按新键名判定）；
//   · 每次进入/退出世界时的默认状态（可配置功能取配置里的 `xxxDefault`，
//     没有 Default 的恒关 —— 命名约定见 Config.h 的文件头）；
//   · 模组禁用/卸载时的"全部关闭"。
//
// 不在表里的：自动鼠标操作 `/am` —— 它是"三选一模式"不是开/关，
// 见 Global.h 的 AutoMouseMode 与 AutoMouse.cpp 的 handleAutoMouseHotkey()。
// ============================================================
namespace Stipuleroo {

enum class Feature : int {
    Freecam = 0,  // 灵魂出窍     /fc —— 进世界恒关
    AutoTool,     // 自动工具     /at
    FakeSneak,    // 伪潜行       /fs（无效果，仅保留开关）
    NightVision,  // 夜视去雾     /rv
    AutoBridge,   // 自动搭路     /ab —— 进世界恒关
    AutoElytra,   // 鞘翅自动切换 /ae
    AutoRestock,  // 自动补货     /ar
    FastMine,     // 移除挖掘冷却 /fm
    Count,
};

inline constexpr int kFeatureCount = static_cast<int>(Feature::Count);

// ---- 静态信息 ----
char const* featureCommand(Feature f);        // 命令名（不含 /），如 "ar"
char const* featureName(Feature f);           // 中文名（命令反馈/日志），如 "自动补货"
std::string featureDescription(Feature f);    // 命令描述（已含快捷键提示，末尾带句号）
bool        featureHidden(Feature f);         // 命令是否对玩家隐藏（/fs）
int         featureKeyCode(Feature f);        // 当前配置解析出的快捷键键码（-1 = 未绑定）
std::string const& featureKeyName(Feature f); // 当前配置里的快捷键键名（空 = 未绑定）

// ---- 运行期开关 ----
bool isFeatureEnabled(Feature f);
void setFeatureEnabled(Feature f, bool enabled); // 含各功能自己的副作用清理
bool toggleFeature(Feature f);                   // 切换并返回切换后的状态

// 进入/退出世界：先无条件清场（相机/进行中的交易不能留到下一个世界），
// 再按配置定状态 —— 有 `xxxDefault` 的取该值，没有的（/fc、/ab）关闭。
// 自动鼠标操作 /am 一并复位（恒关）。
void resetFeaturesToWorldDefaults();
// 模组禁用/卸载：所有功能无条件关闭（不看配置）
void disableAllFeatures();

// 快捷键分发：keyCode 命中某功能的快捷键 → 切换该功能并返回 true
bool handleFeatureHotkey(int keyCode);

} // namespace Stipuleroo

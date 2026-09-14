#pragma once

#include "Log.h" // 统一日志入口（SROO_DEBUG / SROO_WARN / SROO_ERROR）

class Player;

// 灵魂出窍状态标记
extern bool g_FreeCamEnabled;

// 自动工具状态
extern bool g_AutoToolEnabled;

// 伪潜行状态
extern bool g_FakeSneakEnabled;

// 夜视去雾状态
extern bool g_NightVisionEnabled;

// 自动搭路状态
extern bool g_AutoBridgeEnabled;

// 鞘翅智能自动切换状态（/ae）
extern bool g_AutoElytraEnabled;

// ============================================================
//  自动鼠标操作（/am）— 三选一模式
// ============================================================
enum class AutoMouseMode : int {
    Off        = 0, // 关闭
    LeftClick  = 1, // 连续左键点击（攻击）
    RightClick = 2, // 连续右键点击（放置/使用）
    HoldLeft   = 3, // 持续左键长按（挖掘）
};

// 当前模式（同一时刻只会有一个模式生效）
extern AutoMouseMode g_AutoMouseMode;

namespace Stipuleroo {
extern void EnableFreeCamera(Player* pl);
extern void DisableFreeCamera(Player* pl);
// 立即（同步）关闭灵魂出窍：退出世界 / 加入世界 / 模组禁用时调用
extern void ForceDisableFreeCameraNow();
extern void freecameraHook(bool enable);
extern void autoToolHook(bool enable);
extern void fakeSneakHook(bool enable);
extern void nightVisionHook(bool enable);
extern void autoBridgeHook(bool enable);

// ---- 自动鼠标操作 ----
extern void autoMouseHook(bool enable);
extern void SetAutoMouseMode(AutoMouseMode mode);
extern void ToggleAutoMouseMode(AutoMouseMode mode);
// 立即（同步）结束自动操作（含取消正在进行的挖掘）：退出世界 / 死亡 / 禁用模组时调用
extern void ForceStopAutoMouse();
// 弹出 /am 的模式菜单（按钮文本里带各自的快捷键）。
// 返回值：true = 真的弹出了菜单；false = 没弹出来（已退化为聊天栏文字提示，调用方别再提示"已打开菜单"）
extern bool showAutoMouseForm(Player& player);
// 客户端聊天栏反馈当前自动鼠标模式（表单回调 / /am 数字子命令共用）
extern void NotifyAutoMouseMode();

// ---- 配置热重载 ----
// 局内修改 config.json 即时生效。由每帧的 InputHandler::tick 钩子调用
// （EventBus 的 ClientLevelTickEvent 在 26.40 客户端不投递，不能作为驱动源）；
// 内部按 2 秒节流，重复调用无副作用。
extern void pollConfigHotReload();

// ---- 鞘翅智能自动切换（/ae）----
// 输入触发钩子（读客户端 PlayerAuthInputPacket 的跳跃标志）：模组启用时安装
extern void autoElytraHook(bool enable);
// 每帧 tick 驱动（与配置热重载同一驱动源）；内部自带状态机与节流
extern void tickAutoElytra();
// 开关（/ae）；关闭时清空进行中的交易与缓存
extern void SetAutoElytraEnabled(bool enabled);
// 立即清空缓存/进行中的交易（退出世界、进世界、禁用模组时调用）
extern void ForceStopAutoElytra();
} // namespace Stipuleroo

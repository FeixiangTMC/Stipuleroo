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

// 自动补货状态（/ar）
extern bool g_AutoRestockEnabled;

// 移除挖掘冷却状态（/fm）
extern bool g_FastMineEnabled;

// ⚠ 上面的开关不要在别处直接赋值：命令/快捷键/进世界复位统一走 Features.h 的功能表
//   （setFeatureEnabled / toggleFeature / resetFeaturesToWorldDefaults），
//   否则会绕过各功能的副作用清理。这里 extern 只是为了各功能模块内部读状态。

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
// 快捷键分发（/am 的三个模式键）：keyCode 命中 → 切换模式 + 聊天栏反馈，返回 true。
// 与 Features.h 的 handleFeatureHotkey() 一起由 Entry 的键盘监听调用（每帧/每次按键现读配置）。
extern bool handleAutoMouseHotkey(int keyCode);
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
// force = true 时跳过 2 秒节流（只在进/出世界复位前用一次：保证"刚改完就进世界"
// 也能按新值定初始开关，不用等下一次轮询）。
extern void pollConfigHotReload(bool force = false);

// ---- 鞘翅智能自动切换（/ae）----
// 输入触发钩子（读客户端 PlayerAuthInputPacket 的跳跃标志）：模组启用时安装
extern void autoElytraHook(bool enable);
// 每帧 tick 驱动（与配置热重载同一驱动源）；内部自带状态机与节流
extern void tickAutoElytra();
// 开关（/ae）；关闭时清空进行中的交易与缓存
extern void SetAutoElytraEnabled(bool enabled);
// 立即清空缓存/进行中的交易（退出世界、进世界、禁用模组时调用）
extern void ForceStopAutoElytra();

// ---- 自动补货（/ar）----
// 每 tick 驱动（与配置热重载同一驱动源）：手上/副手物品被"用掉" → 自动补同款
extern void tickAutoRestock();
// 开关（/ar）；内部会清空跟踪状态，避免跨世界残留
extern void SetAutoRestockEnabled(bool enabled);
// 立即清空跟踪状态（退出世界、进世界、禁用模组时调用）
extern void ForceStopAutoRestock();
// 安装/卸载"使用事件"钩子（buildBlock / baseUseItem / consumeTotem）
extern void autoRestockHook(bool enable);
// 由各"使用物品"的钩子调用：标记刚刚发生过一次使用/消耗（补货只认它）
//   offhand = true 表示这次用的是副手（图腾等）
extern void NotifyItemUsed(bool offhand);

// ---- 移除挖掘冷却（/fm）----
// 安装/卸载"移除挖掘冷却"钩子（GameMode::startDestroyBlock / continueDestroyBlock）。
// 模组启用时安装一次，运行期开关看 g_FastMineEnabled（关闭时钩子仍在，但直接放行原版逻辑）。
extern void fastMineHook(bool enable);
// 世界切换时清掉"是否主机"的缓存（由功能表的 forceOff 调用）
extern void ForceStopFastMine();

// ---- 通用服务查询 ----
// 本进程此刻是否在当主机（单人 / 局域网主机 / 本地开服）；连远程服务器时为 false。
// 实现见 AutoMouse.cpp：getMinecraft() + VirtualQuery 校验，避免 LL 在"非主机"时解引用毒指针崩溃。
extern bool isHostingLocalServer();
} // namespace Stipuleroo

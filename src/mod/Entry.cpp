#include "Entry.h"
#include "Config.h"
#include "Features.h"
#include "Global.h"

#include "ll/api/io/Logger.h"
#include "ll/api/memory/Hook.h"
#include "ll/api/service/Bedrock.h"
#include "ll/api/service/TargetedBedrock.h"
#include "ll/api/event/EventBus.h"
#include "ll/api/event/client/ClientExitLevelEvent.h"
#include "ll/api/event/client/ClientJoinLevelEvent.h"
#include "ll/api/event/command/ClientCommandRegisterEvent.h"
#include "ll/api/event/input/KeyInputEvent.h"
#include "ll/api/event/player/PlayerDieEvent.h"
#include "ll/api/event/world/ClientLevelTickEvent.h"
#include "ll/api/mod/RegisterHelper.h"
#include "ll/api/command/ParamTraits.h"
#include "mc/client/game/ClientInstance.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/network/packet/AvailableCommandsPacket.h"
#include "mc/server/commands/Command.h"
#include "mc/server/commands/CommandFlag.h"
#include "mc/server/commands/CommandOutput.h"
#include "mc/server/commands/CommandParameterData.h"
#include "mc/server/commands/CommandRegistry.h"
#include "mc/server/commands/CommandVersion.h"
#include "mc/world/actor/player/Player.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <vector>

namespace Stipuleroo {
namespace {

std::atomic_bool gCmdRegistered{false};

// 当前注册表里是否已经有我们的命令？
// ⚠ 不能用"注册表实例指针是否变化"来判断：重进世界时游戏可能把新注册表**分配在同一地址**
//   （2026-09-14 实测：两次 ClientCommandRegisterEvent 的 registry 指针相同，但注册表内容已重建），
//   指针比较会误判成"已注册"→ 直接跳过 → 命令全部失效。用命令名探测才是可靠判据。
bool hasOurCommands(CommandRegistry& registry) {
    return registry.findCommand("fc") != nullptr && registry.findCommand("ae") != nullptr;
}

// ============================================================
//  命令注册：**直接调用游戏自己的注册接口**，不经过 LL 的 CommandRegistrar
// ============================================================
// 为什么弃用 LL 的 `CommandRegistrar::getOrCreateCommand`：
//   它返回并**缓存** CommandHandle，而 handle 内部持有 CommandRegistry::Signature 的**引用**。
//   世界切换时注册表会重建/重哈希 → 该引用悬空；下次再拿缓存里的 handle 去
//   `overload().execute()` → CommandHandle::registerOverload 就往已释放内存里写 →
//   0xC0000005（2026-09-14 崩溃栈：
//     Minecraft.Windows.exe ← CommandHandle::registerOverload ← OverloadData::setFactory
//     ← registerClientCommandsForCurrentRegistry [Entry.cpp:240]）。
//   而 LL 的 `CommandRegistrar::clear()` 没有导出（调用会 LNK2019），我们无法自己清缓存。
//
// 游戏的接口是按**名字**注册/查找签名的，调用方不持有任何内部引用，因此可以安全地反复注册：
//   CommandRegistry::registerCommand(name, desc, perm, flag)
//   CommandRegistry::registerOverload(name, version, allocFn, params)
// 下面两个小类只是让原有命令注册代码的写法（getOrCreateCommand(...).overload().execute(...)）
// 保持不变的适配层。
class StipulerooCommand final : public Command {
public:
    using Handler = std::function<void(CommandOrigin const&, CommandOutput&)>;

    explicit StipulerooCommand(Handler handler) : mHandler(std::move(handler)) {}

    void execute(CommandOrigin const& origin, CommandOutput& output) const override {
        if (mHandler) mHandler(origin, output);
    }

private:
    Handler mHandler;
};

// 带一个必填 int 参数的命令（用于 /am 1|2|3|0 这类"表单弹不出来时的兜底"）。
// 约定（与 LL 的 Overload::addParam 一致）：游戏参数解析器把结果写到 **Command 对象 + mOffset** 处。
// 所以解析目标 mValue 放在对象最前面，mOffset 用 offsetof 取，远离后面的 std::function。
class StipulerooIntCommand final : public Command {
public:
    using Handler = std::function<void(CommandOrigin const&, CommandOutput&, int)>;

    explicit StipulerooIntCommand(Handler handler) : mHandler(std::move(handler)) {}

    void execute(CommandOrigin const& origin, CommandOutput& output) const override {
        if (mHandler) mHandler(origin, output, mValue);
    }

    int mValue{}; // ← 解析结果落点（CommandParameterData::mOffset）

private:
    Handler mHandler;
};

// 构造"一个必填 int 参数"的参数描述：
//   · typeId/parseFn/parseRule 都来自 LL 的 ParamTraits<int>（与 LL 自己注册命令时完全一致）；
//   · flagOffset 传 -1（只有 Optional<> 参数才需要"是否已设置"标志）；
//   · optional = false（必填，省略参数时走另一个无参 overload → 弹菜单）。
CommandParameterData makeRequiredIntParam(char const* name) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winvalid-offsetof"
    constexpr int kValueOffset = static_cast<int>(offsetof(StipulerooIntCommand, mValue));
#pragma clang diagnostic pop
    return CommandParameterData{
        ll::command::ParamTraits<int>::typeId(),
        ll::command::ParamTraits<int>::parseFn(),
        name,
        ll::command::ParamTraits<int>::dataType(),
        nullptr, // enumNameOrPostfix
        nullptr, // subChain
        kValueOffset,
        false, // optional
        -1,    // flagOffset
        ll::command::ParamTraits<int>::options(),
        ll::command::ParamTraits<int>::parseRule(),
    };
}

// description 会以 char const* 存进注册表的 Signature 里 → 字符串必须长期有效
std::vector<std::string>& descriptionStorage() {
    static std::vector<std::string> storage;
    return storage;
}

class DirectCommandHandle {
public:
    DirectCommandHandle(
        CommandRegistry&       registry,
        char const*            name,
        std::string            description,
        CommandPermissionLevel permission
    )
    : mRegistry(registry),
      mName(name) {
        auto& storage = descriptionStorage();
        storage.push_back(std::move(description));
        mRegistry.registerCommand(mName, storage.back().c_str(), permission, CommandFlagValue::NotCheat);
    }

    DirectCommandHandle& overload() { return *this; } // 我们的命令多数无参数，直接注册即可

    void execute(StipulerooCommand::Handler handler) {
        mRegistry.registerOverload(
            mName,
            CommandVersion{},
            [handler = std::move(handler)]() -> std::unique_ptr<Command> {
                return std::make_unique<StipulerooCommand>(handler);
            },
            {} // 无参数
        );
    }

    // 带一个必填 int 参数的 overload（例如 /am 1|2|3|0）
    void intOverload(char const* paramName, StipulerooIntCommand::Handler handler) {
        mRegistry.registerOverload(
            mName,
            CommandVersion{},
            [handler = std::move(handler)]() -> std::unique_ptr<Command> {
                return std::make_unique<StipulerooIntCommand>(handler);
            },
            {makeRequiredIntParam(paramName)}
        );
    }

private:
    CommandRegistry& mRegistry;
    char const*      mName;
};

struct DirectRegistrar {
    CommandRegistry&                                  registry;
    std::vector<std::unique_ptr<DirectCommandHandle>> storage; // 本次注册期间持有 handle

    DirectCommandHandle&
    getOrCreateCommand(char const* name, std::string description, CommandPermissionLevel permission) {
        storage.push_back(std::make_unique<DirectCommandHandle>(registry, name, std::move(description), permission));
        return *storage.back();
    }
};

// 统一注册全部命令。仅在客户端命令注册表可用时调用。
void registerClientCommands(CommandRegistry& registry) {
    DirectRegistrar registrar{registry, {}};

    // ---- 开关型功能（/fc /at /fs /rv /ab /ae /ar）----
    // 命令名、描述（含快捷键提示）、是否隐藏全部来自 Features.h 的功能表：
    // 新增功能只在功能表里加一行，这里和快捷键分发都不用动。
    for (int i = 0; i < kFeatureCount; ++i) {
        auto const feature = static_cast<Feature>(i);
        auto&      cmd     = registrar.getOrCreateCommand(
            featureCommand(feature),
            featureDescription(feature),
            featureHidden(feature) ? CommandPermissionLevel::Internal : CommandPermissionLevel::Any
        );

        cmd.overload().execute([feature](CommandOrigin const&, CommandOutput& output) {
            bool const enabled = toggleFeature(feature);
            return output.success(fmt::format("{}已{}。", featureName(feature), enabled ? "启用" : "禁用"));
        });
    }

    // ---- /am（自动鼠标操作）----
    // 弹出 4 选项表单；也支持 /am 1|2|3|0 直接切模式，
    // 因为远程服务器上"表单/菜单通道"可能不可用，数字子命令是保底入口
    {
        auto& amCmd = registrar.getOrCreateCommand(
            "am",
            "自动鼠标操作：连续左键/右键点击、持续左键/右键长按。不加参数弹出菜单，/am 1|2|3|0 直接切换。",
            CommandPermissionLevel::Any
        );

        amCmd.overload().execute([](CommandOrigin const& origin, CommandOutput& output) {
            auto* entity = origin.getEntity();
            if (!entity || !entity->isPlayer()) {
                return output.error("该命令只能由玩家使用");
            }
            // 只有真的弹出菜单才提示；没弹出来时 showAutoMouseForm 已经给出文字菜单，不再重复提示
            if (Stipuleroo::showAutoMouseForm(*static_cast<Player*>(entity))) {
                return output.success("已打开自动鼠标操作菜单。");
            }
            return; // 无额外提示（命令本身成功，只是没有菜单）
        });

        amCmd.intOverload("mode", [](CommandOrigin const& origin, CommandOutput& output, int mode) {
            auto* entity = origin.getEntity();
            if (!entity || !entity->isPlayer()) {
                return output.error("该命令只能由玩家使用");
            }
            switch (mode) {
            case 0:
                Stipuleroo::SetAutoMouseMode(AutoMouseMode::Off);
                break;
            case 1:
                Stipuleroo::SetAutoMouseMode(AutoMouseMode::LeftClick);
                break;
            case 2:
                Stipuleroo::SetAutoMouseMode(AutoMouseMode::RightClick);
                break;
            case 3:
                Stipuleroo::SetAutoMouseMode(AutoMouseMode::HoldLeft);
                break;
            default:
                return output.error("参数只能是 0（关闭）/1（连续左键）/2（连续右键）/3（持续左键长按）");
            }
            Stipuleroo::NotifyAutoMouseMode(); // 唯一的提示：客户端聊天栏"自动鼠标操作: xxx"
            return;                            // 不再额外提示"已切换"
        });
    }
}

// 为“当前”客户端命令注册表注册全部命令。
//
// registryHint：事件监听器传事件自带的注册表（权威）；钩子路径传 nullptr 时用 service 查询。
// 是否已注册用**命令名探测**（`findCommand`）判断 —— 不能用实例指针比较：
// 重进世界时新注册表可能被分配在同一地址（2026-09-14 实测），指针比较会误判成"已注册"→ 命令全失效。
void registerClientCommandsForCurrentRegistry(CommandRegistry* registryHint = nullptr) {
    CommandRegistry* registry = registryHint;
    if (!registry) {
        if (auto registryRef = ll::service::getCommandRegistry(true)) {
            registry = std::addressof(*registryRef);
        }
    }
    if (!registry) {
        gCmdRegistered = false; // 注册表还没就绪 → 之后（下一次世界加载/钩子）再试
        return;
    }
    if (hasOurCommands(*registry)) {
        gCmdRegistered = true; // 当前注册表里已经有我们的命令，不用重复注册
        return;
    }
    registerClientCommands(*registry);
    gCmdRegistered = true;
    SROO_DEBUG("ClientCommandRegister: commands registered (registry={})", static_cast<void*>(registry));
}

} // namespace (anon2)

// ============================================================
//  退出/进入世界时的状态复位 + 自持 Hook（旁路 EventBus 兜底）
// ============================================================
// 背景: 早期实测本客户端上部分 EventBus 事件不投递（命令注册因此改为直接 hook
//   ClientInstance::onPlayerLoaded / onLevelExit 作为兜底）。命令注册现由 LL 的
//   ClientCommandRegisterEvent 负责（见 enable()），tick 兜底仍在。
namespace {

// 退出世界 / 进入世界：所有功能回到"进世界默认状态"（开关型功能见 Features.h：
// 有 xxxDefault 的按配置取值，/fc /ab 恒关；/am 恒关）。
void resetAllStates() {
    // 先把"刚改完还没轮到轮询"的 config.json 立刻读进来：否则在菜单/世界里改完
    // xxxDefault 就立刻进世界时，这一次进世界还会用旧值（2 秒节流的下一次就来不及了）。
    Stipuleroo::pollConfigHotReload(true);
    Stipuleroo::resetFeaturesToWorldDefaults();
    // 世界切换后游戏会重建客户端命令注册表 → 让每帧兜底去核实/补注册
    // （不能再用"注册表指针变没变"判断：新注册表可能落在同一地址上）
    gCmdRegistered = false;
}

// 模组被禁用/卸载：无条件关闭全部功能（不看配置）
void disableAllStates() {
    Stipuleroo::disableAllFeatures();
    gCmdRegistered = false;
}

} // namespace (anon2)

// ============================================================
//  配置热重载（局内修改 config.json 即时生效）
// ============================================================
// 每 ~2 秒检查一次配置文件的时间戳/大小；变化则重新解析并应用。
// 快捷键 / 鼠标间隔都是"每次使用时现读配置"，所以重载后立刻生效；
// debugLog 也是重载后立即生效。
// 注意：`xxxDefault`（进世界默认开关）影响的是**下一次**进入世界，不会当场改当前状态
//（局内要改状态请用命令/快捷键）。
// **无任何界面/聊天栏提示**：只写诊断日志（SROO_DEBUG，需 config debugLog=true）。
//
// ⚠ 驱动源：**不能**用 EventBus 的 ClientLevelTickEvent —— 26.40 客户端上
//   实测该事件 0 次投递（同命令注册失效的原因）。改由每帧都会跑的
//   InputHandler::tick 钩子调用 pollConfigHotReload()（见 AutoMouse.cpp）。
namespace {

std::filesystem::file_time_type gCfgWriteTime{};
std::uintmax_t                  gCfgSize{};
bool                            gCfgWatchInit{};
std::filesystem::path           gCfgPath; // enable() 时记下，供每帧轮询使用

} // namespace (anon3)

// 配置热重载轮询入口：由每帧的 InputHandler::tick 钩子调用（内部按 2 秒节流）
void pollConfigHotReload(bool force) {
    if (gCfgPath.empty()) return;

    using Clock = std::chrono::steady_clock;
    static Clock::time_point last{};
    auto const               now = Clock::now();
    if (!force && last.time_since_epoch().count() != 0 && now - last < std::chrono::milliseconds(2000)) return;
    last = now;

    std::error_code ec;
    auto            writeTime = std::filesystem::last_write_time(gCfgPath, ec);
    if (ec) return;
    auto size = std::filesystem::file_size(gCfgPath, ec);
    if (ec) return;

    if (!gCfgWatchInit) { // 首次只记录基线，避免启动时误报
        gCfgWatchInit = true;
        gCfgWriteTime = writeTime;
        gCfgSize      = size;
        return;
    }
    if (writeTime == gCfgWriteTime && size == gCfgSize) return;

    gCfgWriteTime = writeTime;
    gCfgSize      = size;

    if (StipulerooConfig::get().reload(gCfgPath)) {
        Stipuleroo::g_debugLog = StipulerooConfig::get().debugLog;
        SROO_DEBUG("Config: hot reloaded from {}", gCfgPath.string());
    } else {
        SROO_DEBUG("Config: hot reload failed (JSON 解析失败或文件不可读，已保留原配置)");
    }
}

LL_TYPE_INSTANCE_HOOK(
    StipulerooJoinHook,
    ll::memory::HookPriority::Normal,
    ClientInstance,
    &ClientInstance::$onPlayerLoaded,
    void,
    Player& player
) {
    resetAllStates();
    SROO_DEBUG("JoinHook: onPlayerLoaded fired, states reset");
    origin(player);
}

// 退出世界 → 复位 (旁路 EventBus: ClientExitLevelEvent 收不到)
LL_TYPE_INSTANCE_HOOK(
    StipulerooExitHook,
    ll::memory::HookPriority::Normal,
    ClientInstance,
    &ClientInstance::$onLevelExit,
    void
) {
    resetAllStates();
    SROO_DEBUG("ExitHook: onLevelExit fired, states reset");
    origin();
}

// 客户端加载远端命令 → 命令注册的**第二条保险**。
//
// 主路径是 LL 的 ClientCommandRegisterEvent（见 enable()）：LL 的 loadRemoteCommands 钩子里
// 会先 `registrar.clear()` 丢掉上一代 handle，然后发布事件，我们的事件监听器再注册。
// 但实测重进世界时存在"事件投递了、注册表却是同一个地址（内容已重建）"的情形，
// 因此这里再挂一个钩子：**在 origin() 之后**执行 —— 此时 LL 的钩子已经跑完（clear 已发生），
// 所以这里补注册是安全的；而 registerClientCommandsForCurrentRegistry() 里用
// "注册表里有没有我们的命令"（findCommand 探测）来判断是否需要补，不会重复注册。
LL_TYPE_INSTANCE_HOOK(
    StipulerooCmdRegHook,
    ll::memory::HookPriority::Normal,
    CommandRegistry,
    &CommandRegistry::loadRemoteCommands,
    void,
    AvailableCommandsPacket const& packet
) {
    origin(packet);
    registerClientCommandsForCurrentRegistry();
}

struct EntryHooksImpl {
    ll::memory::HookRegistrar<StipulerooJoinHook, StipulerooExitHook, StipulerooCmdRegHook> r;
};

std::unique_ptr<EntryHooksImpl> gEntryHooks;

Entry& Entry::getInstance() {
    static Entry instance;
    return instance;
}

bool Entry::load() { return true; }

bool Entry::enable() {
    // 0. 加载配置文件
    auto configPath = mSelf.getModDir() / "config" / "config.json";
    gCfgPath        = configPath; // 供 pollConfigHotReload() 每帧轮询使用
    StipulerooConfig::get().load(configPath);

    // 0.0 诊断日志开关：正式版默认静默（config.json 里把 "debugLog" 设为 true 可临时打开）
    Stipuleroo::g_debugLog = StipulerooConfig::get().debugLog;
    SROO_DEBUG("Stipuleroo: 诊断日志已启用 (config debugLog=true)");

    // 0.05 功能的初始开关状态：直接按"进世界默认状态"来一遍
    //      （有 xxxDefault 的取配置，/fc /ab /am 恒关）。世界加载时还会再复位一次。
    Stipuleroo::resetFeaturesToWorldDefaults();
    Stipuleroo::autoElytraHook(true);  // 输入触发钩子（读 PlayerAuthInputPacket 的跳跃标志）
    Stipuleroo::autoRestockHook(true); // "使用事件"钩子（补货只认使用/消耗）
    Stipuleroo::fastMineHook(true);    // "移除挖掘冷却"钩子（GameMode 的 start/continueDestroyBlock）

    // 0.1 快捷键**不注册进游戏按键表**：原版「设置→键盘」里看不到本模组的键位，改键位只在 config.json 里改。
    //     理由：那种注册只影响原版按键表（可在设置界面重映射），但重映射的结果我们并不读 ——
    //     热键判定走下面的 KeyInputEvent 监听器、每次按键现读配置，注册进去只会多一份「改了也没用」的假键位。
    //     （LL 的 KeyInputEvent 钩在 HIDController 的 onKeyDown/onKeyUp 上，任何键都会发，与注册无关。）
    for (int i = 0; i < kFeatureCount; ++i) {
        auto const feature = static_cast<Feature>(i);
        int const  code    = Stipuleroo::featureKeyCode(feature);
        if (code > 0) {
            SROO_DEBUG("Hotkey: {} = {} (keyCode {})", featureName(feature), featureKeyName(feature), code);
        }
    }
    {
        auto& cfg    = StipulerooConfig::get();
        auto  logOne = [](char const* name, std::string const& key) {
            int const code = keyNameToCode(key);
            if (code > 0) SROO_DEBUG("Hotkey: {} = {} (keyCode {})", name, key, code);
        };
        logOne("AutoMouseLeftClick", cfg.autoMouseLeftClickKey);
        logOne("AutoMouseRightClick", cfg.autoMouseRightClickKey);
        logOne("AutoMouseHoldLeft", cfg.autoMouseHoldLeftKey);
    }

    // 0.2 快捷键 — **一个监听器**分发全部功能：
    //     先问功能表（/fc /at /fs /rv /ab /ae /ar），再问 /am 的三个模式键。
    //     键位每次按键现读配置；/am 切模式后会在聊天栏给一行反馈（与 /am 命令一致）。
    //     统一要求：只在没有界面（hud_screen）且已有本地玩家时响应。
    mHotkeyListener = ll::event::EventBus::getInstance().emplaceListener<ll::event::input::KeyInputEvent>(
        [](ll::event::input::KeyInputEvent& ev) {
            if (!ev.isDown()) return;
            auto ci = ll::service::getClientInstance();
            if (!ci) return;
            if (ci->getScreenName() != "hud_screen") return;
            if (!ci->getLocalPlayer()) return;
            int const code = ev.keyCode();
            if (Stipuleroo::handleFeatureHotkey(code)) return;
            Stipuleroo::handleAutoMouseHotkey(code);
        }
    );

    // 1. 安装 Hook
    Stipuleroo::freecameraHook(true);
    Stipuleroo::autoToolHook(true);
    Stipuleroo::fakeSneakHook(true);
    Stipuleroo::nightVisionHook(true);
    Stipuleroo::autoBridgeHook(true);
    Stipuleroo::autoMouseHook(true);

    auto& bus = ll::event::EventBus::getInstance();
    if (!gEntryHooks) {
        gEntryHooks = std::make_unique<EntryHooksImpl>();
    }

    // 2. 客户端加入世界 → 自动退出灵魂出窍 + 关闭所有功能（状态复位）
    mJoinLevelListener = bus.emplaceListener<ll::event::client::ClientJoinLevelEvent>(
        [](ll::event::client::ClientJoinLevelEvent&) {
            resetAllStates();
            SROO_DEBUG("ClientJoinLevelEvent: state reset");
        }
    );

    // 2.1 客户端命令注册（唯一路径）— LL 在 CommandRegistry::loadRemoteCommands hook 中发布。
    //     必须用默认优先级（Normal）：LL 内置命令的监听器注册得更早、同为 Normal，
    //     会先执行并把上一代 CommandHandle 缓存 clear() 掉，我们随后拿到的是新 handle。
    mClientCmdListener = bus.emplaceListener<ll::event::command::ClientCommandRegisterEvent>(
        [](ll::event::command::ClientCommandRegisterEvent& ev) {
            SROO_DEBUG("ClientCommandRegisterEvent fired");
            registerClientCommandsForCurrentRegistry(std::addressof(ev.commandRegistry())); // 用事件自带的注册表
        }
    );

    // 2.2 客户端世界 tick —— 命令注册兜底（+ 配置热重载兜底）
    //     ⚠ 该事件实测**会**投递（每次进世界后 `ClientLevelTick: 命令注册兜底触发` 可见），
    //     但进世界前/关卡切换期间不投递，粒度也不如每帧稳定：
    //     热重载的真正驱动源是每帧的 InputHandler::tick 钩子 → Stipuleroo::pollConfigHotReload()；
    //     命令注册兜底同理，仅在“本次世界尚未注册成功”时兜底一次。
    mTickListener = bus.emplaceListener<ll::event::world::ClientLevelTickEvent>(
        [](ll::event::world::ClientLevelTickEvent&) {
            static int tickCount = 0;
            ++tickCount;
            if ((tickCount % 40) == 0) { // 每 ~2 秒检查一次配置是否被改动（局内热重载）
                pollConfigHotReload();
            }
            if ((tickCount % 20) != 0) return;
            if (gCmdRegistered.load()) return;
            if (!ll::service::getCommandRegistry(true)) return;
            SROO_DEBUG("ClientLevelTick: 命令注册兜底触发");
            registerClientCommandsForCurrentRegistry();
        }
    );

    // 3. 死亡 → 自动退出（灵魂出窍 + 自动鼠标操作）
    mDieListener = bus.emplaceListener<ll::event::player::PlayerDieEvent>(
        [](ll::event::player::PlayerDieEvent& ev) {
            Stipuleroo::ForceStopAutoMouse();
            if (g_FreeCamEnabled) {
                Stipuleroo::DisableFreeCamera(&ev.self());
            }
        }
    );

    // 4. 退出世界 → 所有功能复位（同步还原相机，防止残留状态卡住下个世界）
    mExitLevelListener = bus.emplaceListener<ll::event::client::ClientExitLevelEvent>(
        [](ll::event::client::ClientExitLevelEvent&) {
            resetAllStates();
            SROO_DEBUG("ClientExitLevelEvent: state reset");
        }
    );

    return true;
}

// 卸载 Hook / 监听器（disable 与 unload 共用）
static void releaseHooksAndListeners() {
    disableAllStates(); // 无条件关闭全部功能（同步还原灵魂出窍相机、结束自动鼠标操作）
    gEntryHooks.reset();
    Stipuleroo::autoToolHook(false);
    Stipuleroo::fakeSneakHook(false);
    Stipuleroo::nightVisionHook(false);
    Stipuleroo::autoBridgeHook(false);
    Stipuleroo::autoMouseHook(false);
    Stipuleroo::autoElytraHook(false);
    Stipuleroo::autoRestockHook(false);
    Stipuleroo::fastMineHook(false);
    Stipuleroo::freecameraHook(false);
}

bool Entry::disable() {
    releaseHooksAndListeners();
    return true;
}

bool Entry::unload() {
    releaseHooksAndListeners();
    auto& bus = ll::event::EventBus::getInstance();
    bus.removeListener(mJoinLevelListener);
    bus.removeListener(mClientCmdListener);
    bus.removeListener(mTickListener);
    bus.removeListener(mDieListener);
    bus.removeListener(mExitLevelListener);
    bus.removeListener(mHotkeyListener);
    return true;
}

} // namespace Stipuleroo

LL_REGISTER_MOD(Stipuleroo::Entry, Stipuleroo::Entry::getInstance());

// ============================================================
//  Stipuleroo —— 移除挖掘冷却（/fm）
// ============================================================
//  基岩版挖方块有两处"自我限速"，都在 `GameMode::continueDestroyBlock` 里
//  （客户端本地预测实例与本地主机的服务端实例跑的是同一份代码）：
//
//   ① 选择延迟 → 秒破方块 1 块 / 2gt（原版 bug，MCPE-218370）
//      进函数先判"目标方块变了没"：变了就只做「停旧 + 选新 + 发 StartDestroyBlock」，
//      并把 mOldDestroyProgress / mDestroyProgress 清零、mDestroyBlockPos 指到新方块、
//      mLastDestroyTime 记成现在 —— **这一次调用不加破坏进度**。秒破方块本该一 tick 碎，
//      于是白搭一 tick → 10 块/秒，而不是 20 块/秒。
//
//   ② 破坏后的额外冷却 → 非秒破方块每次 +creativeDestructionTickDelay（实测 250ms）
//      破坏完成时：`mNoDestroyUntil = now`，若方块不是秒破（destroyRate < 1）再加
//      1e6 * creativeDestructionTickDelay（毫秒 → 计时器单位）。之后每次进函数都会
//      `if (now < mNoDestroyUntil) return;` —— 于是"挖完一块还得等 250ms"。
//
//  做法（全是本地状态改写，不发包、不改协议）：
//    · ① 在 origin **之前**：`if (mOldDestroyProgress == 0) mDestroyBlockPos = pos;`
//      —— 提前把"目标方块"对齐成当前方块，origin 里"位置变了"的分支就不成立，
//         于是这一 tick 直接累积进度 → 秒破方块恢复 1 块/gt。
//         （这一步与 CoralFans 26.51.1 的 `minerule mining_72k` 一致，他们只做了这一步。）
//    · ② 在 origin **之后**：`mNoDestroyUntil = {}` —— 冷却当场清掉。
//      `startDestroyBlock` 也会设这个冷却（创造即时破坏 / 进度已满直接破坏），那里也挂一份。
//
//  ⚠ 不动 `_enableBlockBreakDelay()` 那条"连续挖掘进度惩罚"（0.25/0.47/0.80 系数）：反编译确认
//    该分支的前置条件里就有"游戏模式 = 创造（或世界默认 = 创造）"，即**它只在创造类模式生效**，
//    生存模式走的是 `delta * rate`（正常速度）—— 生存侧根本没有这条惩罚可去，而创造侧本来就要保持原版。
//
//  ⚠ 创造 / 旁观模式**整体不介入**（2026-09-26 用户实测反馈：创造模式破坏过快）：原版在创造模式
//    用 `creativeDestructionTickDelay` 给每次破坏节流，清掉它就会变成"每 tick 一块"。
//
//  ⚠⚠ 「只改客户端就够了」——**实测否定**（2026-09-26，见 docs/feature-fastmine.md §8）：
//    这个函数在镜像里没有任何直接调用者（只有 GameMode / SurvivalMode 两张虚表的槽位），
//    双方各走自己实例的虚表。做过一次"只改客户端实例（isLocalPlayer()）"的对照实验，日志：
//      客户端实例 破坏 101 块 / 调用 297 次 → 20.0 块/秒
//      非本地实例 破坏  35 块 / 调用 101 次（未改其状态）
//    即：客户端那份确实能跑到 1 块/gt，但**本地主机那份服务端实例自己仍在限速**（≈7 块/秒），
//    而"世界里的方块真正消失"由它决定 ⇒ 手感上完全没有加速。
//    所以本地主机时**两份实例都要放行**（按玩家名认人，见 isMyGameMode）。
//    推论：远程服务器上服务端那份我们够不着 —— 它是否也自己算进度/限速取决于服务端采用哪套游戏模式信使
//    （镜像里有 `ClientGameModeMessenger`/`ServerGameModeMessenger` 与 `ServerAuth*` 两族），客户端改不动。
//
//  ⚠ 本质属于加速挖掘，部分服务器会拒绝/回滚（方块"挖了又回来"）甚至踢人。
// ============================================================
#include "Global.h"

#include "Config.h"

#include "ll/api/memory/Hook.h"
#include "ll/api/service/Bedrock.h"
#include "mc/client/game/ClientInstance.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/deps/core/math/Vec3.h"
#include "mc/world/actor/player/Player.h"
#include "mc/world/gamemode/GameMode.h"
#include "mc/world/level/BlockPos.h"

#include <chrono>
#include <memory>

// 移除挖掘冷却状态（/fm）
bool g_FastMineEnabled = false;

namespace {

using Clock = std::chrono::steady_clock;

// ---- 诊断计数（仅 debugLog=true 时输出）：每 5 秒报一次实际破坏速率，用来验收"1 块/gt" ----
// 按 `isLocalPlayer()` 分成"客户端实例"与"非本地实例（本地主机的服务端玩家那份）"：
// 两者都要放行，但分开报才能看出"哪一份在限速"（正是 §8 那次实验的判据）。
int               g_clientCalls     = 0;
int               g_clientDestroyed = 0;
int               g_otherCalls      = 0;
int               g_otherDestroyed  = 0;
Clock::time_point g_reportSince{};

// 是否"我自己"的 GameMode：
//   · 客户端本地玩家实例（`Actor::isLocalPlayer()`）；或
//   · 本地主机上的服务端玩家实例 —— 同一个玩家、同一个身份，用玩家名认人。
// 本地主机上**别人**的实例不匹配，不会被加速。
[[nodiscard]] bool isMyGameMode(GameMode& gm) {
    if (gm.mPlayer.isLocalPlayer()) return true;
    auto  client = ll::service::getClientInstance();
    auto* local  = client ? client->getLocalPlayer() : nullptr;
    if (!local) return false;
    return gm.mPlayer.getNameTag() == local->getNameTag();
}

// 创造 / 旁观模式保持原版节流（见文件头）：原版这两类模式有 `creativeDestructionTickDelay` 的每次破坏节流，
// 把它清掉就是"每 tick 一块"的过快手感。
[[nodiscard]] bool isVanillaThrottled(Player& player) {
    if (!player.isCreative() && !player.isSpectator()) return false;
    static bool logged = false;
    if (!logged) {
        logged = true;
        SROO_DEBUG("FastMine: 当前是创造/旁观模式 → 本功能不介入（保持原版破坏节流）");
    }
    return true;
}

// ---- 「本世界是不是我在当主机」----
// 本功能只对**进程内**的 GameMode 实例有效：连远程服务器时，权威那份（决定方块真正消失的那份）
// 在别人进程里，客户端怎么改都没用（实测见 docs/feature-fastmine.md §9/§10），所以不介入。
// 检测用 `isHostingLocalServer()`（getMinecraft() + VirtualQuery 的安全取法，不解引用毒指针）。
bool g_loggedNotHost = false; // 每个世界只提示一次；进/出世界时由 ForceStopFastMine() 复位

[[nodiscard]] bool hostedWorld() {
    if (Stipuleroo::isHostingLocalServer()) return true;
    if (!g_loggedNotHost) {
        g_loggedNotHost = true;
        SROO_DEBUG("FastMine: 不是主机（连的是远程服务器）→ 服务端那份进度/冷却客户端改不到，本功能不介入");
    }
    return false;
}

void reportRateIfDue(GameMode& gm, bool hosted) {
    if (!Stipuleroo::g_debugLog) return;
    auto const now = Clock::now();
    if (g_reportSince.time_since_epoch().count() == 0) {
        g_reportSince = now;
        SROO_DEBUG(
            "FastMine: 已启用（{}；游戏模式={}，creativeDestructionTickDelay={} ms —— 原版非秒破方块破坏后的额外冷却）",
            hosted ? "主机世界" : "远程服务器·本功能不介入",
            static_cast<int>(gm.mPlayer.getPlayerGameType()),
            gm.creativeDestructionTickDelay.get().count()
        );
        return;
    }
    double const seconds = std::chrono::duration<double>(now - g_reportSince).count();
    if (seconds < 5.0) return;
    SROO_DEBUG(
        "FastMine: 最近 {:.1f}s[{}]：客户端实例 破坏 {} 块 / 调用 {} 次 → {:.1f} 块/秒；"
        "主机服务端实例 破坏 {} 块 / 调用 {} 次",
        seconds,
        hosted ? "主机" : "远程服·未介入",
        g_clientDestroyed,
        g_clientCalls,
        g_clientDestroyed / seconds,
        g_otherDestroyed,
        g_otherCalls
    );
    g_reportSince     = now;
    g_clientCalls     = 0;
    g_clientDestroyed = 0;
    g_otherCalls      = 0;
    g_otherDestroyed  = 0;
}

} // namespace

// ---- ② 起挖/即时破坏：把冷却清掉（创造即时破坏、进度已满直接破坏都在这里设冷却）----
LL_TYPE_INSTANCE_HOOK(
    FastMineStartDestroyHook,
    ll::memory::HookPriority::Normal,
    GameMode,
    &GameMode::$startDestroyBlock,
    bool,
    BlockPos const& pos,
    uchar           face,
    bool&           hasDestroyedBlock
) {
    bool const result = origin(pos, face, hasDestroyedBlock);

    auto* gm = reinterpret_cast<GameMode*>(this);
    if (g_FastMineEnabled && isMyGameMode(*gm) && hostedWorld() && !isVanillaThrottled(gm->mPlayer)) {
        gm->mNoDestroyUntil = std::chrono::steady_clock::time_point{};
    }
    return result;
}

// ---- ① 选择延迟 + ② 额外冷却：都在这里 ----
LL_TYPE_INSTANCE_HOOK(
    FastMineContinueDestroyHook,
    ll::memory::HookPriority::Normal,
    GameMode,
    &GameMode::$continueDestroyBlock,
    bool,
    BlockPos const& pos,
    uchar           face,
    Vec3 const&     playerPos,
    bool&           hasDestroyedBlock
) {
    auto* gm = reinterpret_cast<GameMode*>(this);
    if (!isMyGameMode(*gm)) { // 本地主机上别人的实例：完全不动
        return origin(pos, face, playerPos, hasDestroyedBlock);
    }

    // 远程服务器：权威那份在别人进程里，怎么改都白改 → 不介入（每世界提示一次）
    bool const hosted = hostedWorld();
    bool const active = g_FastMineEnabled && hosted && !isVanillaThrottled(gm->mPlayer);

    // ① 去掉"选择延迟"：原版这一 tick 只做选中/发 StartDestroyBlock、不加破坏进度，
    //    秒破方块因此 1 块/2gt。把 mDestroyBlockPos 提前对齐成"就是要挖这块"，
    //    origin 里"位置变了"的分支（它会清进度）就不成立。
    if (active && gm->mOldDestroyProgress == 0.0f) {
        gm->mDestroyBlockPos = pos;
    }

    bool const result = origin(pos, face, playerPos, hasDestroyedBlock);

    // ② 去掉破坏后的额外冷却（非秒破方块每次 +creativeDestructionTickDelay）
    if (active) {
        gm->mNoDestroyUntil = std::chrono::steady_clock::time_point{};
    }

    if (g_FastMineEnabled) {
        if (gm->mPlayer.isLocalPlayer()) {
            ++g_clientCalls;
            if (hasDestroyedBlock) ++g_clientDestroyed;
        } else {
            ++g_otherCalls;
            if (hasDestroyedBlock) ++g_otherDestroyed;
        }
        reportRateIfDue(*gm, hosted);
    }
    return result;
}

namespace {

struct FastMineHooks {
    ll::memory::HookRegistrar<FastMineStartDestroyHook, FastMineContinueDestroyHook> r;
};

std::unique_ptr<FastMineHooks> g_fastMineHooks;

} // namespace

namespace Stipuleroo {

// 安装/卸载"移除挖掘冷却"钩子（模组启用时安装；开关看 g_FastMineEnabled）
void fastMineHook(bool enable) {
    if (enable) {
        if (!g_fastMineHooks) {
            g_fastMineHooks = std::make_unique<FastMineHooks>();
            SROO_DEBUG("FastMine: hooks installed (startDestroyBlock / continueDestroyBlock)");
        }
    } else {
        g_fastMineHooks.reset();
    }
}

// 进/出世界时复位"是否需要提示不是主机"（由 Features 功能表的 forceOff 调用）
void ForceStopFastMine() { g_loggedNotHost = false; }

} // namespace Stipuleroo

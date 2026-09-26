#include "Global.h"

#include <atomic>
#include <chrono>
#include <memory>
#include <string>

#include "Config.h"
#include "ll/api/memory/Hook.h"
#include "ll/api/service/TargetedBedrock.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/network/PacketSender.h"
#include "mc/network/packet/InventoryTransactionPacket.h"
#include "mc/network/packet/InventoryTransactionPacketPayload.h"
#include "mc/network/packet/LegacySetSlot.h"
#include "mc/world/ContainerID.h"
#include "mc/world/actor/player/Inventory.h"
#include "mc/world/actor/player/Player.h"
#include "mc/world/actor/player/PlayerInventory.h"
#include "mc/world/containers/ContainerEnumName.h"
#include "mc/world/gamemode/GameMode.h"
#include "mc/world/inventory/transaction/ComplexInventoryTransaction.h"
#include "mc/world/inventory/transaction/InventoryAction.h"
#include "mc/world/inventory/transaction/InventorySource.h"
#include "mc/world/inventory/transaction/InventorySourceType.h"
#include "mc/world/inventory/transaction/InventoryTransaction.h"
// 26.51 起按值构造 InventoryTransaction（fromType 需要传入交易内容）→ 该类型必须完整
#include "mc/world/inventory/transaction/InventoryTransactionItemGroup.h"
#include "mc/world/item/HandSlot.h"
#include "mc/world/item/Item.h"
#include "mc/world/item/ItemDescriptor.h"
#include "mc/world/item/ItemStack.h"
#include "mc/world/level/GameType.h"

// ============================================================
//  自动补货（/ar）
// ------------------------------------------------------------
//  手中（主手 = 当前选中的快捷栏槽）或副手的物品**被用掉/消耗掉**后，自动把同款物品**搬**到手上：
//    · 方块 / 消耗品：整叠用完（槽位变空）→ 搬一叠同款过来；
//    · 工具 / 武器等有耐久的物品：耐久耗尽物品消失 → 搬一件同款过来（优先剩余耐久最多的）；
//    · 副手：不死图腾被消耗后 → 搬一个到副手。
//
//  ★ 触发模型（2026-09-25 第三版）：**按"界面是否打开"分两种判据**
//    · HUD（没开任何界面）：手上/副手空了就补 —— 被用掉、被丢出（Q / Ctrl+Q）都算
//      （"东西没了，再给我一个"）；
//    · 界面打开（背包/箱子/聊天/表单…）：只有真正的"使用/消耗"事件才补 —— 例如
//      开着背包时不死图腾触发；而手动拖到别的槽 / 丢出 / 丢进箱子 / 拿去合成都**不补**。
//
//    "使用/消耗"事件由这些挂点打时间戳（见 NotifyItemUsed 的调用点）：
//      GameMode::$buildBlock / $useItem / baseUseItem / $useItemOn / $interact / $attack /
//      $startDestroyBlock / $destroyBlock / $continueDestroyBlock
//      （前一批里 7 个挂在 FreeCamera 已有钩子里顺带通知；buildBlock/baseUseItem 是本文件的钩子）
//      Player::$consumeTotem（副手图腾，本文件自己的钩子）
//    拿不到同款、或界面里没有使用事件 → **直接丢弃**，不排队、不等待条件满足。
//
//  ★ 搬运方式：在**背包/快捷栏里找同款 → 与目标槽互换**（AutoElytra 换装同款的 legacy 交易写法：
//    InventoryTransaction 两条互为交换的 action → ComplexInventoryTransaction::fromType(NormalTransaction, tx)
//    → InventoryTransactionPacket + LegacySetItemSlots 请求服务端回发这两个槽）。
//    · 同款在快捷栏其它槽时也走这条路**把物品搬到选中槽**（而不是切换选中槽 ——
//      AutoTool 是"切到工具所在的槽"，补货是"把工具拿到手上"，两者不同）。
//    · **补货要等这次"使用"处理完**（默认 120ms，config.autoRestockSettleMs；0=立刻）：
//      玩家的使用要随 PlayerAuthInputPacket 在那个游戏 tick 末尾才发出去，我们的交易若抢在
//      前面发到服务端会被整笔拒绝 → 客户端把手上的物品回滚 = "连续投掷喷溅药水偶尔卡手"。
//      **注意：本地预测写与发包必须成对**（曾经试过"本地先写、包晚点发"，结果本地预测在等待
//      期间被状态同步冲掉、交易又没发出去 → 补货直接不生效）。根因与实测数据见下方注释。
//    · **同一次耗尽会按冷却重试**（`retryIntervalUs()` = max(沉降, 180ms)）：服务端拒绝时客户端
//      自动回滚（物品不丢），冷却后继续尝试；只有"背包里没有同款"才彻底放弃。
//
//  ★ 本地预测（关键差异，来自实测）：
//    · ContainerID::Inventory（快捷栏/背包）：两侧都先本地写好。实测主手补货正常。
//    · ContainerID::Offhand（副手）：**绝不本地写**。实测本地写副手会让那件物品变成
//      "能用但取不出来"的幽灵物品（本地那份没有合法的物品网络 id），退出游戏重进才恢复；
//      副手内容交给服务端同步（我们已经在 LegacySetItemSlots 里请求回发该槽）。
// ============================================================

bool g_AutoRestockEnabled = false;

namespace {

using Clock = std::chrono::steady_clock;

constexpr int     kInventorySize = 36; // ContainerID::Inventory：0..8 快捷栏，9..35 背包
constexpr int64_t kUseWindowUs   = 300'000; // 使用事件的有效窗口（微秒）= 300ms

// "刚刚发生过使用/消耗"的时间戳（微秒；0 = 从未）
std::atomic<int64_t> g_mainUsedAtUs{};
std::atomic<int64_t> g_offUsedAtUs{};

int64_t nowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count();
}

// 手上/副手的"上一个物品"快照：用来知道"被用掉的是什么"
struct Snapshot {
    bool        valid{};      // 是否记录过物品
    bool        attempted{};  // 这次耗尽是否已经尝试过补货（配合 lastTryUs 做冷却）
    int         attempts{};   // 这个耗尽周期里一共尝试过几次补货（诊断用）
    int64_t     lastTryUs{};  // 上次尝试补货的时刻（冷却用）
    int         slot{};       // 主手记快捷栏槽位（副手固定 -1）
    std::string name;         // 物品名（minecraft:xxx）
    short       aux{};        // 数据值（方块变体等）
    int         count{};      // 数量
    int         remaining{-1};// 剩余耐久（无耐久概念 = -1）
};
Snapshot g_lastMain;
Snapshot g_lastOff;

// 判断"有耐久概念"：maxDamage > 0
[[nodiscard]] bool isDamageable(ItemStack const& stack) {
    if (stack.isNull()) return false;
    Item const* item = stack.getDescriptor().getItem();
    return item && item->getMaxDamage() > 0;
}

// 是不是不死图腾（`consumeTotem` 里用来判断"哪只手拿着图腾"）
[[nodiscard]] bool isTotem(ItemStack const& stack) {
    return !stack.isNull() && stack.getTypeName() == "minecraft:totem_of_undying";
}

// 剩余耐久；无耐久概念返回 -1
[[nodiscard]] int remainingDurability(ItemStack const& stack) {
    if (stack.isNull()) return -1;
    Item const* item = stack.getDescriptor().getItem();
    if (!item) return -1;
    short const maxDamage = item->getMaxDamage();
    if (maxDamage <= 0) return -1;
    return static_cast<int>(maxDamage) - static_cast<int>(stack.getDamageValue());
}

[[nodiscard]] std::string describeItemBrief(ItemStack const& stack) {
    if (stack.isNull()) return "空";
    int const remaining = remainingDurability(stack);
    if (remaining >= 0) return fmt::format("{}（剩余耐久 {}）", stack.getTypeName(), remaining);
    return fmt::format("{}×{}", stack.getTypeName(), stack.mCount);
}

[[nodiscard]] std::string describeSnapshot(Snapshot const& s) {
    if (s.remaining >= 0) return fmt::format("{}（剩余耐久 {}）", s.name, s.remaining);
    return fmt::format("{}×{}", s.name, s.count);
}

void remember(Snapshot& snap, int slot, ItemStack const& stack) {
    snap.valid     = true;
    snap.attempted = false;
    snap.attempts  = 0;
    snap.slot      = slot;
    snap.name      = stack.getTypeName();
    snap.aux       = stack.getDamageValue();
    snap.count     = stack.mCount;
    snap.remaining = remainingDurability(stack);
}

// 丢弃跟踪状态（没有使用事件 / 拿不到同款时用）
void discard(Snapshot& snap) { snap = {}; }

// ------------------------------------------------------------
//  找同款候选（快捷栏 0..8 + 背包 9..35；跳过 excludeSlot）
// ------------------------------------------------------------
// 候选槽能否用来补 want：
//   · want 是有耐久的物品（工具/武器…）→ 只要"同类型且还剩耐久"（好坏由评分挑）；
//   · want 是无耐久的（方块/消耗品）→ 类型 + 数据值一致，且候选本身不是有耐久的物品。
[[nodiscard]] bool isUsableReplacement(ItemStack const& stack, Snapshot const& want) {
    if (stack.isNull() || stack.getTypeName() != want.name) return false;
    if (want.remaining >= 0) return remainingDurability(stack) > 0;
    if (isDamageable(stack)) return false;
    return stack.getDamageValue() == want.aux;
}

// 候选评分（越大越好；<0 = 不可用）：有耐久的挑剩余耐久最多，其余挑数量最多
[[nodiscard]] int replacementScore(ItemStack const& stack, Snapshot const& want) {
    if (!isUsableReplacement(stack, want)) return -1;
    return want.remaining >= 0 ? remainingDurability(stack) : stack.mCount;
}

// 返回评分最高的同款槽位（找不到 -1）
[[nodiscard]] int findBestSource(Player& player, Snapshot const& want, int excludeSlot) {
    auto& inv      = player.getInventory();
    int   bestSlot = -1;
    int   bestKey  = -1;
    for (int slot = 0; slot < kInventorySize; ++slot) {
        if (slot == excludeSlot) continue;
        int const key = replacementScore(inv.getItem(slot), want);
        if (key > bestKey) {
            bestKey  = key;
            bestSlot = slot;
        }
    }
    return bestSlot;
}

// ------------------------------------------------------------
//  容器枚举（LegacySetItemSlots 用）
// ------------------------------------------------------------
[[nodiscard]] ContainerEnumName containerEnumOf(ContainerID id) {
    switch (id) {
    case ContainerID::Offhand:
        return ContainerEnumName::OffhandContainer;
    case ContainerID::Armor:
        return ContainerEnumName::ArmorContainer;
    default:
        return ContainerEnumName::CombinedHotbarAndInventoryContainer;
    }
}

// 本地写回某个槽。
// ★ 副手**不写**：本地构造的 ItemStack 没有合法的物品网络 id，写进副手会变成
//   "能用但取不出来"的幽灵物品（实测）；副手内容交给服务端同步。
void writeLocalSlot(Player& player, ContainerID container, int slot, ItemStack const& stack) {
    if (container == ContainerID::Offhand) return;
    player.getInventory().setItem(slot, stack);
}

// ------------------------------------------------------------
//  ★★ "等这次使用处理完再补货"（2026-09-25 实测后的修复）★★
// ------------------------------------------------------------
//  现象（实测 20 次交易 100% 相关，零例外）：
//    · 我们的交易包**在"这一次使用所在的游戏 tick 还没走完"之前发出去** → 服务端整笔拒绝
//      （回发把目标槽按原样送回来 = 客户端把手上的物品回滚，"投掷丢不出来"）；
//    · 交易包在客户端把这次使用处理完**之后**再发 → 一律接受。
//  原因：玩家的"使用"要随 `PlayerAuthInputPacket` 在**那个游戏 tick 末尾**才发出去，
//        而客户端对同一个点击的处理会跨到下一个 tick（trace 里就是那条晚 ~52ms 的第二次
//        `useItem` —— 它不是玩家的第二次点击，是同一个点击的后续处理）。
//        我们的交易若抢在前面单发，服务端先收到它，此时它那一格还是原物品 →
//        交易里"目标槽当前应为空"对不上 → 整笔拒绝。
//
//  修复方式（注意与"只延迟发包"的区别）：
//    整次补货（**本地预测写 + 发包）一起**延后到"手空了之后再过 autoRestockSettleMs"，
//    而不是"本地先写、包晚点发" —— 后者试过：本地那份预测会在等待期间被服务端/客户端
//    的状态同步冲掉，而交易又还没发出去，结果**补货直接不生效**（实测反馈）。
//    保持"写 + 发包"在同一时刻成对发生（与之前能稳定补货的版本完全同一条路径），
//    只是整体晚 settle 毫秒。副作用：用掉物品后手会空 settle 毫秒（药水感觉不到；
//    方块/工具若恰好在这段时间内又点一次会白点一次 —— 与之前"交易被拒"的代价同量级）。
//    想立刻补把 autoRestockSettleMs 设为 0 即可。
// ------------------------------------------------------------

// "手刚变空"的时刻（用来做沉降等待）；0 = 现在不是空的
int64_t g_mainEmptySinceUs{};
int64_t g_offEmptySinceUs{};

// 沉降时长（毫秒 → 微秒）；夹在 0 ~ 2000ms
int64_t settleUs() {
    int ms = StipulerooConfig::get().autoRestockSettleMs;
    if (ms < 0) ms = 0;
    if (ms > 2000) ms = 2000;
    return static_cast<int64_t>(ms) * 1000;
}

// 同一次耗尽里的"重试冷却"：>= 沉降时长，且至少 180ms。
// ★ 为什么必须能重试（2026-09-25 高频实测）：
//   高频投掷（10~20 次/秒）时，补进来的那一件会在**一个 tick 内**就被丢出去 ——
//   我们的 50ms 轮询**根本没机会看到"手上有货"**，于是"每个耗尽周期只试一次"的闩锁
//   永远不再解除 → 手一直空着、再也不补货（实测手空置 3.4 秒直到服务端自己推来物品）。
//   所以：只要手还是空的、同款还在，就按冷却节奏继续尝试。
int64_t retryIntervalUs() {
    int64_t const s = settleUs();
    return s > 180'000 ? s : 180'000;
}

// 发一次"两槽互换"的 legacy 背包交易（结构照抄 AutoElytra 的换装）。
// 本地预测写与发包在这里**成对**完成（顺序：先发包、再本地写，与之前一致）。
bool sendSwap(
    Player&          player,
    ContainerID      srcContainer,
    int              srcSlot,
    ItemStack const& srcNow, // 源槽当前内容（会被换走）
    ContainerID      dstContainer,
    int              dstSlot,
    ItemStack const& dstNow  // 目标槽当前内容（会被换到源槽）
) {
    auto client = ll::service::getClientInstance();
    if (!client) return false;

    InventoryTransaction invTx;
    InventorySource const srcSource{
        InventorySourceType::ContainerInventory,
        srcContainer,
        InventorySource::InventorySourceFlags::NoFlag
    };
    InventorySource const dstSource{
        InventorySourceType::ContainerInventory,
        dstContainer,
        InventorySource::InventorySourceFlags::NoFlag
    };
    // 两条动作互为交换：源槽 srcNow → dstNow；目标槽 dstNow → srcNow
    invTx.addAction(InventoryAction{srcSource, static_cast<uint>(srcSlot), srcNow, dstNow});
    invTx.addAction(InventoryAction{dstSource, static_cast<uint>(dstSlot), dstNow, srcNow});

    // 26.51: fromType(Type) 单参重载已移除，改为 fromType(Type, InventoryTransaction const&)
    auto transaction =
        ComplexInventoryTransaction::fromType(ComplexInventoryTransaction::Type::NormalTransaction, invTx);
    if (!transaction) {
        SROO_WARN("AutoRestock: ComplexInventoryTransaction::fromType 返回空，补货未发送");
        return false;
    }

    InventoryTransactionPacket packet{InventoryTransactionPacketPayload{std::move(transaction), true}};

    // 登记本次交易改动的槽位（协议字段 LegacySetItemSlots）= 请服务端把这些槽**回发**给我。
    //
    // ★ 结论（2026-09-25 实测）：两个槽**都要**请求回发。曾经试过"只请求没本地写的槽（副手）"，
    //   结果"连续投掷喷溅药水卡手"**更严重** —— 服务端的权威回发既是"让这份物品在客户端各
    //   子系统里变成可用状态"的关键、也是**交易被拒绝时客户端能自动回滚**的唯一来源
    //   （实测：拒绝时正是靠它把手上那一格按原样送回来，物品不会丢）。因此两个槽都登记。
    LegacySetSlot srcSet{};
    srcSet.mContainerEnum = containerEnumOf(srcContainer);
    srcSet.mSlots.get().push_back(static_cast<uchar>(srcSlot));
    packet.mLegacySetItemSlots.get().push_back(srcSet);

    LegacySetSlot dstSet{};
    dstSet.mContainerEnum = containerEnumOf(dstContainer);
    dstSet.mSlots.get().push_back(static_cast<uchar>(dstSlot));
    packet.mLegacySetItemSlots.get().push_back(dstSet);

    client->getPacketSender().sendToServer(packet);

    // 本地预测：ContainerID::Inventory 两侧都先写好；副手由 writeLocalSlot 内部跳过，等服务端回发。
    // ★ 必须与上面的发包**同一时刻**成对发生（不能只延迟发包 —— 见文件上方说明）。
    writeLocalSlot(player, dstContainer, dstSlot, srcNow);
    writeLocalSlot(player, srcContainer, srcSlot, dstNow);
    return true;
}

// ------------------------------------------------------------
//  一次补货：把同款"搬"到目标槽（主手 = 当前选中槽；副手 = 副手槽 0）
//  拿不到同款 → 直接丢弃（不排队等待）
// ------------------------------------------------------------
void attemptRestock(Player& player, Snapshot& want, bool offhand) {
    // 同一次耗尽里可以重试（见 retryIntervalUs 的说明）：只做冷却，不再"只试一次"。
    int64_t const now = nowUs();
    if (want.attempted && (now - want.lastTryUs) < retryIntervalUs()) return; // 冷却中
    want.attempted = true;
    want.lastTryUs = now;
    ++want.attempts;

    if (player.getPlayerGameType() == GameType::Creative) {
        discard(want);
        return;
    }

    int const targetSlot = offhand ? 0 : player.getSelectedItemSlot();
    // 副手补货时排除当前选中槽（别把手上正在用的东西搬走）；主手补货时排除目标槽本身
    int const exclude = offhand ? player.getSelectedItemSlot() : targetSlot;

    int const srcSlot = findBestSource(player, want, exclude);
    if (srcSlot < 0) {
        SROO_DEBUG(
            "AutoRestock: {} {} 已被用掉，背包/快捷栏里没有同款 → 丢弃这次补货",
            offhand ? "副手" : "主手",
            describeSnapshot(want)
        );
        discard(want); // ★ 不储存：之后就算拿到同款也不会自动补
        return;
    }

    auto&     inv       = player.getInventory();
    ItemStack srcCopy{inv.getItem(srcSlot)};
    ItemStack targetNow = offhand ? ItemStack{player.getOffhandSlot()} : ItemStack{inv.getItem(targetSlot)};

    // 发一次"两槽互换"（本地预测写在同一时刻成对完成）
    if (!sendSwap(
            player,
            ContainerID::Inventory,
            srcSlot,
            srcCopy,
            offhand ? ContainerID::Offhand : ContainerID::Inventory,
            targetSlot,
            targetNow
        )) {
        discard(want);
        return;
    }
    SROO_DEBUG(
        "AutoRestock: {} {} 已被用掉 → 把槽[{}] 的 {} 搬到{}（第 {} 次尝试）",
        offhand ? "副手" : "主手",
        describeSnapshot(want),
        srcSlot,
        describeItemBrief(srcCopy),
        offhand ? "副手" : fmt::format("手上槽[{}]", targetSlot),
        want.attempts
    );
}

// ------------------------------------------------------------
//  使用事件钩子（白名单）：只在这些入口打时间戳，行为完全交给原版
// ------------------------------------------------------------
LL_TYPE_INSTANCE_HOOK(
    RestockBuildBlockHook,
    ll::memory::HookPriority::Normal,
    GameMode,
    &GameMode::$buildBlock,
    bool,
    BlockPos const& pos,
    uchar           face,
    HandSlot        handSlot,
    bool            isSimTick
) {
    Stipuleroo::NotifyItemUsed(handSlot == HandSlot::Offhand);
    return origin(pos, face, handSlot, isSimTick);
}

// "纯 use"物品（吃/喝/投掷/抛竿/蓄力…）：AutoMouse 是直接调 baseUseItem 的，必须单独挂。
// 注意：baseUseItem 是**非虚** MCAPI 函数（没有 $thunk），所以这里不加 $ 前缀。
LL_TYPE_INSTANCE_HOOK(
    RestockBaseUseItemHook,
    ll::memory::HookPriority::Normal,
    GameMode,
    &GameMode::baseUseItem,
    bool,
    ItemStack const& item,
    HandSlot         handSlot
) {
    Stipuleroo::NotifyItemUsed(handSlot == HandSlot::Offhand);
    return origin(item, handSlot);
}

// 不死图腾被消耗（死亡保护）——与界面是否打开无关，所以"开着背包/物品栏时图腾触发"也能补货。
//
// ★ 关键：图腾可能拿在**主手**、也可能在**副手**（原版还会去背包里搜），所以要按
//   "现在哪只手真的拿着图腾"来打标记 —— 早期版本无条件标成副手，导致
//   "物品栏开着时主手图腾触发"不补货（用户实测反馈）。
//   两只手都拿着就都标：原版只会消耗其中一个，多标一次无害（另一只手没空就不会触发补货）。
LL_TYPE_INSTANCE_HOOK(
    RestockConsumeTotemHook,
    ll::memory::HookPriority::Normal,
    Player,
    &Player::$consumeTotem,
    bool
) {
    auto* pl = reinterpret_cast<Player*>(this); // 实例 hook 的 this 就是 Player*
    if (g_AutoRestockEnabled) {
        bool const mainHoldsTotem = isTotem(pl->getSelectedItem());
        bool const offHoldsTotem  = isTotem(pl->getOffhandSlot());
        // 在 origin 之前标记：原版可能在这个函数里、也可能在调用方把图腾取走
        if (mainHoldsTotem) Stipuleroo::NotifyItemUsed(/*offhand=*/false);
        if (offHoldsTotem) Stipuleroo::NotifyItemUsed(/*offhand=*/true);
    }
    return origin();
}

// ------------------------------------------------------------
//  背包槽写入钩子：拿到"选中槽刚刚变空"的**精确时刻**
// ------------------------------------------------------------
//  为什么需要它（2026-09-25 高频实测）：
//    补货检查是 50ms 轮询，而高频投掷时"补进来 → 被丢出去"可能整个发生在两个轮询之间，
//    于是"这一格刚变空的时刻"会一直是**很旧的值** → 沉降判断失真 → 有时发得太早被服务端拒绝
//    （表现为偶尔不补货）。这个钩子在每次槽位写入时打时间戳，精度是调用瞬间。
LL_TYPE_INSTANCE_HOOK(
    RestockSlotWriteHook,
    ll::memory::HookPriority::Normal,
    Inventory,
    &Inventory::$setItem,
    void,
    int              slot,
    ItemStack const& item
) {
    origin(slot, item);

    // 记录"本地玩家的选中槽刚变空/刚被填上"的精确时刻
    auto* inv    = reinterpret_cast<Inventory*>(this);
    auto  client = ll::service::getClientInstance();
    auto* player = client ? client->getLocalPlayer() : nullptr;
    if (!player) return;
    if (inv != std::addressof(player->getInventory())) return;
    int const sel = player->getSelectedItemSlot();
    if (slot != sel) return;
    g_mainEmptySinceUs = item.isNull() ? nowUs() : 0;
}

struct AutoRestockHooks {
    ll::memory::HookRegistrar<
        RestockBuildBlockHook,
        RestockBaseUseItemHook,
        RestockConsumeTotemHook,
        RestockSlotWriteHook>
        r;
};
std::unique_ptr<AutoRestockHooks> g_restockHooks;

} // namespace

// ============================================================
//  对外接口
// ============================================================
namespace Stipuleroo {

// 由各"使用物品"的钩子调用（FreeCamera 的 GameMode 钩子 + 本文件自己的三个）
void NotifyItemUsed(bool offhand) {
    if (!g_AutoRestockEnabled) return;
    (offhand ? g_offUsedAtUs : g_mainUsedAtUs).store(nowUs(), std::memory_order_relaxed);
}

void autoRestockHook(bool enable) {
    if (enable) {
        if (!g_restockHooks) {
            g_restockHooks = std::make_unique<AutoRestockHooks>();
            SROO_DEBUG("AutoRestock: hooks installed (buildBlock / baseUseItem / consumeTotem / slotWrite)");
        }
    } else {
        g_restockHooks.reset();
    }
}

void tickAutoRestock() {
    if (!g_AutoRestockEnabled) return;

    auto client = ll::service::getClientInstance();
    if (!client) return;
    auto* player = client->getLocalPlayer();
    if (!player) return;

    auto&     inv    = player->getInventory();
    int const sel    = player->getSelectedItemSlot();
    int64_t   now    = nowUs();
    int64_t   mainAt = g_mainUsedAtUs.load(std::memory_order_relaxed);
    int64_t   offAt  = g_offUsedAtUs.load(std::memory_order_relaxed);
    // 是否打开着界面（背包/箱子/聊天/表单…）。它不决定"补不补"，只决定**判据**：
    //   · HUD（没开界面）：手上空了就补 —— 用掉、丢出（Q/Ctrl+Q）都算"东西没了，再给我一个"；
    //   · 界面打开：只有真正的"使用/消耗"事件才补（例如开着背包时图腾触发），
    //     手动拖到别的槽 / 丢出 / 丢进箱子 / 拿去合成都**不补**。
    bool const uiOpen = client->getScreenName() != "hud_screen";

    // ---- 主手：当前选中的快捷栏槽 ----
    ItemStack const& mainNow = inv.getItem(sel);
    if (mainNow.isNull()) {
        if (g_mainEmptySinceUs == 0) g_mainEmptySinceUs = now; // 记下"刚变空"的时刻
        // ★ 沉降等待：这次"使用"客户端要跨到下一个 tick 才处理完、才随包发出去；
        //   我们的交易抢在前面发会被服务端整笔拒绝（见文件上方说明）。等它过去再补。
        // ★ 注意这里**不能**再判断 g_lastMain.attempted —— 冷却与重试全交给 attemptRestock
        //   （曾经漏改这里：第一次尝试后 attempted 恒为 true，调用处就再也不叫它了 →
        //    高频丢东西时补货"卡死"1.9 秒直到服务端自己推来物品；见实测记录）。
        bool const settled = (now - g_mainEmptySinceUs) >= settleUs();
        if (g_lastMain.valid && g_lastMain.slot == sel && settled) {
            bool const used = mainAt != 0 && now - mainAt <= kUseWindowUs;
            if (!uiOpen) {
                attemptRestock(*player, g_lastMain, /*offhand=*/false); // HUD：空了就补（含丢出）
            } else if (used) {
                attemptRestock(*player, g_lastMain, /*offhand=*/false); // 界面里但确实是"用掉"的
            } else {
                SROO_DEBUG(
                    "AutoRestock: 界面打开时主手 {} 被手动移走/丢出 → 不补货",
                    describeSnapshot(g_lastMain)
                );
                discard(g_lastMain);
            }
        }
    } else {
        g_mainEmptySinceUs = 0;
        remember(g_lastMain, sel, mainNow);
    }

    // ---- 副手 ----
    ItemStack const& offNow = player->getOffhandSlot();
    if (offNow.isNull()) {
        if (g_offEmptySinceUs == 0) g_offEmptySinceUs = now;
        bool const settled = (now - g_offEmptySinceUs) >= settleUs();
        if (g_lastOff.valid && settled) {
            bool const consumed = offAt != 0 && now - offAt <= kUseWindowUs;
            if (!uiOpen) {
                attemptRestock(*player, g_lastOff, /*offhand=*/true);
            } else if (consumed) {
                attemptRestock(*player, g_lastOff, /*offhand=*/true);
            } else {
                SROO_DEBUG(
                    "AutoRestock: 界面打开时副手 {} 被手动移走/丢出 → 不补货",
                    describeSnapshot(g_lastOff)
                );
                discard(g_lastOff);
            }
        }
    } else {
        g_offEmptySinceUs = 0;
        remember(g_lastOff, -1, offNow);
    }
}

void SetAutoRestockEnabled(bool enabled) {
    g_AutoRestockEnabled = enabled;
    ForceStopAutoRestock();
}

void ForceStopAutoRestock() {
    g_mainEmptySinceUs = 0;
    g_offEmptySinceUs  = 0;
    discard(g_lastMain);
    discard(g_lastOff);
}

} // namespace Stipuleroo

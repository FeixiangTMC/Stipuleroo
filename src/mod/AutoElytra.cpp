// ============================================================
//  Stipuleroo —— 鞘翅自动切换（/ae）
//
//  触发条件（**正向触发**，按用户要求改成"空中二段跳 = 想滑翔"）：
//    * 客户端每 tick 发的 PlayerAuthInputPacket 里带着输入标志
//      （`InputData::StartJumping` = 按下跳跃的边沿、`Jumping`/`JumpPressedRaw` = 按住）；
//    * 当"按下跳跃"发生在**空中**、且未滑翔/未能力飞行/未骑乘/不在水里时，
//      认为玩家想滑翔 → 立刻把胸甲槽换成耐久最好的鞘翅；
//    * 落地（滑翔结束）后把原胸甲换回。
//  这样原地起跳（按键时在地面）与创造模式飞行（isFlying）都不会误触发，
//  也不需要"必须下落多少格"这种排除式条件。
//
//  ⚠ 安全模型：**滑翔中绝不换装** —— 换掉正在使用的鞘翅会当帧清掉滑翔状态 = 高空坠落。
//
//  ⚠ 换装通道与本地预测、交易细节见下方 sendArmorSwap 的注释。
// ============================================================
#include "Global.h"

#include "Config.h"

#include "ll/api/memory/Hook.h"
#include "ll/api/service/Bedrock.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/deps/shared_types/legacy/actor/ArmorSlot.h"
#include "mc/network/LoopbackPacketSender.h"
#include "mc/network/MinecraftPacketIds.h"
#include "mc/network/Packet.h"
#include "mc/network/PacketSender.h"
#include "mc/network/packet/InventoryTransactionPacket.h"
#include "mc/network/packet/InventoryTransactionPacketPayload.h"
#include "mc/network/packet/LegacySetSlot.h"
#include "mc/network/packet/PlayerAuthInputPacket.h"
#include "mc/world/ContainerID.h"
#include "mc/world/actor/player/Inventory.h"
#include "mc/world/containers/ContainerEnumName.h"
#include "mc/world/inventory/network/ItemStackNetManagerBase.h"
#include "mc/world/inventory/transaction/ComplexInventoryTransaction.h"
#include "mc/world/inventory/transaction/InventoryAction.h"
#include "mc/world/inventory/transaction/InventorySource.h"
#include "mc/world/inventory/transaction/InventorySourceType.h"
#include "mc/world/inventory/transaction/InventoryTransaction.h"
// 26.51 起这里按值构造 InventoryTransaction（fromType 需要传入交易内容），
// 其成员含 std::vector<InventoryTransactionItemGroup> → 必须让该类型完整
#include "mc/world/inventory/transaction/InventoryTransactionItemGroup.h"
#include "mc/world/item/Item.h"
#include "mc/world/item/ItemDescriptor.h"
#include "mc/world/item/ItemStack.h"

#include <chrono>
#include <memory>
#include <string>

// 功能总开关（/ae 与退出世界复位用；全局变量风格与其它功能一致）
bool g_AutoElytraEnabled = false;

namespace {

using Clock = std::chrono::steady_clock;

constexpr int   kInventorySize = 36;  // 0..35  快捷栏(0-8) + 背包(9-35)
constexpr uchar kChestSlot     = 1;   // SharedTypes::Legacy::ArmorSlot::Torso

constexpr std::uint64_t kSwapRetryMs       = 600;  // 未落实时的重试间隔（重试前按当前状态重新决策）
constexpr std::uint64_t kMinSwapIntervalMs = 250;  // 两次换装之间的最小间隔（只防手抖，不影响手感）
constexpr int           kMaxSwapRetries    = 1;    // 只重试一次：legacy 交易在服务端是"照做"的，
                                                   // 重放过期交易会把交换做回去 → 空中反复横跳
constexpr std::uint64_t kMinSwapInToBackMs = 700;  // 换入后至少隔这么久才允许换回（防原地反复）
constexpr int           kMaxSwapBackMisses = 20;   // 找不到可换回的胸甲时，多少次后放弃
constexpr std::uint64_t kGiveUpMs          = 2000; // 放弃后静默时长
constexpr std::uint64_t kGlideAttemptMs    = 500;  // "空中二段跳"信号的保鲜期

enum class Purpose { None, SwapIn, SwapBack };

Purpose           g_pending      = Purpose::None;
int               g_pendingSlot  = -1;     // 本次交易涉及的另一侧（背包内）槽位
ItemStack         g_pendingWant{};         // SwapIn: 期望换上的鞘翅 / SwapBack: 期望换上的胸甲
int               g_retryCount   = 0;
Clock::time_point g_nextAttemptAt{};
Clock::time_point g_silentUntil{};
Clock::time_point g_lastSwapInAt{};

// ---- 输入触发（空中二段跳 = 想滑翔）----
Clock::time_point g_glideAttemptAt{};      // 最近一次"空中按下跳跃"的时刻（由下面的包钩子写入）
bool              g_prevJumpHeld{};        // 上一包的跳跃按住状态（用于取上升沿）
bool              g_prevPacketAirborne{}; // 上一包时玩家是否已在空中（区分地面起跳/空中二段跳）
bool              g_prevPacketGliding{};  // 上一包时玩家是否在滑翔（用于识别"按跳跃取消滑翔"）
bool              g_swapInFromGlide{}; // 本次换入是"空中跳跃"触发的（用于换好后补一次起飞尝试）

ItemStack g_savedChest{};      // 换鞘翅之前的原胸甲（换回用）
int       g_homeSlot   = -1;   // 胸甲当前所在的背包槽（= 当年鞘翅所在的槽），换回时优先用它
bool      g_haveSaved  = false;
int       g_swapBackMisses = 0; // 连续多少次没找到可换回的胸甲（停止刷日志/放弃用）

void trySwapIn(Player& player, ItemStack const& chest);  // 前置声明（handlePending 里重试要用）
void trySwapBack(Player& player, ItemStack const& chest);

// 现在是否可以立刻换装（灵魂出窍 / 静默期 / 已有交易在飞 / 节流中都不行）
// 注意：**不限制客户端界面** —— 用户要求"打开任何客户端界面都不要阻止换装"。
[[nodiscard]] bool canSwapNow(Clock::time_point now) {
    if (g_FreeCamEnabled) return false;
    if (now < g_silentUntil) return false;
    if (g_pending != Purpose::None) return false;
    if (now < g_nextAttemptAt) return false;
    return true;
}

// ============================================================
//  输入触发：从客户端发出的 PlayerAuthInputPacket 里读"跳跃输入"
// ============================================================
// 26.40 的输入标志是一个 bitset<66>（`PlayerAuthInputPacketPayload::mInputData`），
// 其中 StartJumping(31) 是"按下跳跃"的边沿、Jumping(6) 是按住、JumpPressedRaw(60) 是原始按下。
// 26.51 换成了 `Bedrock::EnumSet<InputData, 66>`（成员 `contains(flag)`，不再有 bitset 的 `test(idx)`）。
// 只有"按下跳跃"发生在**空中**（未落地、未滑翔、未能力飞行、未骑乘）时，才认为玩家想滑翔。
// 注：必须走函数模板 —— 非模板里的 `if constexpr` 丢弃分支同样会被完整编译。
template <class Bits, class Flag>
bool inputBit(Bits const& bits, Flag f) {
    if constexpr (requires { bits.contains(f); }) {
        return bits.contains(f); // 26.51: Bedrock::EnumSet
    } else {
        return bits.test(static_cast<size_t>(f)); // 26.40: std::bitset
    }
}

LL_TYPE_INSTANCE_HOOK(
    AutoElytraInputHook,
    ll::memory::HookPriority::Normal,
    LoopbackPacketSender,
    &LoopbackPacketSender::$send,
    void,
    Packet& packet
) {
    if (packet.getId() == MinecraftPacketIds::PlayerAuthInputPacket) {
        auto&      auth = static_cast<PlayerAuthInputPacket&>(packet);
        auto const bits = auth.mInputData.get(); // 拷贝，别持有引用
        using Flag      = PlayerAuthInputPacketPayload::InputData;
        auto const bit  = [&bits](Flag f) { return inputBit(bits, f); };

        bool const startJumping = bit(Flag::StartJumping);
        bool const jumpHeld     = bit(Flag::Jumping) || bit(Flag::JumpPressedRaw);
        bool const pressEdge    = jumpHeld && !g_prevJumpHeld; // StartJumping 万一不置位时的兜底
        g_prevJumpHeld          = jumpHeld;

        auto       client   = ll::service::getClientInstance();
        auto*      player   = client ? client->getLocalPlayer() : nullptr;
        bool const onGround = player && player->isOnGround();
        bool const glidingNow = player && player->isGliding();
        // 上一次处理这个包时玩家是否已经在空中 / 是否在滑翔 —— 用来区分三种"按跳跃"的语义：
        //   * 地面起跳（上一包还在地上）      → 不是滑翔意图
        //   * 空中按跳跃（上一包已离地、且当时没滑翔）→ 想滑翔 ✅
        //   * 滑翔中按跳跃（上一包就在滑翔）  → 取消滑翔 ❌（否则会刚换回胸甲又立刻换回鞘翅）
        bool const wasAirborneInPrevPacket = g_prevPacketAirborne;
        bool const wasGlidingInPrevPacket  = g_prevPacketGliding;
        bool const stopGlidingFlag         = bit(Flag::StopGliding);
        if (player) {
            g_prevPacketAirborne = !onGround;
            g_prevPacketGliding  = glidingNow;
        }

        if (g_AutoElytraEnabled && player && (startJumping || pressEdge)) {
            if (wasGlidingInPrevPacket || glidingNow || stopGlidingFlag) {
                SROO_DEBUG(
                    "AutoElytra/Input: 这次跳跃是**取消滑翔**（StopGliding={} 上一包在滑翔={} 当前在滑翔={}），不换装",
                    stopGlidingFlag,
                    wasGlidingInPrevPacket,
                    glidingNow
                );
                origin(packet);
                return;
            }
            // 判据：**上一包时人就已经在空中**（因此这次按键是空中按的，不是地面起跳那一下）；
            //       当前不在空中落地状态、未滑翔、未能力飞行、未骑乘、不在水里。
            // 早期用 `mPosDelta.y < 0`（必须正在下落）来区分，会漏掉"在最高点附近按的第二下"
            //（那时速度≈0 甚至还在上升）→ 这就是"有时候空中跳跃没换装"的原因。
            if (wasAirborneInPrevPacket && !onGround && !player->isGliding() && !player->isFlying()
                && player->getVehicle() == nullptr && !player->isInWater()) {
                auto const now   = Clock::now();
                g_glideAttemptAt = now; // 记录意图（万一此刻忙，由 tick 兜底）
                bool swapped     = false;
                if (canSwapNow(now)) {
                    // ★ 关键：在 `origin(packet)` **之前**完成换装 —— 我们的交换交易先发出去，
                    //   服务端按顺序处理（先换装、再处理这一包的跳跃/滑翔意图），
                    //   于是"这一次跳跃"就能直接起飞，不必再按第二次。
                    //   与 AutoTool「切换工具必须赶在挖掘动作之前」是同一个套路。
                    ItemStack const chestCopy{player->getArmor(SharedTypes::Legacy::ArmorSlot::Torso)};
                    trySwapIn(*player, chestCopy);
                    swapped = (g_pending == Purpose::SwapIn);
                }
                if (swapped) {
                    g_swapInFromGlide = true;
                    g_glideAttemptAt  = Clock::time_point{}; // 已经在钩子里换好了，tick 不用再兜底
                    SROO_DEBUG("AutoElytra/Input: 已在 origin 之前完成换装（本次跳跃即应能起飞）");
                } else {
                    SROO_DEBUG(
                        "AutoElytra/Input: 空中按下跳跃 → 记为滑翔意图（StartJumping={} 边沿={}）",
                        startJumping,
                        pressEdge
                    );
                }
            }
        }
    }
    origin(packet);
}

// ------------------------------------------------------------
//  基础判定
// ------------------------------------------------------------

[[nodiscard]] bool isElytra(ItemStack const& stack) {
    return !stack.isNull() && Item::isElytra(stack.getDescriptor());
}

// 剩余耐久；无耐久概念（无 maxDamage，如基岩版某些自定义物品）返回 -1
[[nodiscard]] int remainingDurability(ItemStack const& stack) {
    if (stack.isNull()) return -1;
    Item const* item = stack.getDescriptor().getItem(); // ItemDescriptor::getItem() → Item const*
    if (!item) return -1;
    short const maxDamage = item->getMaxDamage();
    if (maxDamage <= 0) return -1;
    return static_cast<int>(maxDamage) - static_cast<int>(stack.getDamageValue());
}

// 物品"同款同损耗"判定（鞘翅/胸甲都不带特殊 NBT 时够用）
[[nodiscard]] bool sameItemAndDamage(ItemStack const& a, ItemStack const& b) {
    return !a.isNull() && !b.isNull() && a.getTypeName() == b.getTypeName()
        && a.getDamageValue() == b.getDamageValue();
}

[[nodiscard]] std::string describe(ItemStack const& stack) {
    if (stack.isNull()) return "空";
    int const remaining = remainingDurability(stack);
    if (remaining < 0) return stack.getTypeName();
    return fmt::format("{}（剩余耐久 {}）", stack.getTypeName(), remaining);
}

// 背包内剩余耐久最多的鞘翅槽位（找不到返回 -1）
[[nodiscard]] int findBestElytraSlot(Player& player, int& remainingOut) {
    auto& inv           = player.getInventory();
    int   bestSlot      = -1;
    int   bestRemaining = -1;
    for (int slot = 0; slot < kInventorySize; ++slot) {
        ItemStack const& stack = inv.getItem(slot);
        if (!isElytra(stack)) continue;
        int const remaining = remainingDurability(stack);
        if (remaining < 0) continue; // 无耐久数据，跳过（无法比较优劣）
        if (remaining > bestRemaining) {
            bestRemaining = remaining;
            bestSlot      = slot;
        }
    }
    remainingOut = bestRemaining;
    return bestSlot;
}

// 在背包里找与目标"同款同损耗"的物品所在槽位（找不到返回 -1）
[[nodiscard]] int findSlotMatching(Player& player, ItemStack const& want) {
    auto& inv = player.getInventory();
    for (int slot = 0; slot < kInventorySize; ++slot) {
        if (sameItemAndDamage(inv.getItem(slot), want)) return slot;
    }
    return -1;
}

// ------------------------------------------------------------
//  交易发送（护甲槽 ↔ 背包槽 互换）
// ------------------------------------------------------------
// 实测结论（26.40 + 该服务端）：
//   * 服务端**会**照做我们的 legacy 交易（胸甲槽换成鞘翅、能滑翔）；
//   * 但**不会**把"背包那一侧"的权威内容回发（即使包里登记了 LegacySetItemSlots，
//     下一 tick 读该槽仍是旧物品）→ 客户端那一格显示成鞘翅、且因物品网络 id 对不上而点不动。
//   因此这里必须**自己做本地预测**：改本地容器 + 发包，两端内容才能一致。
//   （走 Player::mTransactionManager.addAction 实测不会本地应用，故弃用。）
void sendArmorSwap(Player& player, int invSlot, ItemStack const& invItem, ItemStack const& chestItem) {
    auto client = ll::service::getClientInstance();
    if (!client) return;

    // 26.51: ComplexInventoryTransaction::fromType(Type) 单参重载已被移除，
    //        只剩 fromType(Type, InventoryTransaction const&) —— 先把交易内容建好再交给它。
    //        （该两参重载 26.40 也存在，所以这段写法两个版本通用。）
    InventoryTransaction invTx;

    InventorySource const armorSource{
        InventorySourceType::ContainerInventory,
        ContainerID::Armor,
        InventorySource::InventorySourceFlags::NoFlag
    };
    InventorySource const backpackSource{
        InventorySourceType::ContainerInventory,
        ContainerID::Inventory,
        InventorySource::InventorySourceFlags::NoFlag
    };

    // 两条动作互为交换：胸甲槽 chest → invItem，背包槽 invItem → chest
    invTx.addAction(InventoryAction{armorSource, static_cast<uint>(kChestSlot), chestItem, invItem});
    invTx.addAction(InventoryAction{backpackSource, static_cast<uint>(invSlot), invItem, chestItem});

    auto transaction =
        ComplexInventoryTransaction::fromType(ComplexInventoryTransaction::Type::NormalTransaction, invTx);
    if (!transaction) {
        SROO_WARN("AutoElytra: ComplexInventoryTransaction::fromType 返回空，交换未发送");
        return;
    }

    InventoryTransactionPacket packet{InventoryTransactionPacketPayload{std::move(transaction), true}};

    // 登记"本次交易改动的槽位"（协议字段 LegacySetItemSlots）：请服务端把这两个槽回发。
    LegacySetSlot armorSet{};
    armorSet.mContainerEnum = ContainerEnumName::ArmorContainer;
    armorSet.mSlots.get().push_back(static_cast<uchar>(kChestSlot));
    packet.mLegacySetItemSlots.get().push_back(armorSet);

    LegacySetSlot bagSet{};
    // 玩家背包用"快捷栏+背包"合并容器（槽位空间 0..35，与交易里的 ContainerID::Inventory 一致）
    bagSet.mContainerEnum = ContainerEnumName::CombinedHotbarAndInventoryContainer;
    bagSet.mSlots.get().push_back(static_cast<uchar>(invSlot));
    packet.mLegacySetItemSlots.get().push_back(bagSet);

    // ★ 本地预测：**只写背包那一侧**。
    //   实测规律：本地直写容器会产生"幽灵物品"（网络 id 与账本不符 → 不能滑翔 / 鼠标点不动），
    //   而服务端对**护甲槽**有 actor data 同步、对**背包槽**没有：
    //     * 只发包              → 护甲槽正常（服务端同步）、背包槽幽灵 ；
    //     * 只本地写背包槽      → 背包槽正常、护甲槽仍由服务端同步 ✅（当前做法）
    //     * 两边都本地写        → 背包槽正常、护甲槽变幽灵（不能滑翔、点不动）❌
    //   所以：护甲槽交给服务端，只有背包槽需要我们自己预测。
    player.getInventory().setItem(invSlot, chestItem);

    client->getPacketSender().sendToServer(packet);

    SROO_DEBUG(
        "AutoElytra: 已发送交换交易 胸甲槽[{}] <-> 背包槽[{}]；本地已写入背包槽={}（护甲槽等服务端同步）",
        describe(chestItem),
        invSlot,
        describe(player.getInventory().getItem(invSlot))
    );
}

// ------------------------------------------------------------
//  状态机
// ------------------------------------------------------------

void markSent(Purpose purpose, int invSlot, ItemStack const& want) {
    g_pending      = purpose;
    g_pendingSlot  = invSlot;
    g_pendingWant  = want;
    // 注意：g_homeSlot（原胸甲寄放的槽）只在 trySwapIn 里**首次记录原胸甲**时设置，
    // 不能在这里按 invSlot 覆盖 —— 滑翔中"换更好的鞘翅"时 invSlot 是另一把鞘翅所在的槽，
    // 原胸甲仍在最初那个槽里。
    g_nextAttemptAt = Clock::now() + std::chrono::milliseconds(kMinSwapIntervalMs);
}

void giveUp(std::string const& why) {
    SROO_WARN(
        "AutoElytra: 护甲槽交换未被服务端接受（连续 {} 次：{}）。"
        "该服务端可能不支持护甲槽的 legacy InventoryTransaction —— 请把日志发给作者",
        g_retryCount,
        why
    );
    g_pending      = Purpose::None;
    g_retryCount   = 0;
    g_silentUntil  = Clock::now() + std::chrono::milliseconds(kGiveUpMs);
}

// 交易是否已被服务端落实（以"重新读到的胸甲槽"为唯一判据）
[[nodiscard]] bool swapAchieved(Purpose purpose, ItemStack const& chest) {
    switch (purpose) {
    case Purpose::SwapIn:
        return sameItemAndDamage(chest, g_pendingWant);
    case Purpose::SwapBack:
        return !isElytra(chest) && sameItemAndDamage(chest, g_pendingWant);
    default:
        return true;
    }
}

void handlePending(Player& player, ItemStack const& chest, Clock::time_point now) {
    if (swapAchieved(g_pending, chest)) {
        bool const glideSwap = (g_pending == Purpose::SwapIn) && g_swapInFromGlide;
        // 同时把"另一侧"也打出来，便于判断客户端镜像是否与预期一致
        if (g_pendingSlot >= 0 && g_pendingSlot < kInventorySize) {
            SROO_DEBUG(
                "AutoElytra: 交换成功 → 胸甲槽现在为 {}；背包槽[{}] 现在为 {}",
                describe(chest),
                g_pendingSlot,
                describe(player.getInventory().getItem(g_pendingSlot))
            );
        } else {
            SROO_DEBUG("AutoElytra: 交换成功 → 胸甲槽现在为 {}", describe(chest));
        }
        g_pending    = Purpose::None;
        g_retryCount = 0;

        // 本次换入是"空中二段跳"触发的：那一次按键的滑翔意图很可能已经被消耗掉，
        // 这里补一次起飞尝试（此刻胸甲槽已经是服务端同步过来的真鞘翅，不存在幽灵物品问题）。
        if (glideSwap) {
            g_swapInFromGlide = false;
            if (!player.isGliding() && !player.isOnGround() && !player.isFlying()) {
                bool const started = player.tryStartGliding();
                SROO_DEBUG("AutoElytra: 换装完成后补一次 tryStartGliding() = {}", started);
            }
        }
        return;
    }
    if (now < g_nextAttemptAt) return; // 等本帧/账本稳定，同帧不做任何依赖动作

    // 重试：**不要重放旧交易** —— legacy 交易在服务端是"照做"的，重放一份过期的交换会把
    // 交换又做回去（这就是上一版在空中反复横跳、导致坠落的原因）。改为按当前真实状态重新决策。
    Purpose const purpose = g_pending;
    if (g_retryCount >= kMaxSwapRetries) {
        if (purpose == Purpose::SwapIn) { // 没换上就别再留着"要换回"的账
            g_haveSaved = false;
            g_homeSlot  = -1;
        }
        giveUp(fmt::format("期望胸甲槽变为 {}（当前 {}）", describe(g_pendingWant), describe(chest)));
        return;
    }
    ++g_retryCount;
    g_pending       = Purpose::None; // 让 trySwap* 重新走一遍决策
    g_nextAttemptAt = now + std::chrono::milliseconds(kSwapRetryMs);
    if (purpose == Purpose::SwapIn) {
        trySwapIn(player, chest);
    } else if (purpose == Purpose::SwapBack) {
        trySwapBack(player, chest);
    }
}

// 换入：胸甲槽没有鞘翅 / 鞘翅耐久不足 → 换上背包里最好的鞘翅
void trySwapIn(Player& player, ItemStack const& chestRef) {
    auto& cfg = StipulerooConfig::get();

    int       bestRemaining = -1;
    int const bestSlot      = findBestElytraSlot(player, bestRemaining);
    if (bestSlot < 0) return; // 背包里没有备用鞘翅

    // ★ 必须先做深拷贝：下面会直接写这两个容器，任何指向容器内部的引用都会在写入后失效
    //   （上一版就是因为 invItem 是"背包槽 13 的引用"，写完槽 13 之后它变成了胸甲，
    //     于是 setArmor 拿到的是胸甲、markSent 记录的也是胸甲 → 假成功 → 反复横跳）
    ItemStack const chest{chestRef};
    ItemStack const invItem{player.getInventory().getItem(bestSlot)};

    if (isElytra(chest)) {
        int const current = remainingDurability(chest);
        // 还够用 → 不换；备用不比当前好 → 不换（避免同耐久来回横跳）
        if (current < 0 || current > cfg.autoElytraDurability) return;
        if (bestRemaining <= current) return;
    }
    if (invItem.isNull()) return;

    // 记住原胸甲（只记一次）。**只要原胸甲是护甲就一定换回**（用户要求：不提供"不换回"的开关）；
    // 若原胸甲本身就是一把旧鞘翅则不做记录（免得落地又穿回快坏的鞘翅）。
    if (!g_haveSaved && !isElytra(chest)) {
        g_savedChest = chest;
        g_haveSaved  = !g_savedChest.isNull();
        g_homeSlot   = bestSlot; // 胸甲就寄放在"鞘翅原来所在的那个槽"
    }

    SROO_DEBUG("AutoElytra: 换入鞘翅（胸甲槽 {} → 背包槽 {} {}）", describe(chest), bestSlot, describe(invItem));
    sendArmorSwap(player, bestSlot, invItem, chest);
    markSent(Purpose::SwapIn, bestSlot, invItem);
    g_lastSwapInAt = Clock::now();
}

// 在背包里找"任意一件胸甲"（非鞘翅、且装备槽是胸）—— 找不到原胸甲时的兜底
[[nodiscard]] int findAnyChestplateSlot(Player& player) {
    auto& inv = player.getInventory();
    for (int slot = 0; slot < kInventorySize; ++slot) {
        ItemStack const& stack = inv.getItem(slot);
        if (stack.isNull() || isElytra(stack)) continue;
        if (stack.getArmorSlot() == SharedTypes::Legacy::ArmorSlot::Torso) return slot;
    }
    return -1;
}

// 换回：落地后把原胸甲换回去（用户选择的"总是换回"；原胸甲为空/是旧鞘翅时不脱鞘翅）
void trySwapBack(Player& player, ItemStack const& chestRef) {
    // 深拷贝：下面会直接写容器，引用会在写完后失效
    ItemStack const chest{chestRef};

    if (!g_haveSaved || g_savedChest.isNull()) {
        g_haveSaved = false;
        return;
    }
    if (sameItemAndDamage(chest, g_savedChest)) { // 玩家自己换回来了
        g_haveSaved = false;
        return;
    }
    if (!isElytra(chest)) { // 胸甲槽已经不是我们换上的鞘翅（被换掉/掉了）
        g_haveSaved = false;
        return;
    }

    // 优先用"当年鞘翅所在的槽位"（胸甲就在那儿）：不依赖客户端镜像的可读性，
    // 因为该镜像可能因为历史上的错位而不准（服务端那边的真相才作数）。
    ItemStack  want     = g_savedChest;
    int        slot     = -1;
    bool const fallback = !(g_homeSlot >= 0 && g_homeSlot < kInventorySize);
    if (!fallback) {
        slot = g_homeSlot;
    } else {
        slot = findSlotMatching(player, want);
        if (slot < 0) {
            slot = findAnyChestplateSlot(player);
            if (slot >= 0) want = ItemStack{player.getInventory().getItem(slot)};
        }
    }
    if (slot < 0) {
        ++g_swapBackMisses;
        if (g_swapBackMisses == 1) {
            SROO_DEBUG("AutoElytra: 背包里找不到原胸甲 {}，也没有其它胸甲可换回 —— 本次不换回", describe(g_savedChest));
        }
        if (g_swapBackMisses >= kMaxSwapBackMisses) g_haveSaved = false; // 放弃，停止刷日志
        return;
    }
    g_swapBackMisses = 0;

    ItemStack const bagItem{player.getInventory().getItem(slot)};
    SROO_DEBUG(
        "AutoElytra: 换回胸甲（胸甲槽 {} → 背包槽 {} {}，槽内实际为 {}{}）",
        describe(chest),
        slot,
        describe(want),
        describe(bagItem),
        fallback ? "，原胸甲未找到，用背包里其它胸甲兜底" : ""
    );
    sendArmorSwap(player, slot, bagItem, chest);
    markSent(Purpose::SwapBack, slot, bagItem);
}

} // namespace

namespace Stipuleroo {

void tickAutoElytra() {
    if (!g_AutoElytraEnabled) return;

    auto client = ll::service::getClientInstance();
    if (!client) return;
    // 界面一律不阻止换装（用户要求）：打开物品栏 / 聊天 / 箱子时依旧照常工作。
    auto* player = client->getLocalPlayer();
    if (!player) return;
    if (g_FreeCamEnabled) return; // 灵魂出窍时本体不在正常位置，不换装

    auto const now = Clock::now();
    if (now < g_silentUntil) return;

    ItemStack const& chest = player->getArmor(SharedTypes::Legacy::ArmorSlot::Torso);

    // 1) 有交易在飞：只等确认/重试，绝不叠加新交易
    if (g_pending != Purpose::None) {
        handlePending(*player, chest, now);
        return;
    }

    bool const onGround = player->isOnGround();
    bool const gliding  = player->isGliding();
    bool const flying   = player->isFlying();               // 能力飞行（创造模式飞）不触发
    bool const riding   = player->getVehicle() != nullptr;

    // 2) 滑翔中：默认不换装（换掉在用的鞘翅会中断滑翔），
    //    但**耐久到阈值且背包里有更好的一把**时允许换：换完 handlePending 会立刻补一次
    //    tryStartGliding() 恢复滑翔（中断时间只有一次往返，实测约 50ms）。
    //    trySwapIn 内部要求"备用严格优于当前"，所以不会在自己身上反复横跳。
    if (gliding) {
        auto& cfg = StipulerooConfig::get();
        int const current = remainingDurability(chest);
        if (current >= 0 && current <= cfg.autoElytraDurability && now >= g_nextAttemptAt
            && canSwapNow(now)) {
            int bestRemaining = -1;
            int const bestSlot = findBestElytraSlot(*player, bestRemaining);
            if (bestSlot >= 0 && bestRemaining > current) {
                SROO_DEBUG(
                    "AutoElytra: 滑翔中鞘翅耐久告急（{} ≤ {}）且背包里有更好的（槽 {} 剩余 {}）→ 换装并续飞",
                    current,
                    cfg.autoElytraDurability,
                    bestSlot,
                    bestRemaining
                );
                trySwapIn(*player, chest);
                if (g_pending == Purpose::SwapIn) g_swapInFromGlide = true; // 换好后自动续飞
            }
        }
        return;
    }

    // 3) **只有落地才换回胸甲**。
    //    早期写法是"滑翔结束（含空中按跳跃取消滑翔）就换回"，于是会出现：
    //    取消滑翔 → 换回胸甲 → 那一次按键又被当成"想滑翔" → 立刻换回鞘翅 → 手感上就是来回横跳。
    //    现在语义明确：空中不换回，落地才还胸甲。
    //    刚换入不久时不换回（kMinSwapInToBackMs）：避免"换上→立刻换下"的原地反复。
    bool const backAllowed =
        now >= g_nextAttemptAt
        && (g_lastSwapInAt.time_since_epoch().count() == 0
            || now - g_lastSwapInAt >= std::chrono::milliseconds(kMinSwapInToBackMs));
    if (onGround && g_haveSaved && backAllowed) {
        trySwapBack(*player, chest);
        if (g_pending != Purpose::None) return;
    }

    // 4) 触发：**空中二段跳**（见上面的输入钩子）→ 认为玩家想滑翔，立刻备好鞘翅。
    //    钩子里状态空闲时会当场换好；这里只处理"当时正忙"（上一笔交易还没落定/节流中）的情况：
    //    保留意图到保鲜期结束，一旦能动手就补上，避免玩家"按了没反应"。
    if (g_glideAttemptAt.time_since_epoch().count() != 0) {
        bool const expired = now - g_glideAttemptAt > std::chrono::milliseconds(kGlideAttemptMs);
        bool const canAttempt = !onGround && !gliding && !flying && !riding && !player->isInWater();
        if (expired) {
            g_glideAttemptAt = Clock::time_point{}; // 过期丢弃
        } else if (canAttempt && canSwapNow(now)) {
            g_glideAttemptAt = Clock::time_point{}; // 消费
            trySwapIn(*player, chest);
            if (g_pending == Purpose::SwapIn) g_swapInFromGlide = true;
        }
    }
}

void ForceStopAutoElytra() {
    if (g_pending != Purpose::None) {
        SROO_DEBUG("AutoElytra: 取消进行中的交换（purpose={}）", static_cast<int>(g_pending));
    }
    g_pending       = Purpose::None;
    g_pendingSlot   = -1;
    g_pendingWant   = ItemStack{};
    g_retryCount    = 0;
    g_haveSaved     = false;
    g_savedChest    = ItemStack{};
    g_homeSlot      = -1;
    g_swapBackMisses = 0;
    g_nextAttemptAt = Clock::time_point{};
    g_silentUntil   = Clock::time_point{};
    g_lastSwapInAt  = Clock::time_point{};
}

// 开关（/ae）：打开时清一遍残留状态，关闭时只清进行中的交易
void SetAutoElytraEnabled(bool enabled) {
    g_AutoElytraEnabled = enabled;
    if (!enabled) {
        ForceStopAutoElytra();
    } else {
        g_pending     = Purpose::None;
        g_retryCount  = 0;
        g_silentUntil = Clock::time_point{};
    }
    SROO_DEBUG("AutoElytra: {}", enabled ? "已启用" : "已禁用");
}

struct AutoElytraImpl {
    ll::memory::HookRegistrar<AutoElytraInputHook> r;
};
std::unique_ptr<AutoElytraImpl> g_autoElytraHooks;

// 安装/卸载输入触发钩子（供 Entry 与其它模块统一初始化）
void autoElytraHook(bool enable) {
    if (enable) {
        if (!g_autoElytraHooks) {
            g_autoElytraHooks = std::make_unique<AutoElytraImpl>();
            SROO_DEBUG("AutoElytra: PlayerAuthInput 输入钩子已安装 (26.51)");
        }
    } else {
        g_autoElytraHooks.reset();
        g_glideAttemptAt     = Clock::time_point{};
        g_prevJumpHeld       = false;
        g_prevPacketAirborne = false;
        g_prevPacketGliding  = false;
    }
}

} // namespace Stipuleroo

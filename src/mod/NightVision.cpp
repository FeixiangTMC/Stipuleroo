#include "Global.h"

#include <ll/api/memory/Hook.h>
#include <ll/api/mod/NativeMod.h>
#include <ll/api/utils/SystemUtils.h>
#include <mc/client/renderer/game/LevelRendererCamera.h>
#include <mc/client/renderer/ptexture/BaseLightData.h>
#include <mc/client/renderer/ptexture/BaseLightTextureImageBuilder.h>
#include <mc/client/world/level/dimension/NetherLightTextureImageBuilder.h>
#include <mc/deps/core/utility/NonOwnerPointer.h>
#include <mc/deps/minecraft_renderer/framebuilder/BlitFlipbookTextureDescription.h>
#include <mc/deps/minecraft_renderer/framebuilder/EditorHighlightConfiguration.h>
#include <mc/deps/minecraft_renderer/framebuilder/FadeToBlackDescription.h>
#include <mc/deps/minecraft_renderer/framebuilder/FrameBuilder.h>
#include <mc/deps/minecraft_renderer/framebuilder/FullscreenEffectDescription.h>
#include <mc/deps/minecraft_renderer/framebuilder/RenderCameraAimAssistHighlightDescription.h>
#include <mc/deps/minecraft_renderer/framebuilder/RenderFlameBillboardDescription.h>
#include <mc/deps/minecraft_renderer/framebuilder/RenderParticleDescription.h>
#include <mc/deps/minecraft_renderer/framebuilder/RenderPlayerVisionDescription.h>
#include <mc/deps/minecraft_renderer/framebuilder/RenderShadowDescription.h>

#include <atomic>
#include <cstring>
#include <memory>
#include <optional>

class IClientInstance;
class ScreenContext;

bool g_NightVisionEnabled = false;

// ============================================================
//  夜视去雾（/rv）三条渲染通路
// ------------------------------------------------------------
//  "夜视去雾" = 夜视（光照曲线抬亮）+ 去雾（水下雾/水幕遮挡清除）。
//  命令与配置项名沿用 /rv、nightVisionKey（不改，避免老配置失效）。
// ------------------------------------------------------------
//  1) 光照数据  : BaseLightTextureImageBuilder / NetherLightTextureImageBuilder
//                 ::$createBaseLightTextureData → 强制夜视 + 水下视效标志
//                 （简约 / 花式图形模式；下界用的是重写过的独立 builder，必须单独挂）
//  2) 灵动视效  : LevelRendererCamera.cpp 的“视觉描述插入”任务函数
//                 （Deferred / Vibrant Visuals）→ 整体替换为夜视全开描述
//  3) 水下      : LevelRendererCamera::$preRenderUpdate → 清掉相机水下标志
//                 （消除水下雾/水幕遮挡，做到“水下也亮”）
//  参考实现: iInfiniteNightVision 1.3.0（MiracleForest）
//    SimpleHook1/2 = 通路 1，UnderwaterHook = 通路 3，DeferredHook = 通路 2。
//  与参考实现的差异：通路 2 在本版本里换成了“已验证序言 + 类型化 NonOwnerPointer”
//    的写法（见下文注释），不依赖字节特征码。
// ============================================================

// ============================================================
//  通路 1：光照数据（简约 / 花式图形模式）
// ============================================================
namespace {

// 返回值是 unique_ptr，可能为空（分配失败），取值前必须判空
void applyVisionLightOverride(std::unique_ptr<BaseLightData>& data, std::atomic_bool& seenOnce, char const* which) {
    if (!g_NightVisionEnabled || !data) return;
    data->mNightvisionActive = true; // 夜视
    data->mNightvisionScale  = 1.0f;
    data->mUnderwaterVision  = true; // 水下视效（参考实现 1.3.0 新增）
    data->mUnderwaterScale   = 1.0f;
    // 每个 builder 首次真正生效时记一条：用于确认"本维度走的是哪条通路"
    // （下界 builder 是否被调用，只能靠这条日志证明）
    if (!seenOnce.exchange(true)) {
        SROO_DEBUG("NightVision: {} light-data override applied (first call)", which);
    }
}

std::atomic_bool gSeenOverworld{};
std::atomic_bool gSeenNether{};

} // namespace

// 主世界 / 末地（OverworldLightTextureImageBuilder 是空派生，直接用基类实现）
LL_TYPE_INSTANCE_HOOK(
    OverworldLightDataHook,
    ll::memory::HookPriority::Normal,
    BaseLightTextureImageBuilder,
    &BaseLightTextureImageBuilder::$createBaseLightTextureData,
    std::unique_ptr<BaseLightData>,
    IClientInstance*     client,
    BaseLightData const& currentData
) {
    auto result = origin(client, currentData);
    applyVisionLightOverride(result, gSeenOverworld, "overworld/end");
    return result;
}

// 下界：NetherLightTextureImageBuilder 重写了该虚函数 → 基类钩子拦不到，必须单独挂
LL_TYPE_INSTANCE_HOOK(
    NetherLightDataHook,
    ll::memory::HookPriority::Normal,
    NetherLightTextureImageBuilder,
    &NetherLightTextureImageBuilder::$createBaseLightTextureData,
    std::unique_ptr<BaseLightData>,
    IClientInstance*     client,
    BaseLightData const& currentData
) {
    auto result = origin(client, currentData);
    applyVisionLightOverride(result, gSeenNether, "nether");
    return result;
}

// ============================================================
//  通路 3：水下 — 清掉“相机处于水下/岩浆/液体/细雪”标志
// ============================================================
// 原版在 preRenderUpdate 里算出这些标志，随后用于水下雾/水幕等遮挡效果。
// 夜视开启时把它们全部清掉，水下视野不再受限（参考实现的 UnderwaterHook）。
LL_TYPE_INSTANCE_HOOK(
    UnderwaterCameraHook,
    ll::memory::HookPriority::Normal,
    LevelRendererCamera,
    &LevelRendererCamera::$preRenderUpdate,
    void,
    ScreenContext&                        screenContext,
    LevelRenderPreRenderUpdateParameters& parameters
) {
    origin(screenContext, parameters);
    if (!g_NightVisionEnabled) return;

    // 一次性日志：只有"第一次真的清掉了非零的相机水下标志"（玩家确实在水/岩浆/细雪里）
    // 才输出，用来证明水下去雾这条路被走通了（钩子被调用本身不再单独记日志）。
    bool const actuallyUnder =
        mCameraUnderWater || mCameraUnderLiquid || mCameraUnderLava || mCameraUnderPowderSnow;
    if (actuallyUnder) {
        static std::atomic_bool seenReal{};
        if (!seenReal.exchange(true)) {
            SROO_DEBUG("NightVision: underwater camera flags cleared (first time actually underwater)");
        }
    }

    mCameraUnderWater      = false;
    mCameraUnderLiquid     = false;
    mCameraUnderLava       = false;
    mCameraUnderPowderSnow = false;
}

// ============================================================
//  通路 2：灵动视效（Deferred）— 替换原版“视觉描述插入”任务
// ============================================================
// 26.40.05 定位（IDA + 磁盘 exe 反汇编复核，RVA 0x3224870）：
//   函数序言 55 41 57 41 56 41 55 41 54 56 57 53 48 81 EC ... 与参考实现
//   DeferredHook 的特征码（LevelRendererCamera.cpp:4126 的 lambda _Do_call）一致
//   —— 即同一挂点。函数体做的事：
//     读 ServiceLocator<FrameBuilder>::mService（mControlBlock/mPointer）
//     → 检查 mControlBlock->mIsValid 与 mPointer->enabled()
//     → 依据玩家药水效果（夜视 16 / 潮涌能量 26 / 黑暗 200 …）算出
//       RenderPlayerVisionDescription → _insert。
//   调用点不消费返回值，且函数只做“算描述 + 插入”，所以夜视开启时整体替换是安全的
//   （参考实现同样是替换而非 origin+追加，避免同类型描述被插入两次）。
//
// 与旧写法的区别：
//   · 不再一次性缓存 FrameBuilder 裸指针 —— 图形设置切换/窗口尺寸变化会重建
//     FrameBuilder，缓存指针会变悬垂。这里每帧按 NonOwnerPointer 的类型布局重读，
//     并做与原版相同的 mIsValid / enabled() 校验（原版每帧也这么做）。
//   · 用上 NonOwnerPointer<FrameBuilder>（mControlBlock @+0, mPointer @+0x10），
//     不再靠“vtable 在镜像内”的启发式猜 fb1/fb2，也删掉了那个可能选错指针的兜底分支。
//   · 挂载前校验目标函数序言；不匹配（游戏客户端小版本变动）就放弃该钩子并告警，
//     而不是把钩子打在错误地址上。
namespace {

// ServiceLocator<FrameBuilder>::mService（NonOwnerPointer<FrameBuilder>）
// 绝对地址 0x151A6AD58 → RVA 0x11A6AD58
constexpr size_t kFrameBuilderServiceRva = 0x11A6AD58;
// 上述“视觉描述插入”任务函数 RVA（file VA 0x143224870，image base 0x140000000）
constexpr size_t kDeferredVisionInsertRva = 0x3224870;

// clang 大函数序言：push rbp/r15/r14/r13/r12/rsi/rdi/rbx + sub rsp, imm32
constexpr unsigned char kDeferredPrologue[] = {
    0x55, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54,
    0x56, 0x57, 0x53, 0x48, 0x81, 0xEC,
};

uintptr_t gImageBase{};         // 游戏主模块基址（进程生命周期内不变）
uintptr_t gDeferredTarget{};    // 已校验的挂点地址

bool ensureImageBase() {
    if (gImageBase) return true;
    auto range = ll::sys_utils::getImageRange();
    if (range.empty()) return false;
    gImageBase = reinterpret_cast<uintptr_t>(range.data());
    return true;
}

// 校验挂点：序言匹配 + 栈帧大小合理（0x100~0x1000）
bool validateDeferredTarget(uintptr_t target) {
    auto const* p = reinterpret_cast<unsigned char const*>(target);
    if (std::memcmp(p, kDeferredPrologue, sizeof(kDeferredPrologue)) != 0) return false;
    uint32_t stackSize{};
    std::memcpy(&stackSize, p + sizeof(kDeferredPrologue), sizeof(stackSize));
    return stackSize >= 0x100 && stackSize <= 0x1000;
}

// 每帧读取当前 FrameBuilder；未就绪 / 已失效 / 未启用（未开灵动视效）时返回 nullptr
mce::framebuilder::FrameBuilder* currentFrameBuilder() {
    if (!ensureImageBase()) return nullptr;
    auto& ref = *reinterpret_cast<Bedrock::NonOwnerPointer<mce::framebuilder::FrameBuilder>*>(
        gImageBase + kFrameBuilderServiceRva
    );
    if (!ref.mControlBlock || !ref.mControlBlock->mIsValid) return nullptr;
    if (!ref.mPointer || !ref.mPointer->enabled()) return nullptr;
    return ref.mPointer;
}

} // namespace

LL_STATIC_HOOK(
    DeferredVisionHook,
    ll::memory::HookPriority::Normal,
    ll::memory::unchecked(gDeferredTarget),
    void,
    void* commandListTaskContext
) {
    if (!g_NightVisionEnabled) {
        origin(commandListTaskContext);
        return;
    }

    auto* frameBuilder = currentFrameBuilder();
    if (!frameBuilder) {
        // FrameBuilder 尚未创建 / 未启用（灵动视效关闭）：让原版自己处理
        origin(commandListTaskContext);
        return;
    }

    // desc 是局部变量：_insert 的入参是 variant<reference_wrapper<Desc const>>，
    // 调用期内有效即可（与参考实现一致）。
    mce::framebuilder::RenderPlayerVisionDescription desc;
    desc.mNightVisionEnabled     = true;
    desc.mNightVisionScale       = 1.0f;
    desc.mMobEffectFogLevel      = 1.0f;
    desc.mSkyAmbientContribution = 1.0f;
    desc.mDarknessScale          = 0.0f;
    frameBuilder->_insert(desc);

    static int insertCount = 0;
    if ((++insertCount) <= 3 || (insertCount % 600) == 0) {
        SROO_DEBUG("NightVision: deferred vision inserted #{}", insertCount);
    }
    // 不调用 origin：原版那次插入依据的是玩家药水效果（黑暗/失明…），
    // 夜视开启时需要的是“全亮”，整体替换掉。
}

// ============================================================
//  Hook RAII
// ============================================================
namespace Stipuleroo {

struct NightVisionImpl {
    // 光照数据 + 水下：始终可安装（挂点由符号解析保证）
    ll::memory::HookRegistrar<OverworldLightDataHook, NetherLightDataHook, UnderwaterCameraHook> base;
    // 灵动视效：仅在挂点校验通过时安装
    std::optional<ll::memory::HookRegistrar<DeferredVisionHook>> deferred;
};

std::unique_ptr<NightVisionImpl> nvImpl;

void nightVisionHook(bool enable) {
    if (enable) {
        if (nvImpl) return;
        auto& logger = ll::mod::NativeMod::current()->getLogger();

        nvImpl = std::make_unique<NightVisionImpl>();
        SROO_DEBUG("NightVision: light-data hooks installed (overworld + nether, 26.40)");

        if (!ensureImageBase()) {
            logger.warn("NightVision: getImageRange failed, deferred path disabled");
            return;
        }
        gDeferredTarget = gImageBase + kDeferredVisionInsertRva;
        if (!validateDeferredTarget(gDeferredTarget)) {
            logger.warn(
                "NightVision: deferred hook target prologue mismatch @ {:x}, deferred path disabled",
                gDeferredTarget
            );
            gDeferredTarget = 0;
            return;
        }
        nvImpl->deferred.emplace();
        SROO_DEBUG(
            "NightVision: deferred hook installed @ {:x}, service @ {:x}",
            gDeferredTarget,
            gImageBase + kFrameBuilderServiceRva
        );
    } else {
        nvImpl.reset();
        gDeferredTarget = 0;
    }
}

} // namespace Stipuleroo

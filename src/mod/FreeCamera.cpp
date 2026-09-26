// ============================================================
//  Stipuleroo —— 灵魂出窍（自由相机 / Vanilla Debug Camera）
//
//  【26.40 适配关键结论 · 必读】
//  1) 必须用 clang-cl 编译本模组（见 xmake.lua 顶部注释）。
//     26.40 客户端与 LeviLamina 都由 clang/LLVM 构建；entt 的组件类型 ID 是
//     FNV-1a32(去修饰的类型名字符串)：
//        clang : __PRETTY_FUNCTION__ -> "MinecraftCamera::CameraComponent"
//        MSVC  : __FUNCSIG__         -> "struct MinecraftCamera::CameraComponent"
//     两者哈希不同 => 模组看不到游戏创建的任何组件（相机实体的 CameraComponent、
//     玩家的 StateVectorComponent 等），相机切换/冻结等 ECS 逻辑会**静默失效**
//     （旧版用 MSVC 编译时：人物能冻住但视角无法脱离身体，就是这个原因）。
//     （26.10 客户端是 MSVC 构建，所以当时 MSVC 模组是匹配的。）
//  2) 26.40 本地玩家的位置/旋转位于 Actor::mBuiltInComponents，
//     用 Actor::getPosition()/getRotation() 取锚点最可靠，ECS 路径作兜底。
//  3) 相机切换沿用 26.10 已验证的方案：把 game 相机实体上的标记组件搬到
//     debug 相机实体，并在相机注册表 ctx 上放置 DebugCameraIsActiveComponent；
//     之后由游戏自身的调试相机系统负责渲染与飞行输入，模组只负责
//     「冻结身体 + 清空发包输入」。
//
//  历史实现（v15 每帧改写 mce::Camera 的“手动自由镜头”）已移除，
//  备份见 docs/reference/FreeCamera.cpp.v15-camera-override.bak（仅在原生调试相机
//  在 26.40 上不能飞行时，才需要把它作为兜底方案恢复）。
// ============================================================
#include "Global.h"

#include "ll/api/memory/Hook.h"
#include "ll/api/mod/NativeMod.h"
#include "ll/api/service/TargetedBedrock.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/client/renderer/game/LevelRendererPlayer.h"
#include "mc/deps/ecs/gamerefs_entity/EntityContext.h"
#include "mc/deps/ecs/strict/StrictEntityContext.h"
#include "mc/deps/minecraft_camera/CameraRegistry.h"
#include "mc/deps/minecraft_camera/components/ActiveCameraComponent.h"
#include "mc/deps/minecraft_camera/components/CameraComponent.h"
#include "mc/deps/minecraft_camera/components/CameraRenderFirstPersonObjectsComponent.h"
#include "mc/deps/minecraft_camera/components/CameraRenderPlayerModelComponent.h"
#include "mc/deps/minecraft_camera/components/CurrentInputCameraComponent.h"
#include "mc/deps/minecraft_camera/components/DebugCameraComponent.h"
#include "mc/deps/minecraft_camera/components/DefaultInputCameraComponent.h"
#include "mc/deps/minecraft_camera/components/PlayerStateAffectsRenderingComponent.h"
#include "mc/deps/minecraft_camera/components/RenderCameraComponent.h"
#include "mc/deps/minecraft_camera/ICameraAPI.h"
#include "mc/deps/vanilla_camera/CameraAPI.h"
#include "mc/deps/vanilla_components/DebugCameraIsActiveComponent.h"
#include "mc/deps/vanilla_components/MoveRequestComponent.h"
#include "mc/deps/vanilla_components/StateVectorComponent.h"
#include "mc/entity/components/ActorRotationComponent.h"
#include "mc/entity/components/LocalMoveVelocityComponent.h"
#include "mc/entity/components/MobTravelComponent.h"
#include "mc/entity/components/PostTickPositionDeltaComponent.h"
#include "mc/entity/components/RenderPositionComponent.h"
#include "mc/entity/systems/DefaultMoveSystems.h"
#include "mc/entity/systems/RotateAndSetVelocitySystem.h"
#include "mc/entity/systems/UpdateRenderPosSystem.h"
#include "mc/network/LoopbackPacketSender.h"
#include "mc/network/MinecraftPacketIds.h"
#include "mc/network/Packet.h"
#include "mc/network/packet/PlayerAuthInputPacket.h"
#include "mc/entity/components/PlayerBlockActions.h"
#include "mc/entity/components/PlayerBlockActionData.h"
#include "mc/world/gamemode/GameMode.h"
#include "mc/world/gamemode/InteractionResult.h"

#include <Windows.h> // GetAsyncKeyState（自由相机移动直接轮询物理按键，与参考实现一致）

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>

// ============================================================
//  全局状态
// ============================================================
bool g_FreeCamEnabled = false;

namespace {

// ---- 内部状态 ----
uint      g_playerEntity{static_cast<uint>(entt::null)};
uintptr_t g_localVelocityPtr{};
Vec3      g_anchorPos{};      // 玩家锚点位置
Vec2      g_anchorRot{};      // 玩家锚点旋转 (yaw, pitch)
bool      g_anchorValid{};
bool      g_anchorRotValid{};

// ============================================================
//  自由相机移动（对齐参考实现 SoulFreecam 26.40 的反编译逻辑）
// ------------------------------------------------------------
//  · 水平：WASD 相对相机 **yaw**（忽略 pitch）移动，对角归一化，10 m/s
//    —— 不再"看哪飞哪"，抬头按 W 不会往天上冲
//  · 垂直：空格上升 / Shift 下降，同速 10 m/s（参考实现用 GetAsyncKeyState 轮询）
//  · 加速：350 ms 内双击 W → 20 m/s（参考实现 kDoubleTapWindow 逻辑，对应原版双击 W 冲刺）
//  · dt 上限 0.05 s（卡顿/掉帧时不会瞬移）
//  · 每帧写**绝对坐标**：origin(setupCamera) 前写 ECS 相机组件、origin 后再写渲染相机，
//    因此原版调试相机自身的移动不会与我们叠加（并额外把它的移动向量清零）
//  参考：26.10 源码 Freecam.cpp（水平投影 + 手动垂直 10 m/s）
//        + 26.40 DLL 反编译（自实现 WASD/空格移动、双击冲刺、FOV 1.22 倍）
// ============================================================
constexpr float kMoveSpeed          = 10.0f; // m/s（水平与垂直同速）
constexpr float kBoostMultiplier    = 2.0f;  // 双击 W 冲刺倍率
constexpr float kMaxMoveDeltaSecond = 0.05f; // 单帧最大 dt
constexpr float kDoubleTapWindowSec = 0.35f; // 双击判定窗口

Vec3   g_camPos{};      // 我们自己的权威相机坐标
bool   g_camPosValid{};
double g_lastMoveSec{-1.0};
double g_lastWPressedSec{-1.0e9};
bool   g_prevWKey{};
bool   g_moveBoost{};

bool keyDown(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

double nowSeconds() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

float takeMoveDeltaSeconds() {
    double const now = nowSeconds();
    double       dt  = (g_lastMoveSec >= 0.0) ? (now - g_lastMoveSec) : 0.0;
    g_lastMoveSec    = now;
    return static_cast<float>(std::min(std::max(dt, 0.0), static_cast<double>(kMaxMoveDeltaSecond)));
}

// 双击 W 判定（参考实现：两次按下间隔 < 350ms 视为冲刺，单次按下取消冲刺）
void updateMoveBoost() {
    bool const w = keyDown('W');
    if (w && !g_prevWKey) {
        double const now = nowSeconds();
        g_moveBoost      = (now - g_lastWPressedSec) < static_cast<double>(kDoubleTapWindowSec);
        g_lastWPressedSec = now;
    }
    g_prevWKey = w;
}

// ---- 异步开关（KeyInputEvent 设标记，SetupCameraHook 在渲染帧执行） ----
std::atomic_bool g_toggleRequested{false};
std::atomic_bool g_toggleTarget{false}; // true=enable, false=disable
int              g_toggleRetry{};       // 关闭失败时的重试计数（渲染帧）
bool             g_cameraRestorePending{}; // 上次想还原相机但环境不可用 → 待下个世界重试

// ---- 工具 ----
Vec3 zeroVec3() { return {0.0f, 0.0f, 0.0f}; }

EntityContext* ownerEntity(OwnerPtr<EntityId>& owner) {
    if (!owner) return nullptr;
    return &*owner;
}

bool isFrozenPlayer(StrictEntityContext const& ctx) {
    auto id = g_playerEntity;
    if (id == static_cast<uint>(entt::null)) return false;
    return static_cast<uint>(ctx.mEntity.get()) == id;
}

bool isLocalVelocity(LocalMoveVelocityComponent& v) {
    auto ptr = g_localVelocityPtr;
    return ptr != 0 && reinterpret_cast<uintptr_t>(&v) == ptr;
}

void freezeStateVector(StateVectorComponent& s) {
    s.mPosPrev  = s.mPos.get();
    s.mPosDelta = zeroVec3();
}

void clearMobTravel(MobTravelComponent& t) {
    t.mLocalMovementVelocity = zeroVec3();
    t.mMovementSpeed         = 0.0f;
}

// 参考实现 SoulFreecam 的 clearMoveRequest：冻结期间把"移动请求"里由移动系统算出的
// 速度/渗透/上一帧位移一并清零。不清的话，退出灵魂出窍后的头几帧会带着冻结前留下的
// 旧速度/旧位移继续跑（表现为刚落地那一下走路发飘、发涩）。
void clearMoveRequest(MoveRequestComponent& r) {
    r.mPreCollisionSpeed        = zeroVec3();
    r.mSpeed                    = zeroVec3();
    r.mMaxDepenetration         = zeroVec3();
    r.mPreviousHorizontalDelta  = {0.0f, 0.0f};
    r.mIsPenetrating            = false;
    r.mSneaking                 = false;
}

void copyCameraFields(MinecraftCamera::CameraComponent& dst, MinecraftCamera::CameraComponent const& src) {
    dst.mOrientation                      = src.mOrientation.get();
    dst.mPosition                         = src.mPosition.get();
    dst.mAspectRatio                      = src.mAspectRatio;
    dst.mFieldOfView                      = src.mFieldOfView;
    dst.mNearPlane                        = src.mNearPlane;
    dst.mFarPlane                         = src.mFarPlane;
    dst.mPostViewTransform.get()._m.get() = src.mPostViewTransform.get()._m.get();
    dst.mSavedProjection.get()._m.get()   = src.mSavedProjection.get()._m.get();
    dst.mSavedModelView.get()._m.get()    = src.mSavedModelView.get()._m.get();
}

template <class Component>
void moveMarker(entt::basic_registry<EntityId>& reg, EntityId from, EntityId to) {
    if (!from.isNull()) reg.remove<Component>(from);
    if (!to.isNull()) reg.get_or_emplace<Component>(to);
}

MinecraftCamera::CameraComponent* cameraComp(EntityContext& entity) {
    auto comp = entity.tryGetComponent<MinecraftCamera::CameraComponent>();
    return comp ? &*comp : nullptr;
}

// 把游戏相机的当前状态镜像到调试相机实体上。
// debugInputMode：进入灵魂出窍时置 DebugCamera；**退出时必须置回 Game**
//   （DebugCameraComponent::InputMode { Game=0, DebugCamera=1 }）——
//   否则退出后输入仍按"调试相机模式"解释，走起路来会发飘/发涩。
void copyGameCameraToDebug(EntityContext& game, EntityContext& debug, bool debugInputMode) {
    auto* gc = cameraComp(game);
    auto* dc = cameraComp(debug);
    if (!gc || !dc) return;
    copyCameraFields(*dc, *gc);
    if (auto ds = debug.tryGetComponent<MinecraftCamera::DebugCameraComponent>()) {
        copyCameraFields(ds->mFrozenCamera.get(), *gc);
        ds->mInputMode = debugInputMode ? MinecraftCamera::DebugCameraComponent::InputMode::DebugCamera
                                        : MinecraftCamera::DebugCameraComponent::InputMode::Game;
        if (!debugInputMode) {
            ds->mDebugDrawGameCamera = false;
        }
    }
}

// ---- 自由相机移动：取水平基向量（只用 yaw） ----
// 约定与 MC 一致：面朝 +Z（南）时右手边为 -X（西）⇒ right = (-fwd.z, 0, fwd.x)
bool cameraHorizontalBasis(mce::Camera const& camera, Vec3& fwd, Vec3& right) {
    auto const  f   = camera.mForward.get();
    float const len = std::sqrt(f.x * f.x + f.z * f.z);
    if (!(len > 1.0e-4f)) return false; // 首帧/朝向未就绪
    fwd   = {f.x / len, 0.0f, f.z / len};
    right = {-fwd.z, 0.0f, fwd.x};
    return true;
}

// 推进一帧自由相机坐标（返回 false = 本帧不动，例如朝向还没就绪）
bool stepFreeCamera(mce::Camera const& camera) {
    if (!g_camPosValid) return false;

    Vec3 fwd{}, right{};
    if (!cameraHorizontalBasis(camera, fwd, right)) return false;

    float const dt    = takeMoveDeltaSeconds();
    updateMoveBoost();
    float const speed = kMoveSpeed * (g_moveBoost ? kBoostMultiplier : 1.0f);

    float       fwdInput  = (keyDown('W') ? 1.0f : 0.0f) - (keyDown('S') ? 1.0f : 0.0f);
    float       sideInput = (keyDown('D') ? 1.0f : 0.0f) - (keyDown('A') ? 1.0f : 0.0f);
    float const mag       = std::sqrt(fwdInput * fwdInput + sideInput * sideInput);
    if (mag > 1.0e-4f) { // 对角归一化：斜着走不会更快
        fwdInput /= mag;
        sideInput /= mag;
    }

    bool const  space = keyDown(VK_SPACE);
    bool const  shift = keyDown(VK_SHIFT);
    float const vert  = (space != shift) ? (space ? 1.0f : -1.0f) : 0.0f;

    g_camPos.x += (fwd.x * fwdInput + right.x * sideInput) * speed * dt;
    g_camPos.y += vert * speed * dt;
    g_camPos.z += (fwd.z * fwdInput + right.z * sideInput) * speed * dt;
    return true;
}

void writeCameraPosToComponent(MinecraftCamera::CameraComponent& cam, Vec3 const& pos) {
    auto p = cam.mPosition.get();
    p.x    = pos.x;
    p.y    = pos.y;
    p.z    = pos.z;
    cam.mPosition = p;
}

// origin(setupCamera) 之前写：游戏据此构建本帧渲染相机
void writeCameraPosToDebugEntity(EntityContext& debugEntity, Vec3 const& pos) {
    if (auto* cam = cameraComp(debugEntity)) {
        writeCameraPosToComponent(*cam, pos);
    }
    if (auto ds = debugEntity.tryGetComponent<MinecraftCamera::DebugCameraComponent>()) {
        writeCameraPosToComponent(ds->mFrozenCamera.get(), pos);
    }
}

// origin(setupCamera) 之后再写一次渲染相机，保证本帧就用我们的坐标（参考实现同做法）
void writeCameraPosToRenderCamera(mce::Camera& camera, Vec3 const& pos) {
    auto p = camera.mPosition.get();
    p.x    = pos.x;
    p.y    = pos.y;
    p.z    = pos.z;
    camera.mPosition = p;
    camera.updateViewMatrixDependencies();
}

// 初始化/清理移动状态（进入世界、开/关灵魂出窍时调用）
void resetFreeCamMovement(Vec3 const* startPos) {
    if (startPos) {
        g_camPos      = *startPos;
        g_camPosValid = true;
    } else {
        g_camPos      = zeroVec3();
        g_camPosValid = false;
    }
    g_lastMoveSec     = -1.0;
    g_lastWPressedSec = -1.0e9;
    g_prevWKey        = keyDown('W');
    g_moveBoost       = false;
}

// 实际执行镜头切换（必须在渲染帧内调用，由 SetupCameraHook 触发）
// 返回值：true = 切换成功；false = 环境不可用（注册表/实体/玩家缺失）
bool setVanillaDebugCamera(IClientInstance& ci, bool enabled) {
    auto cr = ci.getCameraRegistry();
    if (!cr) {
        SROO_DEBUG("[fc] setVanillaDebugCamera: no camera registry");
        return false;
    }

    auto* gameEntity  = ownerEntity(cr->mGameCamera);
    auto* debugEntity = ownerEntity(cr->mDebugCamera);
    if (!gameEntity || !debugEntity) {
        SROO_DEBUG(
            "[fc] setVanillaDebugCamera: entity missing game={} debug={}",
            gameEntity != nullptr,
            debugEntity != nullptr
        );
        return false;
    }

    auto& reg     = debugEntity->getRegistry();
    auto  gameId  = gameEntity->mEntity;
    auto  debugId = debugEntity->mEntity;
    auto  active  = enabled ? debugId : gameId;
    auto  old     = enabled ? gameId : debugId;

    // ---- 1. 冻结 / 解冻 ----
    if (enabled) {
        auto* player = ci.getLocalPlayer();
        if (!player) {
            SROO_DEBUG("[fc] setVanillaDebugCamera: no local player");
            return false;
        }

        // 26.40: 本地玩家位置/旋转在 Actor::mBuiltInComponents（getPosition/getRotation 内联读取）
        g_anchorPos   = player->getPosition();
        g_anchorValid = true;
        auto pr       = player->getRotation();
        g_anchorRot      = {pr.x, pr.y};
        g_anchorRotValid = true;
        SROO_DEBUG(
            "[fc] anchors pos=({:.1f},{:.1f},{:.1f}) rot=({:.1f},{:.1f})",
            g_anchorPos.x,
            g_anchorPos.y,
            g_anchorPos.z,
            g_anchorRot.x,
            g_anchorRot.y
        );

        // ECS 侧记录（clang-cl 构建后哈希与游戏一致，此路径已可用；仍以内建路径为主）
        auto& pctx     = player->getEntityContext();
        g_playerEntity = static_cast<uint>(pctx.mEntity);
        g_localVelocityPtr = 0;
        if (auto lv = pctx.tryGetComponent<LocalMoveVelocityComponent>()) {
            g_localVelocityPtr = reinterpret_cast<uintptr_t>(&*lv);
        }

        auto& ctx = reg.ctx();
        if (!ctx.contains<DebugCameraIsActiveComponent>()) {
            ctx.emplace<DebugCameraIsActiveComponent>();
        }
    } else {
        auto& ctx = reg.ctx();
        if (ctx.contains<DebugCameraIsActiveComponent>()) {
            ctx.erase<DebugCameraIsActiveComponent>();
        }
        g_playerEntity     = static_cast<uint>(entt::null);
        g_localVelocityPtr = 0;
        g_anchorValid      = false;
        g_anchorRotValid   = false;
    }

    // ---- 2. 复制镜头 + 切换标记 ----
    if (enabled) {
        copyGameCameraToDebug(*gameEntity, *debugEntity, true);

        // 自由相机移动：以调试相机当前坐标（= 玩家眼位）为起点
        Vec3 startPos{};
        bool haveStart = false;
        if (auto* dc = cameraComp(*debugEntity)) {
            auto const p = dc->mPosition.get();
            startPos     = {p.x, p.y, p.z};
            haveStart    = true;
        }
        resetFreeCamMovement(haveStart ? &startPos : nullptr);
        if (haveStart) {
            SROO_DEBUG(
                "[fc] movement: speed={} m/s (double-tap W -> {} m/s), space/shift = up/down",
                kMoveSpeed,
                kMoveSpeed * kBoostMultiplier
            );
        }
    } else {
        // ---- 退出清理（关键）----
        // 调试相机实体上被我们改过的东西全部还原成"游戏相机当前状态"：
        //   · mInputMode 不还原 ⇒ 退出后输入仍按调试相机模式解释（走路发飘/发涩的元凶）
        //   · mFrozenCamera / CameraComponent 残留自由相机坐标 ⇒ 游戏若引用它会从远处开始
        copyGameCameraToDebug(*gameEntity, *debugEntity, false);
        resetFreeCamMovement(nullptr);
    }

    moveMarker<MinecraftCamera::ActiveCameraComponent>(reg, old, active);
    moveMarker<MinecraftCamera::CurrentInputCameraComponent>(reg, old, active);
    moveMarker<MinecraftCamera::RenderCameraComponent>(reg, old, active);
    moveMarker<MinecraftCamera::CameraRenderPlayerModelComponent>(reg, old, active);

    reg.remove<MinecraftCamera::CameraRenderFirstPersonObjectsComponent>(debugId);
    reg.remove<MinecraftCamera::PlayerStateAffectsRenderingComponent>(debugId);
    reg.get_or_emplace<MinecraftCamera::CameraRenderFirstPersonObjectsComponent>(gameId);
    reg.get_or_emplace<MinecraftCamera::PlayerStateAffectsRenderingComponent>(gameId);

    if (enabled) {
        reg.remove<MinecraftCamera::DefaultInputCameraComponent>(gameId);
    } else {
        reg.get_or_emplace<MinecraftCamera::DefaultInputCameraComponent>(gameId);
    }

    // ---- 3. 日志 ----
    SROO_DEBUG(
        "[fc] switch done enabled={} gameId={} debugId={} playerEntity={}",
        enabled,
        static_cast<uint>(gameId),
        static_cast<uint>(debugId),
        g_playerEntity
    );
    return true;
}

// 无条件清空内部状态
void resetFreeCamState() {
    g_playerEntity     = static_cast<uint>(entt::null);
    g_localVelocityPtr = 0;
    g_anchorValid      = false;
    g_anchorRotValid   = false;
    g_FreeCamEnabled   = false;
    g_toggleRetry      = 0;
    g_toggleRequested.store(false);
    resetFreeCamMovement(nullptr);
}

// 每帧冻结玩家输出（位置 & 旋转），从 SetupCameraHook 的 origin 前后各调一次
void freezeLocalPlayerOutputs() {
    auto ci = ll::service::getClientInstance();
    if (!ci) return;
    auto* player = ci->getLocalPlayer();
    if (!player) return;

    // [26.40 主路径] 本地玩家的 StateVector/ActorRotation 位于 Actor::mBuiltInComponents，
    // 直接冻结（清 delta + 钉位置/旋转），不依赖 EntityContext/系统 hook
    auto& bic = player->mBuiltInComponents.get();
    if (g_anchorValid) {
        if (auto* sv = bic.mStateVectorComponent.get()) {
            sv->mPosPrev   = sv->mPos.get();
            sv->mPosDelta  = zeroVec3();
            sv->mPos.get() = g_anchorPos;
        }
    }
    if (g_anchorRotValid) {
        if (auto* rot = bic.mActorRotationComponent.get()) {
            rot->mRot.get() = g_anchorRot;
        }
    }

    // ECS 路径（clang-cl 构建后可用；实体不在注册表时全部 no-op）
    auto& ctx = player->getEntityContext();
    if (g_playerEntity == static_cast<uint>(entt::null)) return;
    if (g_playerEntity != static_cast<uint>(ctx.mEntity)) return;

    if (auto lv = ctx.tryGetComponent<LocalMoveVelocityComponent>()) {
        lv->mValue = zeroVec3();
    }
    if (auto delta = ctx.tryGetComponent<PostTickPositionDeltaComponent>()) {
        delta->mValue = zeroVec3();
    }
    if (auto travel = ctx.tryGetComponent<MobTravelComponent>()) {
        clearMobTravel(*travel);
    }
    if (auto request = ctx.tryGetComponent<MoveRequestComponent>()) {
        clearMoveRequest(*request); // 与参考实现对齐：否则退出后的头几帧会带旧速度/旧位移
    }
    if (auto state = ctx.tryGetComponent<StateVectorComponent>()) {
        freezeStateVector(*state);
        if (auto rp = ctx.tryGetComponent<RenderPositionComponent>()) {
            rp->mValue = state->mPos.get();
        }
    }
    if (g_anchorRotValid) {
        if (auto rot = ctx.tryGetComponent<ActorRotationComponent>()) {
            rot->mRot.get() = g_anchorRot;
        }
    }
}

} // namespace

// ============================================================
//  公共 API（只设标记，不操作相机组件——由 SetupCameraHook 在渲染帧执行）
// ============================================================
namespace Stipuleroo {

void EnableFreeCamera(Player* pl) {
    if (!pl || g_FreeCamEnabled) return;
    SROO_DEBUG("[fc] EnableFreeCamera requested");
    g_toggleTarget.store(true, std::memory_order_release);
    g_toggleRequested.store(true, std::memory_order_release);
}

void DisableFreeCamera(Player* pl) {
    (void)pl;
    if (!g_FreeCamEnabled) return;
    SROO_DEBUG("[fc] DisableFreeCamera requested");
    g_toggleTarget.store(false, std::memory_order_release);
    g_toggleRequested.store(true, std::memory_order_release);
}

// 立即（同步）关闭灵魂出窍。
// 用于：退出世界 / 玩家加入世界 / 模组被禁用或卸载 —— 这些时刻不会再等到渲染帧，
// 必须当场把调试相机标记还回去，否则重进世界会残留"相机还在 debug 实体上"的状态。
// 会一并清掉挂起的异步请求，避免它在相机注册表失效之后再执行。
// 若此刻相机注册表/实体不可用（正处在世界销毁过程中），会记下待重试标记：
// 下次 resetAllStates()（玩家加入新世界时）会再试一次，确保新世界开局状态干净。
void ForceDisableFreeCameraNow() {
    g_toggleRequested.store(false, std::memory_order_release);
    g_toggleTarget.store(false, std::memory_order_release);

    bool const needRestore = g_FreeCamEnabled || g_cameraRestorePending;
    g_FreeCamEnabled       = false; // 先停掉发包拦截与每帧冻结

    if (needRestore) {
        bool ok = false;
        if (auto ci = ll::service::getClientInstance()) {
            ok = setVanillaDebugCamera(*ci, false);
        }
        if (ok) {
            g_cameraRestorePending = false;
        } else {
            g_cameraRestorePending = true;
            SROO_WARN("FreeCam: 相机还原暂时不可用（注册表/实体缺失），已挂起，进入下个世界时会重试");
        }
    }
    resetFreeCamState();
}

} // namespace Stipuleroo

// ============================================================
//  Hook 1: 冻结玩家移动 & 旋转
// ============================================================

LL_STATIC_HOOK(
    RotateAndSetVelocityHook,
    ll::memory::HookPriority::High,
    &RotateAndSetVelocitySystem::doTick,
    void,
    MoveInputComponent const&       input,
    PlayerInputModeComponent const& inputMode,
    LocalMoveVelocityComponent&     localVelocity
) {
    if (isLocalVelocity(localVelocity)) {
        localVelocity.mValue = zeroVec3();
        return;
    }
    origin(input, inputMode, localVelocity);
    if (isLocalVelocity(localVelocity)) {
        localVelocity.mValue = zeroVec3();
    }
}

// 26.32+: MobTravelIntentSystemImpl::updatedMoveVelocity 已从游戏移除, hook 删除。

LL_STATIC_HOOK(
    DefaultMoveHook,
    ll::memory::HookPriority::High,
    &DefaultMoveSystems::doDefaultMoveSystems,
    void,
    StrictEntityContext const&                                    ctx,
    Optional<OnGroundFlagComponent const>                         onGround,
    Optional<CanStandOnPowderSnowComponent const>                 canStandOnPowderSnow,
    Optional<CanStandOnPowderSnowFromEquipmentComponent const>     canStandOnPowderSnowEquip,
    Optional<MoveInputComponent const>                            moveInput,
    AABBShapeComponent const&                                     aabb,
    ActorRotationComponent const&                                 rot,
    ActorDataFlagComponent const&                                 dataFlag,
    FallDistanceComponent&                                        fallDist,
    MobTravelComponent&                                           travel,
    StateVectorComponent&                                         state,
    IConstBlockSource const&                                      region
) {
    if (isFrozenPlayer(ctx)) {
        clearMobTravel(travel);
        freezeStateVector(state);
        return;
    }
    origin(
        ctx,
        onGround,
        canStandOnPowderSnow,
        canStandOnPowderSnowEquip,
        moveInput,
        aabb,
        rot,
        dataFlag,
        fallDist,
        travel,
        state,
        region
    );
}

LL_STATIC_HOOK(
    FlyingMoveHook,
    ll::memory::HookPriority::High,
    &DefaultMoveSystems::doFlyingPlayerMoveSystems,
    void,
    StrictEntityContext const&            ctx,
    Optional<OnGroundFlagComponent const> onGround,
    AABBShapeComponent const&             aabb,
    ActorRotationComponent const&         rot,
    MobTravelComponent&                   travel,
    StateVectorComponent&                 state,
    IConstBlockSource const&              region
) {
    if (isFrozenPlayer(ctx)) {
        clearMobTravel(travel);
        freezeStateVector(state);
        return;
    }
    origin(ctx, onGround, aabb, rot, travel, state, region);
}

// 26.32+: FinalizeMoveSystemImpl::tickFinalizeMoveSystem 已从游戏移除, hook 删除。

LL_STATIC_HOOK(
    UpdateRenderPosHook,
    ll::memory::HookPriority::High,
    &UpdateRenderPosSystem::_doUpdateRenderPosSystem,
    void,
    StrictEntityContext const&  ctx,
    StateVectorComponent const& stateVec,
    RenderPositionComponent&    renderPos
) {
    if (isFrozenPlayer(ctx)) {
        renderPos.mValue = stateVec.mPos.get();
        return;
    }
    origin(ctx, stateVec, renderPos);
}

// ============================================================
//  Hook 2: 渲染帧 — 执行相机切换 + 每帧冻结
// ============================================================
LL_TYPE_INSTANCE_HOOK(
    SetupCameraHook,
    ll::memory::HookPriority::Low,
    LevelRendererPlayer,
    &LevelRendererPlayer::setupCamera,
    void,
    mce::Camera& camera,
    float        tickDelta
) {
    // ★ 在渲染帧内执行异步切换（保证相机状态完整一致）
    if (g_toggleRequested.exchange(false, std::memory_order_acq_rel)) {
        bool target = g_toggleTarget.load(std::memory_order_acquire);
        auto ci     = ll::service::getClientInstance();
        SROO_DEBUG("[fc] SetupCameraHook: executing toggle target={} ci={}", target, ci != nullptr);
        bool ok = ci && setVanillaDebugCamera(*ci, target);
        if (ok) {
            g_toggleRetry    = 0;
            g_FreeCamEnabled = target;
            SROO_DEBUG("[fc] SetupCameraHook: toggle ok, enabled={}", g_FreeCamEnabled);
        } else if (!target) {
            // 关闭失败（相机注册表/实体暂不可用）：保留请求、下一帧重试，最多 ~5 秒。
            // 不能直接放弃：否则调试相机标记会残留在游戏侧，重进世界时表现异常。
            if (++g_toggleRetry <= 300) {
                g_toggleTarget.store(false, std::memory_order_release);
                g_toggleRequested.store(true, std::memory_order_release);
            } else {
                SROO_WARN("FreeCam: 连续 300 帧未能还原调试相机，放弃（内部状态已清理）");
                g_toggleRetry = 0;
                resetFreeCamState();
            }
        } else {
            g_toggleRetry = 0;
            SROO_DEBUG("[fc] SetupCameraHook: enable failed (see setVanillaDebugCamera)");
        }
    }

    // 冻结 pass 1：origin 前（setupCamera 可能读取玩家旋转来初始化相机）
    if (g_FreeCamEnabled) {
        freezeLocalPlayerOutputs();
    }

    // 自由相机移动：origin 前把新坐标写进 ECS 相机组件（游戏据此构建本帧渲染相机）
    bool hasFreeCamPos = false;
    if (g_FreeCamEnabled && stepFreeCamera(camera)) {
        if (auto ci = ll::service::getClientInstance()) {
            if (auto cr = ci->getCameraRegistry()) {
                if (auto* debugEntity = ownerEntity(cr->mDebugCamera)) {
                    writeCameraPosToDebugEntity(*debugEntity, g_camPos);
                    hasFreeCamPos = true;
                }
            }
        }
    }

    origin(camera, tickDelta);

    // origin 之后再写一次渲染相机：确保本帧渲染就用我们的坐标（与参考实现一致）
    if (hasFreeCamPos) {
        writeCameraPosToRenderCamera(camera, g_camPos);
    }

    // 冻结 pass 2：origin 后（setupCamera 内部可能把调试相机旋转写回玩家 ActorRotationComponent）
    if (g_FreeCamEnabled) {
        freezeLocalPlayerOutputs();
    }
}

// ============================================================
//  Hook 2.5: 相机移动向量 — 灵魂出窍期间清零
// ============================================================
// 原版调试相机自身的移动来自 CameraAPI::getCameraMovementVector（26.10 参考实现
// 就是 hook 它、把方向投影到水平面）。我们改成自己算 WASD/空格移动，
// 所以这里把方向清零，避免"我们的坐标 + 原版位移"叠加成双倍速度。
LL_TYPE_INSTANCE_HOOK(
    CameraMovementVectorHook,
    ll::memory::HookPriority::High,
    CameraAPI,
    &CameraAPI::$getCameraMovementVector,
    ICameraAPI::CameraMovementData
) {
    auto result = origin();
    if (g_FreeCamEnabled) {
        result.mDirection.get() = {0.0f, 0.0f, 0.0f};
    }
    return result;
}

// ============================================================
//  Hook 3: 发包拦截（灵魂出窍期间不把移动/交互发给服务端）
// ============================================================
// 26.51: PlayerAuthInputPacketPayload::mInputData 由 std::bitset<66> 换成 Bedrock::EnumSet<InputData,66>，
//        后者只有 insert/contains，没有 reset()。值初始化即为全 0。
// （必须写成函数模板：非模板里的 if constexpr 丢弃分支同样会被编译。）
template <class InputDataSet>
void clearInputData(InputDataSet& bits) {
    if constexpr (requires { bits.reset(); }) {
        bits.reset();          // 26.40: std::bitset
    } else {
        bits = InputDataSet{}; // 26.51: Bedrock::EnumSet
    }
}

bool filterPacket(Packet& packet) {
    auto id = packet.getId();
    if (id == MinecraftPacketIds::PlayerAction || id == MinecraftPacketIds::InventoryTransaction) {
        return false;
    }
    if (id == MinecraftPacketIds::PlayerAuthInputPacket) {
        auto& auth = static_cast<PlayerAuthInputPacket&>(packet);
        auth.mAnalogMoveVector.get() = {0.0f, 0.0f};
        auth.mMove.get()             = {0.0f, 0.0f};
        auth.mRawMoveVector.get()    = {0.0f, 0.0f};
        auth.mPosDelta.get()         = {0.0f, 0.0f, 0.0f};
        clearInputData(auth.mInputData.get());
        auth.mPlayerBlockActions.get().mActions.get().clear();
        if (g_anchorValid) {
            auth.mPos.get() = g_anchorPos;
        }
        // 锁定旋转发包：身体不跟随相机转头
        if (g_anchorRotValid) {
            auth.mRot.get() = g_anchorRot;
        }
    }
    return true;
}

LL_TYPE_INSTANCE_HOOK(
    PacketSendToServerHook,
    ll::memory::HookPriority::Normal,
    LoopbackPacketSender,
    &LoopbackPacketSender::$sendToServer,
    void,
    Packet& packet
) {
    if (g_FreeCamEnabled && !filterPacket(packet)) return;
    origin(packet);
}

LL_TYPE_INSTANCE_HOOK(
    PacketSendHook,
    ll::memory::HookPriority::Normal,
    LoopbackPacketSender,
    &LoopbackPacketSender::$send,
    void,
    Packet& packet
) {
    if (g_FreeCamEnabled && !filterPacket(packet)) return;
    origin(packet);
}

// ============================================================
//  Hook 4: GameMode 交互拦截（灵魂出窍时不破坏/不使用方块）
//  顺带：给自动补货（/ar）打"刚刚发生过使用"的时间戳 —— 补货只认这些使用事件
//  （这样"打开背包拖走/丢出物品"不会被误判成"用掉了"）。
// ============================================================
LL_TYPE_INSTANCE_HOOK(
    GMStartDestroyHook,
    ll::memory::HookPriority::Normal,
    GameMode,
    &GameMode::$startDestroyBlock,
    bool,
    BlockPos const& pos,
    uchar           face,
    bool&           destroyed
) {
    Stipuleroo::NotifyItemUsed(/*offhand=*/false);
    if (g_FreeCamEnabled) return false;
    return origin(pos, face, destroyed);
}

LL_TYPE_INSTANCE_HOOK(
    GMDestroyHook,
    ll::memory::HookPriority::Normal,
    GameMode,
    &GameMode::$destroyBlock,
    bool,
    BlockPos const& pos,
    uchar           face
) {
    Stipuleroo::NotifyItemUsed(/*offhand=*/false);
    if (g_FreeCamEnabled) return false;
    return origin(pos, face);
}

LL_TYPE_INSTANCE_HOOK(
    GMContinueDestroyHook,
    ll::memory::HookPriority::Normal,
    GameMode,
    &GameMode::$continueDestroyBlock,
    bool,
    BlockPos const& pos,
    uchar           face,
    Vec3 const&     playerPos,
    bool&           destroyed
) {
    Stipuleroo::NotifyItemUsed(/*offhand=*/false);
    if (g_FreeCamEnabled) return false;
    return origin(pos, face, playerPos, destroyed);
}

LL_TYPE_INSTANCE_HOOK(
    GMUseItemHook,
    ll::memory::HookPriority::Normal,
    GameMode,
    &GameMode::$useItem,
    bool,
    ItemStack& item,
    HandSlot   handSlot
) {
    Stipuleroo::NotifyItemUsed(handSlot == HandSlot::Offhand);
    if (g_FreeCamEnabled) return false;
    return origin(item, handSlot);
}

LL_TYPE_INSTANCE_HOOK(
    GMUseItemOnHook,
    ll::memory::HookPriority::Normal,
    GameMode,
    &GameMode::$useItemOn,
    InteractionResult,
    ItemStack&      item,
    BlockPos const& pos,
    uchar           face,
    Vec3 const&     hit,
    HandSlot        handSlot,
    Block const*    block,
    bool            firstEvent
) {
    Stipuleroo::NotifyItemUsed(handSlot == HandSlot::Offhand);
    if (g_FreeCamEnabled) return {false, false};
    return origin(item, pos, face, hit, handSlot, block, firstEvent);
}

LL_TYPE_INSTANCE_HOOK(
    GMInteractHook,
    ll::memory::HookPriority::Normal,
    GameMode,
    &GameMode::$interact,
    bool,
    Actor&      entity,
    Vec3 const& loc,
    HandSlot    handSlot
) {
    Stipuleroo::NotifyItemUsed(handSlot == HandSlot::Offhand);
    if (g_FreeCamEnabled) return false;
    return origin(entity, loc, handSlot);
}

LL_TYPE_INSTANCE_HOOK(
    GMAttackHook,
    ll::memory::HookPriority::Normal,
    GameMode,
    &GameMode::$attack,
    bool,
    Actor&      entity,
    Vec3 const& hitPosition
) {
    Stipuleroo::NotifyItemUsed(/*offhand=*/false);
    if (g_FreeCamEnabled) return false;
    return origin(entity, hitPosition);
}

// ============================================================
//  死亡 → 自动退出灵魂出窍
//  (旁路 EventBus: 本客户端上 PlayerDieEvent 不投递, 直接 hook Player::$die)
// ============================================================
class ActorDamageSource; // 引用传参, 前置声明即可

LL_TYPE_INSTANCE_HOOK(
    PlayerDieHook,
    ll::memory::HookPriority::Normal,
    Player,
    &Player::$die,
    void,
    ActorDamageSource const& source
) {
    // 说明: LL 实例 hook 的 detour 以原实例作为 this 调用 (类型上伪装为 hook 类, 运行时为 Player*)
    if (g_FreeCamEnabled) {
        if (auto ci = ll::service::getClientInstance();
            ci && ci->getLocalPlayer() == reinterpret_cast<LocalPlayer*>(this)) {
            Stipuleroo::DisableFreeCamera(reinterpret_cast<Player*>(this));
        }
    }
    origin(source);
}

// ============================================================
//  Hook RAII
// ============================================================
namespace Stipuleroo {

struct FreeCamImpl {
    ll::memory::HookRegistrar<
        RotateAndSetVelocityHook,
        DefaultMoveHook,
        FlyingMoveHook,
        UpdateRenderPosHook,
        SetupCameraHook,
        CameraMovementVectorHook,
        PacketSendToServerHook,
        PacketSendHook,
        GMStartDestroyHook,
        GMDestroyHook,
        GMContinueDestroyHook,
        GMUseItemHook,
        GMUseItemOnHook,
        GMInteractHook,
        GMAttackHook,
        PlayerDieHook>
        r;
};

std::unique_ptr<FreeCamImpl> fcImpl;

void freecameraHook(bool enable) {
    if (enable) {
        if (!fcImpl) {
            fcImpl = std::make_unique<FreeCamImpl>();
            SROO_DEBUG("FreeCam: 16 hooks installed (26.40, clang-cl)");
        }
    } else {
        if (g_FreeCamEnabled) {
            DisableFreeCamera(nullptr);
        }
        fcImpl.reset();
    }
}

} // namespace Stipuleroo

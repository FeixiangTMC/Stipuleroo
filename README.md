# Stipuleroo

English | [中文](README.zh.md)

**Stipuleroo** is a multi-purpose **client-side** mod for Minecraft Bedrock Edition.
Nothing needs to be installed on the server, so it can be used on any server — but note that
"client-side" does **not** mean "invisible": every feature acts through normal vanilla behaviour
(gear swapping, block placing, attacking, mining), so **the server does see those actions**.
Auto-bridge, auto-click/auto-mine and auto-tool are exactly the kind of behaviour server-side
anti-cheat looks for — use them only on servers that allow it.

## Features

All features can be toggled by **commands**, and every feature except `/ae` (command only) can also be bound to a **hotkey**. All hotkeys are unbound by default — set them yourself in the config file `config.json`.

### Free Camera (Out-of-Body) `/fc`

Toggle free camera mode by typing `/fc` or pressing your hotkey:

| Message | Meaning |
|---|---|
| `灵魂出窍模式已启用。` | Enabled — free flight |
| `灵魂出窍模式已禁用。` | Disabled — back in your body |

- Implemented on top of the Debug Camera
- While free-flying, your body stays frozen in place — it will not move or break blocks
- Automatically disabled on death or when leaving the world
- Client-side only: it changes your local camera and input; the server only sees that the player is standing still (not moving, breaking or interacting)

### Auto Tool `/at`

Toggle auto tool by typing `/at` or pressing your hotkey:

| Message | Meaning |
|---|---|
| `自动工具切换已启用。` | Enabled |
| `自动工具切换已禁用。` | Disabled |

- Automatically switches to the fastest tool in your hotbar when mining blocks
- Automatically switches to the highest-damage weapon when attacking entities (accounts for the Sharpness enchantment)
- Automatically disabled when leaving the world

### Auto Bridge `/ab`

Toggle auto bridge by typing `/ab` or pressing your hotkey:

| Message | Meaning |
|---|---|
| `自动搭路已启用。` | Enabled |
| `自动搭路已禁用。` | Disabled |

- When enabled, automatically places blocks beneath and in front of you
- Automatically disabled when leaving the world

### Night Vision + De-Fog `/rv`

Toggle night vision + de-fog by typing `/rv` or pressing your hotkey:

| Message | Meaning |
|---|---|
| `夜视去雾已启用。` | Enabled |
| `夜视去雾已禁用。` | Disabled |

- Permanent night vision effect — no potions needed (Overworld / Nether / End)
- Also clears underwater fog, the water overlay and lava fog
- Automatically disabled when leaving the world

### Auto Mouse `/am`

`/am` opens a menu of the modes; each mode can also have its own hotkey. Turning one on turns the previous one off, and picking the current one again turns it off.

When the menu cannot be shown — **common when connected to a remote server**: vanilla forms have to be delivered
by the server, which a client-side mod cannot do — `/am` prints the numeric commands below in chat instead;
they do exactly the same thing:

| Command | Meaning |
|---|---|
| `/am` | Open the menu (falls back to listing the numeric commands) |
| `/am 1` | Repeating left click (attack) |
| `/am 2` | Repeating right click (place / use) |
| `/am 3` | Holding left click (mining) |
| `/am 0` | Off |

Switching always prints exactly one chat line:

| Message | Meaning |
|---|---|
| `自动鼠标操作: 连续左键点击（攻击）` | Attacks whatever is under the crosshair at the configured interval |
| `自动鼠标操作: 连续右键点击（放置/使用）` | Places blocks / uses the held item at the configured interval |
| `自动鼠标操作: 持续左键长按（挖掘）` | Keeps mining whatever is under the crosshair |
| `自动鼠标操作: 已关闭` | Off |

- **Repeating left click**
- **Repeating right click**
- **Holding left click (mining)**
- Click intervals are configurable in the config file (`0.05`–`1000` seconds)
- Pauses automatically while any UI (inventory / chat / form) is open, and releases the mouse button immediately
- Automatically disabled when leaving the world or on death
- The click interval and the right-button hold time are configurable

### Auto Elytra Swap `/ae`

Type `/ae` to toggle (**command only — this feature has no hotkey**):

| Message | Meaning |
|---|---|
| `鞘翅自动切换已启用。` | Enabled |
| `鞘翅自动切换已禁用。` | Disabled |

- Pressing jump in mid-air (while not gliding) automatically equips the most durable elytra from your inventory and then tries to start gliding
- Your original chestplate is restored once you land
- Pressing jump *while* gliding means "stop gliding" — it is not mistaken for "I want to glide", so it never swaps back and forth
- If the equipped elytra is nearly broken (remaining durability ≤ `autoElytraDurability`) and a better one is in your inventory, it swaps mid-glide and resumes gliding
- Works while any client UI (inventory / chat / form) is open — the UI does not block the swap
- Relies on the server accepting an armor-slot item swap: a few servers reject it — in that case the mod only writes a warning to the log and stops (your items stay intact)
- Automatically disabled when leaving the world; whether it is on by default in the next world is controlled by `autoElytraSwitch`

## Configuration

On first load the mod generates `mods/Stipuleroo/config/config.json`:

```jsonc
// Stipuleroo 配置（支持 // 注释；游戏内改完约 2 秒自动生效，无聊天栏提示）
// 键名：A~Z 0~9 F1~F12 Space Tab Enter Shift Ctrl Alt（可加 L/R 前缀）；留空 "" = 不绑定
{
    "debugLog": false,                      // 输出诊断日志到 logs/latest.log
    "freecamKey": "",                   // 灵魂出窍      /fc
    "autoToolKey": "",                  // 自动工具      /at
    "fakeSneakKey": "",                 // 伪潜行        /fs（无效果）
    "nightVisionKey": "",               // 夜视去雾      /rv
    "autoBridgeKey": "",                // 自动搭路      /ab
    "autoMouseLeftClickKey": "",       // 自动鼠标      /am：连续左键点击（攻击）
    "autoMouseRightClickKey": "",      // 自动鼠标      /am：连续右键点击（放置/使用）
    "autoMouseHoldLeftKey": "",        // 自动鼠标      /am：持续左键长按（挖掘）
    "autoMouseLeftClickInterval": 0.20,    // 左键点击间隔（秒，0.05~1000）
    "autoMouseRightClickInterval": 0.20,   // 右键点击间隔（秒，0.05~1000）
    "autoMouseRightClickHold": 0.10,       // 右键按住时长（秒，0.01~60；被夹到 ≤ 间隔-0.01s；弓/食物等需自行调大两者）
    "autoElytraSwitch": false,          // 鞘翅智能自动切换 /ae：每次进入世界时按此值生效（局内用 /ae 切换）
    "autoElytraDurability": 10      // 鞘翅剩余耐久 ≤ 此值就换新（0~1000，默认 10；0 = 胸甲不是鞘翅就换）
}
```

| Setting | Feature | Default |
|---|---|---|
| `debugLog` | Write diagnostic logs to `logs/latest.log` (turn it on when reporting an issue) | `false` in release builds |
| `freecamKey` | Free Camera `/fc` | empty (no hotkey) |
| `autoToolKey` | Auto Tool `/at` | empty |
| `fakeSneakKey` | Fake Sneak `/fs` — since 26.32 the game removed the hook target, **no effect** | empty |
| `nightVisionKey` | Night Vision + De-Fog `/rv` | empty |
| `autoBridgeKey` | Auto Bridge `/ab` | empty |
| `autoMouseLeftClickKey` | Auto Mouse `/am`: repeating left click | empty |
| `autoMouseRightClickKey` | Auto Mouse `/am`: repeating right click | empty |
| `autoMouseHoldLeftKey` | Auto Mouse `/am`: holding left click (mining) | empty |
| `autoMouseLeftClickInterval` | Interval of repeating left click, in seconds (`0.05`–`1000`) | `0.20` |
| `autoMouseRightClickInterval` | Interval of repeating right click, in seconds (`0.05`–`1000`) | `0.20` |
| `autoMouseRightClickHold` | How long the right button is held, in seconds (`0.01`–`60`); clamped to ≤ interval−0.01 s — raise the interval too for bows/food that need a longer hold | `0.10` |
| `autoElytraSwitch` | Default state of Auto Elytra Swap `/ae`: applied on every world entry (use `/ae` to toggle at runtime) | `false` |
| `autoElytraDurability` | Swap to a new elytra when the remaining durability is ≤ this value (`0`–`1000`); `0` = swap whenever the chest slot is not an elytra | `10` |

Supported key names: `A`–`Z`, `0`–`9`, `F1`–`F12`, `Space`, `Tab`, `Enter`, `Shift`, `Ctrl`, `Alt` and their left/right variants (`LShift`/`RShift`, `LCtrl`/`RCtrl`, `LAlt`/`RAlt`).

The config file supports `//` comments and is **hot-reloaded in game**: save it while in a world and the changes apply in about 2 seconds (no chat message — check `logs/latest.log` with `debugLog` enabled). Out-of-range intervals are clamped, and a malformed file is ignored (the previous config stays active).

## Installation

1. Install the [LeviLauncher](https://github.com/LiteLDev/LeviLauncher) launcher
2. Install a **LeviLamina client** matching your game version through LeviLauncher
3. Download the release zip whose **game version matches yours** from the [Releases page](https://github.com/FeixiangTMC/Stipuleroo/releases) and import it into LeviLauncher
4. Launch the game and type the commands in chat to enable features
5. On first launch, a config file is generated at `mods/Stipuleroo/config/config.json` — configure your hotkeys there

## Building from source

Requirements: [xmake](https://xmake.io), and a **clang-cl** (LLVM) matching the target client — from game version 26.20 on, the client and LeviLamina are built with clang/LLVM, so the mod must be compiled with `clang-cl` too. Building with MSVC produces a different `entt` component type hash and silently breaks every ECS-based feature.

```powershell
.\build.ps1                            # release build (puts LLVM's bin on PATH, then configures + builds)
.\build.ps1 -Mode debug -Clean         # debug build from scratch
.\deploy.ps1 -Version 1.26.40.05       # copy the build output into a LeviLauncher version
```

The LeviLamina version the mod is currently built against lives in `xmake.lua` and `tooth.json` (change both when moving to a new game version). Output: `bin/Stipuleroo/{manifest.json, Stipuleroo.dll}`.

## License

GPL-3.0 © FeixiangTMC

#pragma once

#include <cstdint>
#include <filesystem>
#include <string>

struct StipulerooConfig {
    std::string freecamKey     = ""; // 灵魂出窍快捷键
    std::string autoToolKey    = ""; // 自动工具快捷键
    std::string fakeSneakKey   = ""; // 伪潜行快捷键
    std::string nightVisionKey = ""; // 夜视去雾快捷键
    std::string autoBridgeKey  = ""; // 自动搭路快捷键

    // ---- 自动鼠标操作（/am）----
    std::string autoMouseLeftClickKey  = ""; // 连续左键点击（攻击）
    std::string autoMouseRightClickKey = ""; // 连续右键点击（放置/使用）
    std::string autoMouseHoldLeftKey   = ""; // 持续左键长按（挖掘）

    // 点击间隔（秒），有效范围 0.05 ~ 1000（超出会被夹紧到边界）
    // 右键间隔 = 点击节拍：每多少秒“按下”一次（0.05 = 最快 20 次/秒）
    double autoMouseLeftClickInterval  = 0.20;
    double autoMouseRightClickInterval = 0.20;

    // 右键“按住”时长（秒），有效范围 0.01 ~ 60。
    // 与「右键间隔」是两条互不干扰的时间线：间隔决定点击节拍，按住决定每次按多久。
    // 按住会被夹到 ≤ 间隔-0.01s（否则一直按住、无法连点，也就达不到设定频率）。
    // 需要蓄力/食用的物品（弓/弩/三叉戟/食物/药水）：自行把按住调到所需时长，
    // 并把间隔调到 ≥ 按住+0.01s 即可（模块不再替玩家自动判断物品行为）。
    // 默认 0.10s：配合默认间隔 0.20s 不冲突（若默认取 0.20 会被本约束夹紧并误报提醒）
    double autoMouseRightClickHold = 0.10;

    // ---- 鞘翅智能自动切换（/ae）----
    // 空中二段跳（想滑翔）时：胸甲槽不是鞘翅、或鞘翅剩余耐久 ≤ 阈值 → 自动换上背包里最好的鞘翅；
    // 落地后**总是**把原胸甲换回（原胸甲为空、或本身就是旧鞘翅时不脱鞘翅）。滑翔中只在"耐久到阈值
    // 且背包里有更好的一把"时才换（换好会立刻补一次起飞）。换装绝不会在滑翔中把鞘翅摘掉不管。
    bool autoElytraSwitch     = false; // 默认开关：每次进入世界时按此值生效（局内可用 /ae 切换）
    int  autoElytraDurability = 10;    // 剩余耐久 ≤ 此值就换新（有效范围 0 ~ 1000）

#ifdef STIPULEROO_DEBUG_BUILD
    bool debugLog = true;  // 调试构建：默认输出诊断日志
#else
    bool debugLog = false; // 正式版：默认静默（排查问题时改为 true）
#endif

    static StipulerooConfig& get();

    void load(std::filesystem::path const& path);
    // 局内热重载：文件必须存在且能解析；成功时以文件内容为准（缺省项回落默认值）
    bool reload(std::filesystem::path const& path);
    void save(std::filesystem::path const& path) const;

    int getFreecamKeyCode() const;
    int getAutoToolKeyCode() const;
    int getFakeSneakKeyCode() const;
    int getNightVisionKeyCode() const;
    int getAutoBridgeKeyCode() const;

    int getAutoMouseLeftClickKeyCode() const;
    int getAutoMouseRightClickKeyCode() const;
    int getAutoMouseHoldLeftKeyCode() const;

    // 夹紧后的点击间隔（毫秒）：下限 50ms(0.05s)、上限 1000000ms(1000s)
    int getAutoMouseLeftClickIntervalMs() const;
    int getAutoMouseRightClickIntervalMs() const;
    // 夹紧后的右键按住时长（毫秒）：下限 50ms(0.05s)、上限 60000ms(60s)
    int getAutoMouseRightClickHoldMs() const;
};

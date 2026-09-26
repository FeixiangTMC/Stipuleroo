#pragma once

#include <cstdint>
#include <filesystem>
#include <string>

// ============================================================
//  配置文件（mods/Stipuleroo/config/config.json）
// ============================================================
//  统一命名约定（2026-09 起）：
//    · 快捷键字段一律以 `Key`     结尾（如 autoRestockKey），空串 "" = 不绑定；
//    · "每次进入世界时的默认开关"一律以 `Default` 结尾（如 autoRestockDefault）。
//    · **没有** `xxxDefault` 的功能 = 每次进入世界一律关闭，只能局内手动开：
//      灵魂出窍 /fc、自动搭路 /ab、自动鼠标操作 /am。
//      有 `xxxDefault` 的功能 = 进世界时按该值生效，局内可用命令/快捷键切换。
//
//  本结构体的成员顺序 == config.json 里的字段顺序（按功能分块），
//  改配置模板（Config.cpp 的 save()）时照着这里对照即可；
//  运行期开关的统一调度在 Features.h（功能表）。
// ============================================================
struct StipulerooConfig {
    // ========== 通用 ==========
    // 输出诊断日志到 logs/latest.log（正式版默认关闭；排查问题时改为 true，改完约 2 秒生效）
#ifdef STIPULEROO_DEBUG_BUILD
    bool debugLog = true;  // 调试构建：默认输出诊断日志
#else
    bool debugLog = false; // 正式版：默认静默
#endif

    // ========== 灵魂出窍（/fc）—— 进世界恒关 ==========
    std::string freecamKey = ""; // 快捷键

    // ========== 自动搭路（/ab）—— 进世界恒关 ==========
    std::string autoBridgeKey = ""; // 快捷键

    // ========== 自动鼠标操作（/am）—— 进世界恒关；三种模式互斥 ==========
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

    // ========== 自动工具（/at）==========
    std::string autoToolKey     = "";    // 快捷键
    bool        autoToolDefault = false; // 进入世界时的默认开关

    // ========== 伪潜行（/fs）==========
    // 26.32 起游戏移除了挂点，命令与快捷键保留但**无实际效果**。
    std::string fakeSneakKey     = "";    // 快捷键
    bool        fakeSneakDefault = false; // 进入世界时的默认开关

    // ========== 夜视去雾（/rv）==========
    std::string nightVisionKey     = "";    // 快捷键
    bool        nightVisionDefault = false; // 进入世界时的默认开关

    // ========== 鞘翅智能自动切换（/ae）==========
    // 空中二段跳（想滑翔）时：胸甲槽不是鞘翅、或鞘翅剩余耐久 ≤ 阈值 → 自动换上背包里最好的鞘翅；
    // 落地后**总是**把原胸甲换回（原胸甲为空、或本身就是旧鞘翅时不脱鞘翅）。滑翔中只在"耐久到阈值
    // 且背包里有更好的一把"时才换（换好会立刻补一次起飞）。换装绝不会在滑翔中把鞘翅摘掉不管。
    std::string autoElytraKey     = "";    // 快捷键
    bool        autoElytraDefault = false; // 进入世界时的默认开关
    int         autoElytraDurability = 10; // 剩余耐久 ≤ 此值就换新（有效范围 0 ~ 1000）

    // ========== 自动补货（/ar）==========
    // 手上（主手 = 当前选中快捷栏槽）或副手的物品**被耗尽**后，自动补同款到手上：
    //   方块/消耗品整叠用完、工具有耐久耗尽消失、副手不死图腾被消耗 —— 都会自动补。
    // 同款在快捷栏其它槽 → 直接切槽（不发网络包）；只在背包里 → 发一次背包交易换过来。
    std::string autoRestockKey     = "";   // 快捷键
    bool        autoRestockDefault = false; // 进入世界时的默认开关

    // "沉降"等待（毫秒，0~2000）：手上物品被用掉后，**等这么久再补货**。
    // 为什么要有：玩家的"使用"要随 PlayerAuthInputPacket 在那个游戏 tick 末尾才发出去，
    // 客户端对同一个点击的处理还会跨到下一个 tick；我们的补货交易若抢在前面发到服务端，
    // 服务端那一格还是原物品 → 整笔交易被拒绝 → 客户端把手上的物品回滚
    //（实测现象：连续投掷喷溅药水"卡手"）。
    // 副作用：用掉物品后手会空这么久（药水感觉不到；方块/工具若恰好在这段时间内又点一次会白点一次）。
    // 调大更保险、调小更跟手；0 = 立刻补。一般不需要改。
    int autoRestockSettleMs = 120;

    // ========== 移除挖掘冷却（/fm）==========
    // 移除基岩版的"挖掘自我限速"：秒破方块恢复 1 块/gt（20 块/秒 ≈ 7.2 万/小时）；
    // 非秒破方块去掉破坏后额外的 ~250ms 冷却。机制与边界见 FastMine.cpp 的文件头。
    // ⚠ **只在你是主机的世界里生效**（单人 / 局域网主机 / 自己开服）：连远程服务器时，
    //    决定方块真正消失的那份进度在服务端进程里，客户端改不到 —— 模组会自动检测并**不介入**。
    // 创造 / 旁观模式同样不介入（原版在那里有自己的破坏节流）。
    std::string fastMineKey     = "";    // 快捷键
    bool        fastMineDefault = false; // 进入世界时的默认开关

    static StipulerooConfig& get();

    void load(std::filesystem::path const& path);
    // 局内热重载：文件必须存在且能解析；成功时以文件内容为准（缺省项回落默认值）
    bool reload(std::filesystem::path const& path);
    void save(std::filesystem::path const& path) const;

    // 夹紧后的自动鼠标时间参数（毫秒）—— 自动鼠标模块现读现用，热重载后立刻生效
    int getAutoMouseLeftClickIntervalMs() const;  // 0.05s ~ 1000s
    int getAutoMouseRightClickIntervalMs() const; // 0.05s ~ 1000s
    int getAutoMouseRightClickHoldMs() const;     // 0.01s ~ 60s
};

// 键名 → 虚拟键码（-1 = 未绑定或无法识别）。键名表见 Config.cpp 的 kKeyNameMap。
int keyNameToCode(std::string const& name);

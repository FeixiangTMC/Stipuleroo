#include "Config.h"

#include "ll/api/Config.h"
#include "ll/api/io/FileUtils.h"
#include "ll/api/io/Logger.h"
#include "ll/api/mod/NativeMod.h"

#include <Windows.h>
#include <cmath>
#include <string>
#include <unordered_map>
#include <vector>

// 该文件独立于 Global.h（避免 Config 反向依赖），日志直接用原生 Logger
#define SROO_ERROR(...) ::ll::mod::NativeMod::current()->getLogger().error(__VA_ARGS__)
#define SROO_WARN(...)  ::ll::mod::NativeMod::current()->getLogger().warn(__VA_ARGS__)

StipulerooConfig& StipulerooConfig::get() {
    static StipulerooConfig instance;
    return instance;
}

// 点击间隔（秒）夹紧：有效范围 0.05 ~ 1000，非法值回落到默认 0.2
static double clampInterval(double v) {
    if (!std::isfinite(v)) return 0.20;
    if (v < 0.05) return 0.05;
    if (v > 1000.0) return 1000.0;
    return v;
}

// 右键按住时长（秒）夹紧：有效范围 0.01 ~ 60，非法值回落到默认 0.2。
// 下限取 0.01（而不是 0.05）：间隔最小 0.05s 时，按住合法上限是 0.04s，
// 若下限设 0.05 会把玩家写对的 0.04 又抬回 0.05，进而触发"被夹紧"的误报提醒。
static double clampHold(double v) {
    if (!std::isfinite(v)) return 0.20;
    if (v < 0.01) return 0.01;
    if (v > 60.0) return 60.0;
    return v;
}

// 解析时记录下来的"文件里缺失 / 类型不对"的配置项。
// 不做"记住旧版本字段名"这种事：只要本版本的任何一项没读到，就说明这份文件不是本版本生成的
// （旧配置少了新增项、或者被手改坏了），提示玩家删掉重新生成即可。
using MissingFields = std::vector<std::string>;

static void warnMissingFields(MissingFields const& missing, std::filesystem::path const& path) {
    if (missing.empty()) return;
    std::string list;
    for (auto const& key : missing) {
        if (!list.empty()) list += ", ";
        list += key;
    }
    SROO_WARN(
        "Config: {} 有 {} 项配置没读到（缺失或类型不对：{}）—— 若这是一份旧版本生成的配置，"
        "删掉该文件让模组重新生成即可；本次这些项按默认值生效",
        path.filename().string(),
        missing.size(),
        list
    );
}

// 把一个 JSON 文本解析进配置对象；成功返回 true（缺省/类型不符的项保持对象原有取值）。
// 允许 // 与 /* */ 注释（ignore_comments = true），因此生成的文件可以带说明注释。
// 文件里多出来的字段（例如把某项注释掉后又补了新的）会被忽略，不影响解析。
static bool parseInto(StipulerooConfig& cfg, std::string const& content, MissingFields* missing = nullptr) {
    try {
        auto j = nlohmann::ordered_json::parse(content, nullptr, true, true);

        // 没取到值的项（键不存在 / 类型不符）记一笔，由调用方提示玩家
        auto note = [missing](char const* key) {
            if (missing) missing->emplace_back(key);
        };
        // 四个取值助手：读到了就写进配置对象，否则记一笔（对象保持原有取值）
        auto str = [&](char const* key, std::string& out) {
            if (j.contains(key) && j[key].is_string()) out = j[key].get<std::string>();
            else note(key);
        };
        auto flag = [&](char const* key, bool& out) {
            if (j.contains(key) && j[key].is_boolean()) out = j[key].get<bool>();
            else note(key);
        };
        auto real = [&](char const* key, double& out, double (*clampFn)(double)) {
            if (j.contains(key) && j[key].is_number()) out = clampFn(j[key].get<double>());
            else note(key);
        };
        auto integer = [&](char const* key, int& out, int lo, int hi) {
            if (j.contains(key) && j[key].is_number_integer()) {
                int const v = j[key].get<int>();
                out         = v < lo ? lo : (v > hi ? hi : v);
            } else {
                note(key);
            }
        };

        // ---- 通用 ----
        flag("debugLog", cfg.debugLog);

        // ---- 快捷键（空串 = 不绑定）----
        str("freecamKey", cfg.freecamKey);
        str("autoBridgeKey", cfg.autoBridgeKey);
        str("autoMouseLeftClickKey", cfg.autoMouseLeftClickKey);
        str("autoMouseRightClickKey", cfg.autoMouseRightClickKey);
        str("autoMouseHoldLeftKey", cfg.autoMouseHoldLeftKey);
        str("autoToolKey", cfg.autoToolKey);
        str("fakeSneakKey", cfg.fakeSneakKey);
        str("nightVisionKey", cfg.nightVisionKey);
        str("autoElytraKey", cfg.autoElytraKey);
        str("autoRestockKey", cfg.autoRestockKey);
        str("fastMineKey", cfg.fastMineKey);

        // ---- 进世界默认开关（没有对应字段的功能 = 每次进世界一律关闭）----
        flag("autoToolDefault", cfg.autoToolDefault);
        flag("fakeSneakDefault", cfg.fakeSneakDefault);
        flag("nightVisionDefault", cfg.nightVisionDefault);
        flag("autoElytraDefault", cfg.autoElytraDefault);
        flag("autoRestockDefault", cfg.autoRestockDefault);
        flag("fastMineDefault", cfg.fastMineDefault);

        // ---- 各功能参数 ----
        real("autoMouseLeftClickInterval", cfg.autoMouseLeftClickInterval, clampInterval);
        real("autoMouseRightClickInterval", cfg.autoMouseRightClickInterval, clampInterval);
        real("autoMouseRightClickHold", cfg.autoMouseRightClickHold, clampHold);
        integer("autoElytraDurability", cfg.autoElytraDurability, 0, 1000);
        integer("autoRestockSettleMs", cfg.autoRestockSettleMs, 0, 2000);

        // ---- 硬性约束：右键「按住」不得大于「点击间隔」 ----
        // 按住 > 间隔 时，"松开"永远赶不上下一次"按下"，连点会直接失效
        //（最快 20 次/秒要求间隔 0.05s，此时按住最多 0.04s）。
        // 统一夹紧到 间隔-0.01s；提示只写日志与 `/am` 表单（运行期 computeHoldCycle 会再夹一次兜底）。
        if (cfg.autoMouseRightClickHold > cfg.autoMouseRightClickInterval - 0.01) {
            double const old            = cfg.autoMouseRightClickHold;
            cfg.autoMouseRightClickHold = std::max(0.01, cfg.autoMouseRightClickInterval - 0.01);
            SROO_WARN(
                "Config: autoMouseRightClickHold ({:.2f}s) 大于 autoMouseRightClickInterval ({:.2f}s)，"
                "已夹紧为 {:.2f}s（按住必须 ≤ 间隔-0.01s）",
                old,
                cfg.autoMouseRightClickInterval,
                cfg.autoMouseRightClickHold
            );
        }
        return true;
    } catch (...) {
        return false;
    }
}

void StipulerooConfig::load(std::filesystem::path const& path) {
    if (!std::filesystem::exists(path)) {
        std::filesystem::create_directories(path.parent_path());
        save(path); // 首次生成：带注释的模板
        return;
    }
    auto content = ll::file_utils::readFile(path);
    if (!content || content->empty()) return;
    MissingFields missing;
    if (!parseInto(*this, *content, &missing)) { // 解析失败：保持默认值，**不覆盖**用户的文件
        SROO_WARN(
            "Config: {} 解析失败（JSON 语法错误？），本次启动将使用默认配置；请检查该文件（注意每条之后是否有逗号）",
            path.string()
        );
        return;
    }
    warnMissingFields(missing, path); // 旧版本生成的配置少了新增项 → 提示删掉重新生成
}

// 局内热重载：以文件为唯一来源（先回到默认值再解析），失败时保持当前配置不变
bool StipulerooConfig::reload(std::filesystem::path const& path) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) return false;
    auto content = ll::file_utils::readFile(path);
    if (!content || content->empty()) return false;
    StipulerooConfig fresh{}; // 默认值
    MissingFields   missing;
    if (!parseInto(fresh, *content, &missing)) return false;
    *this = fresh;
    warnMissingFields(missing, path);
    return true;
}

// JSON 字符串转义（键名只会是简单标识符，但用户可能手改成别的字符）
static std::string jsonEscape(std::string const& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        switch (c) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            out += c;
        }
    }
    return out;
}

// 写出带 // 注释、真正换行的配置文件（不是把说明塞进一个 _comment 字符串里）。
// 解析端用 nlohmann 的 ignore_comments 读回，所以这是合法的“JSONC”。
//
// 排版约定（2026-09 重新设计）：
//   · **按功能分块**：每个功能一节（==== 标题 ====），快捷键 / 默认开关 / 参数都放在同一节里，
//     一眼看完一个功能，不用在全文件里来回找；
//   · 行尾注释统一对齐到同一列（kCommentColumn），字段名长短不一时也能竖着扫；
//   · 字段顺序 = StipulerooConfig 的成员顺序（见 Config.h）。
// 注释策略：文件头几行说清规则，每个字段后面跟一句行尾注释 —— 尽量短，方便直接改值。
// 写法说明：中间每条字段后带逗号，**只有最后一条（fastMineDefault）不带**
// （JSON 不允许尾随逗号，nlohmann 也不接受）。新增/移动字段时别忘了把逗号挪到新的"最后一条"。
void StipulerooConfig::save(std::filesystem::path const& path) const {
    std::string t;
    t.reserve(3072);

    t += "// Stipuleroo 配置（支持 // 注释；改完约 2 秒自动生效，无聊天栏提示，不用重启游戏）\n";
    t += "// 键名：A~Z 0~9 F1~F12 Space Tab Enter Shift Ctrl Alt（可加 L/R 前缀）；留空 \"\" = 不绑定\n";
    t += "// 命名：Key = 快捷键（改完约 2 秒即生效）；Default = 每次进入世界时的默认开关（局内用命令/快捷键切换）\n";
    t += "// 没有 Default 的功能（/fc 灵魂出窍、/ab 自动搭路、/am 自动鼠标操作）每次进世界一律关闭\n";
    t += "{\n";

    // 写一行字段：值 + 逗号，再把行尾注释对齐到固定列
    auto field = [&t](
                     std::string const& key,
                     std::string const& value,
                     std::string const& comment,
                     bool               last = false
                 ) {
        std::string line = fmt::format("    \"{}\": {}{}", key, value, last ? "" : ",");
        constexpr std::size_t kCommentColumn = 48;
        line.append(line.size() < kCommentColumn ? kCommentColumn - line.size() : 1, ' ');
        line += "// ";
        line += comment;
        line += '\n';
        t += line;
    };
    // 功能分节标题（第一节前面不加空行）
    auto section = [&t](std::string const& title, bool first = false) {
        if (!first) t += '\n';
        t += fmt::format("    // ==================== {} ====================\n", title);
    };
    auto boolean = [](bool v) { return std::string{v ? "true" : "false"}; };
    auto quoted  = [](std::string const& s) { return fmt::format("\"{}\"", jsonEscape(s)); };

    section("通用", true);
    field("debugLog", boolean(debugLog), "输出诊断日志到 logs/latest.log（反馈问题时打开）");

    section("灵魂出窍 /fc —— 每次进世界一律关闭");
    field("freecamKey", quoted(freecamKey), "快捷键");

    section("自动搭路 /ab —— 每次进世界一律关闭");
    field("autoBridgeKey", quoted(autoBridgeKey), "快捷键");

    section("自动鼠标操作 /am —— 每次进世界一律关闭（三种模式互斥）");
    field("autoMouseLeftClickKey", quoted(autoMouseLeftClickKey), "快捷键：连续左键点击（攻击）");
    field("autoMouseRightClickKey", quoted(autoMouseRightClickKey), "快捷键：连续右键点击（放置/使用）");
    field("autoMouseHoldLeftKey", quoted(autoMouseHoldLeftKey), "快捷键：持续左键长按（挖掘）");
    field(
        "autoMouseLeftClickInterval",
        fmt::format("{:.2f}", autoMouseLeftClickInterval),
        "左键点击间隔（秒，0.05~1000）"
    );
    field(
        "autoMouseRightClickInterval",
        fmt::format("{:.2f}", autoMouseRightClickInterval),
        "右键点击间隔（秒，0.05~1000）"
    );
    field(
        "autoMouseRightClickHold",
        fmt::format("{:.2f}", autoMouseRightClickHold),
        "右键按住时长（秒，0.01~60；自动夹到 ≤ 间隔-0.01s；弓/食物等请自行调大两者）"
    );

    section("自动工具 /at");
    field("autoToolKey", quoted(autoToolKey), "快捷键");
    field("autoToolDefault", boolean(autoToolDefault), "进入世界时的默认开关");

    section("伪潜行 /fs（无效果）");
    field("fakeSneakKey", quoted(fakeSneakKey), "快捷键");
    field("fakeSneakDefault", boolean(fakeSneakDefault), "进入世界时的默认开关");

    section("夜视去雾 /rv");
    field("nightVisionKey", quoted(nightVisionKey), "快捷键");
    field("nightVisionDefault", boolean(nightVisionDefault), "进入世界时的默认开关");

    section("鞘翅自动切换 /ae");
    field("autoElytraKey", quoted(autoElytraKey), "快捷键");
    field("autoElytraDefault", boolean(autoElytraDefault), "进入世界时的默认开关");
    field(
        "autoElytraDurability",
        fmt::format("{}", autoElytraDurability),
        "剩余耐久 ≤ 此值就换新（0~1000；0 = 胸甲不是鞘翅就换）"
    );

    section("自动补货 /ar");
    field("autoRestockKey", quoted(autoRestockKey), "快捷键");
    field("autoRestockDefault", boolean(autoRestockDefault), "进入世界时的默认开关");
    field(
        "autoRestockSettleMs",
        fmt::format("{}", autoRestockSettleMs),
        "用掉物品后等多少毫秒再补货（0~2000；0=立刻补；一般不用改）"
    );

    section("移除挖掘冷却 /fm");
    field("fastMineKey", quoted(fastMineKey), "快捷键");
    field(
        "fastMineDefault",
        boolean(fastMineDefault),
        "进入世界时的默认开关",
        true // 最后一条：不带逗号
    );

    t += "}\n";

    // 自检：模板必须能被解析、且本版本所有配置项都写全，才允许落盘 —— 否则用户会拿到一个
    // 读不进去 / 缺项的配置文件（而且这种失败是静默的：读不到就回落到默认值）。
    {
        StipulerooConfig probe{};
        MissingFields    missing;
        if (!parseInto(probe, t, &missing) || !missing.empty()) {
            SROO_ERROR(
                "Config: 生成的 config.json 模板无法解析或缺少 {} 项配置，已改为写入最小可用配置，请反馈该问题",
                missing.size()
            );
            t = "// Stipuleroo 配置（模板生成失败，已写入最小可用配置：所有项均为默认值）\n{\n}\n";
        }
    }

    ll::file_utils::writeFile(path, t);
}

static const std::unordered_map<std::string, int> kKeyNameMap = {
    {"Space",  VK_SPACE},
    {"Tab",    VK_TAB},
    {"Enter",  VK_RETURN},
    {"Return", VK_RETURN},
    {"Shift",  VK_LSHIFT},   {"LShift", VK_LSHIFT},   {"RShift", VK_RSHIFT},
    {"Ctrl",   VK_LCONTROL}, {"LCtrl",  VK_LCONTROL}, {"RCtrl",  VK_RCONTROL},
    {"Alt",    VK_LMENU},    {"LAlt",   VK_LMENU},    {"RAlt",   VK_RMENU},
    {"F1",  VK_F1},  {"F2",  VK_F2},  {"F3",  VK_F3},  {"F4",  VK_F4},
    {"F5",  VK_F5},  {"F6",  VK_F6},  {"F7",  VK_F7},  {"F8",  VK_F8},
    {"F9",  VK_F9},  {"F10", VK_F10}, {"F11", VK_F11}, {"F12", VK_F12},
};

int keyNameToCode(std::string const& name) {
    if (name.empty()) return -1;
    if (name.size() == 1) {
        char c = name[0];
        if (c >= 'A' && c <= 'Z') return (int)c;
        if (c >= 'a' && c <= 'z') return (int)toupper(c);
        if (c >= '0' && c <= '9') return (int)c;
        return -1;
    }
    auto it = kKeyNameMap.find(name);
    return it != kKeyNameMap.end() ? it->second : -1;
}

// ---- 自动鼠标模块用的"已夹紧毫秒值" ----
static int intervalToMs(double seconds) {
    double const s = clampInterval(seconds);
    return static_cast<int>(s * 1000.0 + 0.5);
}

static int holdToMs(double seconds) {
    double const s = clampHold(seconds);
    return static_cast<int>(s * 1000.0 + 0.5);
}

int StipulerooConfig::getAutoMouseLeftClickIntervalMs() const { return intervalToMs(autoMouseLeftClickInterval); }
int StipulerooConfig::getAutoMouseRightClickIntervalMs() const { return intervalToMs(autoMouseRightClickInterval); }
int StipulerooConfig::getAutoMouseRightClickHoldMs() const { return holdToMs(autoMouseRightClickHold); }

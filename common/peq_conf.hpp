// Shared PEQ config file format (used by GUI; engine's engine/config.hpp parses the same)
//
//   "# L=R" | "# L/R"         channel mode comment (missing = L=R)
//   bypass 0|1                EQ master bypass
//   preamp <dB>               L (or global in L=R) preamp
//   preampR <dB>              R preamp (L/R mode)
//   output_name <name...>     real output device (may contain spaces)
//   restore_name <name...>    「掉线前设备」：失联自动降级后记下原设备；它重连回来就自动切回去。
//                             用户手动选了别的设备 ⇒ 这个值被改写成那个设备（与当前相同 ⇒ 永不触发）
//   channel L | channel R     band lines belong to that channel (L/R mode)
//   <type> <freq> <gain> <q> <enabled>      band line
#pragma once
#include "../engine/biquad.hpp"
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace peqconf {

struct Band {
    bool   enabled = true;
    FilterType type = FilterType::Peaking;
    double freq   = 1000.0;
    double gainDB = 0.0;
    double q      = 1.0;
};

struct Conf {
    bool bypass = false;
    bool lrMode = false;               // true = L/R independent
    float preampDb[2] = {0.0f, 0.0f};
    std::string outputName;            // real output device (engine hot-switches on change)
    // 「掉线前设备」（设备掉线自动降级后记下）；重连回来就自动恢复。
    // 语义：restoreName 与 outputName **不同** 时才是一次待执行的恢复；相同 = 惰性记录
    // （用户手动选过设备后就是这种状态，永远不会误生效）。
    std::string restoreName;
    std::vector<Band> ch[2];           // [0]=L, [1]=R (mirror of L in L=R mode)
    int hueIdx = 0;                    // GUI: phosphor theme index (persisted for restarts)
    int rngIdx = 3;                    // GUI: FR y-axis range index (±24dB default)
    int debugLogging = 0;              // GUI: 1 = 调试日志写 ~/.vfdpeq_gui.debug.log，0 = 丢弃（/dev/null）
};

inline void trimInPlace(std::string& s) {
    const char* ws = " \t\r\n";
    size_t b = s.find_first_not_of(ws);
    size_t e = s.find_last_not_of(ws);
    s = (b == std::string::npos) ? "" : s.substr(b, e - b + 1);
}

inline Conf load(const char* path) {
    Conf c;
    FILE* f = fopen(path, "r");
    if (!f) return c;
    int cur = 0;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        if (line[0] == '#') {
            if (strncmp(line, "# L/R", 5) == 0) c.lrMode = true;
            else if (strncmp(line, "# L=R", 5) == 0) c.lrMode = false;
            continue;
        }
        if (line[0] == '\n' || line[0] == '\0') continue;
        if (strncmp(line, "bypass", 6) == 0) {
            int v = 0;
            if (sscanf(line + 6, "%d", &v) == 1) c.bypass = (v != 0);
            continue;
        }
        if (strncmp(line, "preampR", 7) == 0) {
            float v = 0;
            if (sscanf(line + 7, "%f", &v) == 1) c.preampDb[1] = v;
            continue;
        }
        if (strncmp(line, "preamp", 6) == 0) {
            float v = 0;
            if (sscanf(line + 6, "%f", &v) == 1) c.preampDb[0] = v;
            continue;
        }
        if (strncmp(line, "output_name", 11) == 0) {
            std::string s = line + 11;
            trimInPlace(s);
            c.outputName = s;
            continue;
        }
        if (strncmp(line, "restore_name", 12) == 0) {
            std::string s = line + 12;
            trimInPlace(s);
            c.restoreName = s;
            continue;
        }
        if (strncmp(line, "hue", 3) == 0) {
            int v = 0;
            if (sscanf(line + 3, "%d", &v) == 1) c.hueIdx = v;
            continue;
        }
        if (strncmp(line, "debug_logging", 13) == 0) {
            int v = 0;
            if (sscanf(line + 13, "%d", &v) == 1) c.debugLogging = v ? 1 : 0;
        }
        if (strncmp(line, "rng", 3) == 0) {
            int v = 0;
            if (sscanf(line + 3, "%d", &v) == 1) c.rngIdx = v;
            continue;
        }
        if (strncmp(line, "channel", 7) == 0) {
            char side[8] = "";
            if (sscanf(line + 7, "%7s", side) == 1) cur = (side[0] == 'R' || side[0] == 'r') ? 1 : 0;
            continue;
        }
        char type[32] = "";
        double freq = 0, gain = 0, q = 1.0;
        int enabled = 1;
        if (sscanf(line, "%31s %lf %lf %lf %d", type, &freq, &gain, &q, &enabled) < 3) continue;
        Band b;
        b.enabled = enabled != 0;
        b.freq    = freq;
        b.gainDB  = gain;
        b.q       = q > 0.05 ? q : 0.05;
        if      (strcmp(type, "lowshelf")  == 0) b.type = FilterType::LowShelf;
        else if (strcmp(type, "highshelf") == 0) b.type = FilterType::HighShelf;
        else                                     b.type = FilterType::Peaking;
        c.ch[cur].push_back(b);
    }
    fclose(f);
    if (!c.lrMode) c.ch[1] = c.ch[0];
    return c;
}

// 保证每声道至少有 slots 段：缺的补上（新增段默认 enabled=false，除非在前 enabledDefault 段之内）。
// 用途：面板支持 13 段、默认只开前 10 段——老用户的 10 段 conf 不会被抢改，
// 只是多出 3 行“可启用但默认关”的槽位；全新用户则得到 13 段、前 10 段开。
// 返回本次补了几段（0 = 无需变动）。
inline int ensureBandSlots(Conf& c, int slots, int enabledDefault) {
    if (slots <= 0) return 0;
    auto pad = [&](std::vector<Band>& v) {
        int added = 0;
        for (int i = (int)v.size(); i < slots; ++i) {
            Band b;
            b.enabled = (i < enabledDefault);
            v.push_back(b);
            ++added;
        }
        return added;
    };
    int added = pad(c.ch[0]);
    if (c.lrMode) pad(c.ch[1]);
    else          c.ch[1] = c.ch[0];   // L=R：R 侧镜像 L
    return added;
}

inline bool save(const char* path, const Conf& c) {
    FILE* f = fopen(path, "w");
    if (!f) return false;
    fprintf(f, "# VfdPEQ config - hot-reloaded by the engine\n");
    fprintf(f, c.lrMode ? "# L/R\n" : "# L=R\n");
    fprintf(f, "bypass %d\n", c.bypass ? 1 : 0);
    fprintf(f, "preamp %.2f\n", c.preampDb[0]);
    if (c.lrMode) fprintf(f, "preampR %.2f\n", c.preampDb[1]);
    if (!c.outputName.empty()) fprintf(f, "output_name %s\n", c.outputName.c_str());
    if (!c.restoreName.empty()) fprintf(f, "restore_name %s\n", c.restoreName.c_str());
    fprintf(f, "hue %d\n", c.hueIdx);
    fprintf(f, "rng %d\n", c.rngIdx);
    fprintf(f, "debug_logging %d\n", c.debugLogging);
    const int last = c.lrMode ? 1 : 0;
    for (int side = 0; side <= last; ++side) {
        if (c.lrMode) fprintf(f, "channel %s\n", side == 0 ? "L" : "R");
        for (const auto& b : c.ch[side]) {
            fprintf(f, "%-9s %8.1f %6.2f %5.2f %d\n",
                    b.type == FilterType::LowShelf ? "lowshelf" :
                    b.type == FilterType::HighShelf ? "highshelf" : "peaking",
                    b.freq, b.gainDB, b.q, b.enabled ? 1 : 0);
        }
    }
    fclose(f);
    return true;
}

} // namespace peqconf

// tools/test_peq_conf.cpp —— 配置层验收（restore_name「掉线前设备」相关）
//
// 编译运行（仓库根目录）：
//   clang++ -std=c++20 -O2 -I. tools/test_peq_conf.cpp -o /tmp/t_conf && /tmp/t_conf
//
// 判据：
//   ① restore_name 能存能读（含空格 / 中文设备名），且与 output_name 互不串扰
//   ② 只写非空值：没掉线过的用户 conf 里不会多出一行垃圾
//   ③ 引擎侧解析器**不会**把 restore_name 当成一条 biquad band（这是真踩过的坑：
//      设备名若碰巧能被 %lf 解析成 3 个数，就会被当成 EQ 频段）
//   ④ 引擎仍能正常解析同一份文件里的其他字段（band / preamp / output_name / debug_logging）
#include "../common/peq_conf.hpp"
#include "../engine/config.hpp"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>

static int g_fail = 0;
static void check(bool ok, const char* what) {
    printf("  %s %s\n", ok ? "[PASS]" : "[FAIL]", what);
    if (!ok) ++g_fail;
}

static std::string slurp(const char* path) {
    std::ifstream f(path);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}
static bool hasLine(const std::string& text, const std::string& needle) {
    return text.find(needle) != std::string::npos;
}

int main() {
    printf("== peq_conf / restore_name ==\n");
    const char* path = "/tmp/t_peq_conf.conf";

    // ① 往返：带空格 + 中文的设备名
    {
        peqconf::Conf c;
        c.outputName  = "MacBook Air扬声器";
        c.restoreName = "DX1 II (USB)";
        c.preampDb[0] = -3.25f;
        c.hueIdx = 2; c.rngIdx = 1; c.debugLogging = 0;
        peqconf::Band b; b.freq = 550.0; b.gainDB = 4.0; b.q = 1.2; c.ch[0].push_back(b);
        if (!peqconf::save(path, c)) { printf("save failed\n"); return 2; }
        const std::string txt = slurp(path);
        check(hasLine(txt, "output_name MacBook Air扬声器"), "写盘：output_name 原样保留（含中文）");
        check(hasLine(txt, "restore_name DX1 II (USB)"), "写盘：restore_name 原样保留（含空格与括号）");

        const peqconf::Conf r = peqconf::load(path);
        check(r.outputName  == "MacBook Air扬声器", "读回：output_name 未被 restore_name 覆盖");
        check(r.restoreName == "DX1 II (USB)",     "读回：restore_name 完整");
        check(r.ch[0].size() == 1 && std::fabs(r.ch[0][0].freq - 550.0) < 1e-6,
              "读回：band 行不受影响");
    }

    // ② restore_name 为空 ⇒ conf 里不该出现这一行（正常用户不背这个字段）
    {
        peqconf::Conf c;
        c.outputName = "BlackHole 2ch";
        peqconf::save(path, c);
        check(!hasLine(slurp(path), "restore_name"), "空 restore_name 不写盘（conf 保持干净）");
    }

    // ⑤ band 槽位：13 段、默认只开前 10 段（ensureBandSlots）
    {
        // a) 全新用户（空 conf）→ 13 段，前 10 开、后 3 关
        peqconf::Conf a;
        const int added = peqconf::ensureBandSlots(a, 13, 10);
        check(added == 13 && a.ch[0].size() == 13, "新装：补满 13 段");
        int on = 0;
        for (auto& b : a.ch[0]) if (b.enabled) ++on;
        check(on == 10, "新装：默认开启前 10 段（后 3 段关）");
        check(a.ch[1].size() == 13, "L=R 模式：R 侧镜像同步到 13 段");

        // b) 老用户（10 段、其中一段自定义过）→ 只补 3 段，原有设置不改
        peqconf::Conf b;
        for (int i = 0; i < 10; ++i) {
            peqconf::Band x; x.freq = 100.0 + i; x.enabled = (i != 2);
            b.ch[0].push_back(x);
        }
        const int added2 = peqconf::ensureBandSlots(b, 13, 10);
        check(added2 == 3 && b.ch[0].size() == 13, "老用户：只补 3 段");
        check(std::fabs(b.ch[0][0].freq - 100.0) < 1e-6 && !b.ch[0][2].enabled,
              "老用户：原有 10 段的频率/开关原样保留");
        check(!b.ch[0][10].enabled && !b.ch[0][12].enabled, "新增的 11~13 段默认关");

        // c) L/R 模式：两声道各自补
        peqconf::Conf c;
        c.lrMode = true;
        for (int i = 0; i < 4; ++i) c.ch[1].push_back(peqconf::Band{});
        peqconf::ensureBandSlots(c, 13, 10);
        check(c.ch[0].size() == 13 && c.ch[1].size() == 13, "L/R 模式：两声道都补到 13");

        // d) 已经 13 段：不动（幂等）
        peqconf::Conf d;
        for (int i = 0; i < 13; ++i) d.ch[0].push_back(peqconf::Band{});
        check(peqconf::ensureBandSlots(d, 13, 10) == 0, "已满 13 段：幂等（不重复补）");
    }

    // ③④ 引擎解析器：restore_name 必须被跳过，且不干扰其他字段
    {
        // 故意给一个"能被 %lf 解析成三个数"的设备名（真实的陷阱形态）
        std::ofstream f(path);
        f << "# VfdPEQ config - hot-reloaded by the engine\n# L=R\n"
          << "bypass 0\npreamp -2.50\n"
          << "output_name MacBook Air扬声器\n"
          << "restore_name 123 4.5 0.7\n"          // ← 陷阱：像一条 band
          << "debug_logging 0\n"
          << "peaking 1000.0 3.0 1.10 1\n";
        f.close();
        auto cfg = loadConfig(path, 48000);
        check(cfg != nullptr, "引擎能读到文件");
        check(cfg && cfg->bands[0].size() == 1,
              "restore_name 未被当成 band（band 数 = 1，不是 2）");
        check(cfg && cfg->outputName == "MacBook Air扬声器", "引擎读到 output_name");
        check(cfg && std::fabs(cfg->preampDb[0] + 2.50) < 1e-6, "引擎读到 preamp");
        check(cfg && cfg->debugLogging == 0, "引擎读到 debug_logging");
    }

    std::remove(path);
    printf("\n%s (%d FAIL)\n", g_fail ? "FAILED" : "ALL PASS", g_fail);
    return g_fail ? 1 : 0;
}

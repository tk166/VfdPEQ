// tools/test_eq_rate.cpp —— EQ 系数"设计采样率 vs 实际处理采样率"一致性门禁
//
// 编译运行（仓库根目录）：
//   clang++ -std=c++20 -O2 -I. tools/test_eq_rate.cpp -o /tmp/t_eq_rate && /tmp/t_eq_rate
//
// 为什么会需要这条门禁：
//   biquad 的 a1/a2 是**以采样率归一化**的。系数按 A 率设计、却拿 B 率的音频去处理，
//   频点会整体搬到 A/B 倍。本项目真实踩过两次：
//     ① 引擎热加载曾在 IOProc 里用**虚拟设备的 192k** 设计系数，而 EQ 跑在输出率 44.1k
//        ⇒ 所有频点搬到 44.1/192 = 0.23×（1000 Hz 的 +12 dB 段实际落在 230 Hz）；
//     ② 换输出设备（44.1k→48k）只重建了 SRC、没重算系数 ⇒ 偏 8.8%。
//   这条门禁把"系数必须在**实际处理率**上设计"钉死。
//
// 判据：
//   A. 设计率 == 处理率 ⇒ 峰值落在标称频率（1000 Hz），且 1/4 与 2.3 倍频处明显更低
//   B. 故意错配（192k 设计 / 44.1k 处理）⇒ 峰值搬到 ~230 Hz（= 0.23×）
//   C. 故意错配（44.1k 设计 / 48k 处理）⇒ 峰值搬到 ~1088 Hz（= +8.8%）
//   B/C 是"特征化"判据：它们锁定的是错误行为的指纹，一旦有人改了机制就会 FAIL。
#include "../engine/biquad.hpp"

#include <cmath>
#include <cstdio>
#include <memory>
#include <vector>

static int g_fail = 0;
static void check(bool ok, const char* what, double val = 0.0) {
    printf("  %s %s", ok ? "[PASS]" : "[FAIL]", what);
    if (val != 0.0) printf("  (%.2f)", val);
    printf("\n");
    if (!ok) ++g_fail;
}

// 单个 peaking 段：用 designRate 设计，用 procRate 处理；返回 testHz 处的稳态增益（dB）
static double gainDb(double designRate, double procRate, double testHz) {
    auto cfg = std::make_shared<PEQConfig>();
    cfg->sampleRate = (int)designRate;
    cfg->bypass = false;
    cfg->lrMode = false;
    BandParams b;
    b.enabled = true;
    b.type = FilterType::Peaking;
    b.freq = 1000.0;
    b.gainDB = 12.0;
    b.q = 1.0;
    cfg->bands[0].push_back(b);
    cfg->bands[1] = cfg->bands[0];

    PEQChannel peq;
    peq.prepare(cfg, 2);

    const int N = (int)(procRate * 2);                 // 2 s
    std::vector<float> buf((size_t)N * 2);
    for (int i = 0; i < N; ++i) {
        const float v = (float)(0.05 * std::sin(2.0 * M_PI * testHz * i / procRate));
        buf[(size_t)i * 2] = v;
        buf[(size_t)i * 2 + 1] = v;
    }
    peq.processInterleaved(buf.data(), (size_t)N, 2);

    double ss = 0.0;
    for (int i = N / 2; i < N; ++i) ss += (double)buf[(size_t)i * 2] * buf[(size_t)i * 2];
    const double rmsOut = std::sqrt(ss / (N / 2));
    const double rmsIn = 0.05 / std::sqrt(2.0);
    return 20.0 * std::log10(rmsOut / rmsIn);
}

// 扫出峰值落在哪个频率（粗扫就够，用来看"频点搬到哪了"）
static double peakHz(double designRate, double procRate) {
    double best = -1e9, bestHz = 0;
    for (double f = 100.0; f <= 4000.0; f *= 1.03) {
        const double g = gainDb(designRate, procRate, f);
        if (g > best) { best = g; bestHz = f; }
    }
    return bestHz;
}

int main() {
    printf("== EQ 采样率一致性（单个 1000 Hz +12 dB Q=1）==\n\n");

    // A. 正常：设计率 == 处理率
    {
        const double g1k = gainDb(44100, 44100, 1000.0);
        const double g230 = gainDb(44100, 44100, 230.0);
        const double g23k = gainDb(44100, 44100, 2300.0);
        const double pk = peakHz(44100, 44100);
        printf("A. 设计 44100 / 处理 44100（正常）\n");
        printf("   1000 Hz=%+.1f dB  230 Hz=%+.1f dB  2300 Hz=%+.1f dB  峰值≈%.0f Hz\n",
               g1k, g230, g23k, pk);
        check(std::fabs(g1k - 12.0) < 0.5, "标称频点增益 = +12 dB", g1k);
        check(g1k - g230 > 8.0 && g1k - g23k > 6.0, "峰值在标称频点、两侧明显更低");
        check(std::fabs(pk - 1000.0) < 120.0, "扫频峰值落在 ~1000 Hz", pk);
    }

    // A2. 48k 设备同理
    {
        const double g1k = gainDb(48000, 48000, 1000.0);
        const double pk = peakHz(48000, 48000);
        printf("\nA2. 设计 48000 / 处理 48000（正常）\n");
        printf("   1000 Hz=%+.1f dB  峰值≈%.0f Hz\n", g1k, pk);
        check(std::fabs(g1k - 12.0) < 0.5, "48k 下标称频点增益 = +12 dB", g1k);
        check(std::fabs(pk - 1000.0) < 120.0, "48k 下峰值落在 ~1000 Hz", pk);
    }

    // B. 错配指纹：192k 设计 / 44.1k 处理（历史 bug ①）
    {
        const double g230 = gainDb(192000, 44100, 230.0);
        const double g1k = gainDb(192000, 44100, 1000.0);
        const double pk = peakHz(192000, 44100);
        printf("\nB. 特征化：设计 192000 / 处理 44100（历史 bug ①：频点搬到 0.23×）\n");
        printf("   1000 Hz=%+.1f dB  230 Hz=%+.1f dB  峰值≈%.0f Hz\n", g1k, g230, pk);
        check(std::fabs(pk - 1000.0 * 44100.0 / 192000.0) < 60.0,
              "峰值搬到 ~230 Hz（= 1000 × 44.1/192）", pk);
        check(g1k < 3.0, "标称 1000 Hz 处几乎无增益", g1k);
    }

    // C. 错配指纹：44100 设计 / 48000 处理（历史 bug ②）
    {
        const double pk = peakHz(44100, 48000);
        printf("\nC. 特征化：设计 44100 / 处理 48000（历史 bug ②：偏 8.8%%）\n");
        printf("   峰值≈%.0f Hz\n", pk);
        check(std::fabs(pk - 1000.0 * 48000.0 / 44100.0) < 80.0,
              "峰值搬到 ~1088 Hz（= 1000 × 48/44.1）", pk);
    }

    printf("\n%s (%d FAIL)\n", g_fail ? "FAILED" : "ALL PASS", g_fail);
    return g_fail ? 1 : 0;
}

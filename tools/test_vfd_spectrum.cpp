// tools/test_vfd_spectrum.cpp —— 频谱链验收（宿主机自测，无外部依赖）
//
// 编译运行（仓库根目录）：
//   clang++ -std=c++20 -O2 -I. tools/test_vfd_spectrum.cpp -o /tmp/t_spectrum && /tmp/t_spectrum
//
// 覆盖三块（每一条判据都是可证伪的）：
//   ① 抽取器 vfd_decim.h：倍率/长度/通带平坦/混叠抑制/分块相位一致/直通
//   ② 静音空转 vfd_dsp.h::Analyzer::idle：静音时只回落、不做 FFT；恢复播放后能重新起振
//   ③ 成本对照：改前（192k 直分析 60fps）vs 改后（4:1 抽取 + 48k + 30fps + 错开刷新）
#include "../gui/vfd/vfd_decim.h"
#include "../gui/vfd/vfd_dsp.h"
#include "../engine/ringbuffer.hpp"   // 静音门控用到的 discard()

#include <chrono>
#include <cmath>
#include <cstdio>
#include <vector>

static int g_fail = 0;
static void check(bool ok, const char* what, double detail = 0.0) {
    printf("  %s %s", ok ? "[PASS]" : "[FAIL]", what);
    if (detail != 0.0) printf("  (%.3f)", detail);
    printf("\n");
    if (!ok) ++g_fail;
}

// ---------------------------------------------------------------- ① 抽取器
static double rmsAfterDecim(vfddecim::Decimator& d, double fHz, double fsIn, double secs) {
    const int n = (int)(fsIn * secs);
    std::vector<float> in((size_t)n), out;
    const double w = 2.0 * M_PI * fHz / fsIn;
    for (int i = 0; i < n; ++i) in[(size_t)i] = std::sin(w * (double)i);
    d.reset();
    const int chunk = 6400;
    for (int off = 0; off < n; off += chunk)
        d.process(in.data() + off, std::min(chunk, n - off), out);
    const size_t skip = out.size() / 5;          // 丢掉起振段
    double ss = 0.0;
    size_t cnt = 0;
    for (size_t i = skip; i < out.size(); ++i) { ss += (double)out[i] * out[i]; ++cnt; }
    return cnt ? std::sqrt(ss / (double)cnt) : 0.0;
}

static void testDecimator() {
    printf("\n[① 抽取器 vfd_decim.h]\n");
    {
        vfddecim::Decimator d; d.init(192000.0);
        printf("  auto: factor=%d  in=%.0f  out=%.0f  taps=%d\n", d.factor(), d.inRate(),
               d.outRate(), d.taps());
        check(d.factor() == 4 && std::fabs(d.outRate() - 48000.0) < 1e-6, "192k → 48k, factor=4");
    }
    {
        vfddecim::Decimator a; a.init(96000.0);
        check(a.factor() == 2 && std::fabs(a.outRate() - 48000.0) < 1e-6, "96k → 48k, factor=2");
        vfddecim::Decimator b; b.init(44100.0);
        check(b.factor() == 1 && std::fabs(b.outRate() - 44100.0) < 1e-6, "44.1k → 直通");
    }
    {   // 长度：1 s @192k ⇒ 48000 点（±1）
        vfddecim::Decimator d; d.init(192000.0);
        std::vector<float> in(192000, 0.5f), out;
        d.process(in.data(), (int)in.size(), out);
        check(std::llabs((long long)out.size() - 48000) <= 1, "1 s @192k ⇒ 48000 点", (double)out.size());
    }
    for (double f : {1000.0, 10000.0, 19000.0}) {   // 通带 ≤ ±0.5 dB
        vfddecim::Decimator d; d.init(192000.0);
        const double db = 20.0 * std::log10(rmsAfterDecim(d, f, 192000.0, 1.5) / 0.70710678);
        char buf[128];
        snprintf(buf, sizeof(buf), "通带 %.0f Hz 增益 %+.2f dB（≤±0.5 dB）", f, db);
        check(std::fabs(db) <= 0.5, buf, db);
    }
    for (double f : {30000.0, 40000.0, 60000.0}) {  // 全部会折叠到显示区内 ⇒ 残留 ≤ -60 dB
        vfddecim::Decimator d; d.init(192000.0);
        const double db = 20.0 * std::log10(std::max(1e-12, rmsAfterDecim(d, f, 192000.0, 1.5) / 0.70710678));
        char buf[128];
        snprintf(buf, sizeof(buf), "阻带 %.0f Hz 残留 %+.1f dB（≤ -60 dB）", f, db);
        check(db <= -60.0, buf, db);
    }
    {   // 分块相位一致：每帧 3200 样本 与 整块 逐点相同
        vfddecim::Decimator a, b; a.init(192000.0); b.init(192000.0);
        const int n = 1 << 20;
        std::vector<float> in((size_t)n);
        for (int i = 0; i < n; ++i) in[(size_t)i] = std::sin(0.004 * i) + 0.3f * std::sin(0.7 * i);
        std::vector<float> oa, ob;
        a.process(in.data(), n, oa);
        for (int off = 0; off < n; off += 3200)
            b.process(in.data() + off, std::min(3200, n - off), ob);
        bool same = oa.size() == ob.size();
        if (same)
            for (size_t i = 0; i < oa.size(); ++i)
                if (oa[i] != ob[i]) { same = false; break; }
        check(same, "分块(3200) 与 整块 输出逐点相同");
    }
    {   // 直通
        vfddecim::Decimator d; d.init(48000.0);
        std::vector<float> in(1000), out;
        for (size_t i = 0; i < in.size(); ++i) in[i] = (float)((int)i % 7) * 0.1f;
        d.process(in.data(), (int)in.size(), out);
        bool same = out.size() == in.size();
        if (same)
            for (size_t i = 0; i < in.size(); ++i)
                if (out[i] != in[i]) { same = false; break; }
        check(same, "factor=1 直通逐点相等");
    }
}

// ---------------------------------------------------------------- ② 静音空转
static int countNonZeroBands(const vfddsp::Analyzer& an) {
    int k = 0;
    for (int b = 0; b < an.numBands(); ++b)
        if (an.bands()[b] > 0.0f) ++k;
    return k;
}
static float maxBand(const vfddsp::Analyzer& an) {
    float m = 0.0f;
    for (int b = 0; b < an.numBands(); ++b) m = std::max(m, an.bands()[b]);
    return m;
}

static void testIdleGate() {
    printf("\n[② 静音空转 Analyzer::idle]\n");
    vfddsp::Analyzer an; vfddsp::Config cfg;
    cfg.bands = 488; cfg.stageStagger = true; cfg.maxStaggerDivisor = 4; cfg.maxFftOrder = 17;
    an.prepare(48000.0, cfg);

    std::vector<float> sig(1600);
    for (size_t i = 0; i < sig.size(); ++i) sig[i] = 0.5f * std::sin(0.05f * i);
    for (int f = 0; f < 30; ++f) { an.push(sig.data(), (int)sig.size()); an.process(1.0 / 30.0); }
    const float loud = maxBand(an);
    check(loud > 0.2f, "有音频时柱体起振（max band > 0.2）", loud);

    // 静音空转 2 s（60 拍）：只做回落，柱体应全部归零
    for (int f = 0; f < 60; ++f) an.idle(1.0 / 30.0);
    const int nz = countNonZeroBands(an);
    check(nz == 0, "静音 2 s 后所有柱体归零", (double)nz);
    check(maxBand(an) == 0.0f, "静音后 max band == 0", maxBand(an));

    // 恢复播放：能重新起振（说明 idle 没把状态搞坏）
    for (int f = 0; f < 30; ++f) { an.push(sig.data(), (int)sig.size()); an.process(1.0 / 30.0); }
    check(maxBand(an) > 0.2f, "恢复播放后重新起振", maxBand(an));

    // 回落时长是有依据的：柱体 55 dB/s ⇒ ~1.4 s；峰值帽 21 dB/s ⇒ ~3.7 s。
    // 所以"静音门迟滞 3 s + 用 settling() 收尾"不是拍脑袋。
    {
        vfddsp::Analyzer a; a.prepare(48000.0, cfg);
        for (int f = 0; f < 30; ++f) { a.push(sig.data(), (int)sig.size()); a.process(1.0 / 30.0); }
        check(a.settling(), "有音频时 settling() = true（还在动）", 1.0);
        a.idle(1.5);
        check(a.settling(), "静音 1.5 s 仍在回落（柱体已落地板，峰值帽未）", 1.0);
        a.idle(2.5);                                     // 累计 4 s
        check(!a.settling(), "静音 4 s 后完全落地板 ⇒ 此时才可以停画", 0.0);
    }
    {   // 声量计同理，但**更慢**：VU 是"功率上一阶 0.3 s 平均"，幅度的回落 ≈ 14.5 dB/s
        // ⇒ 0 dBFS 落到 -60 dB 地板要 ~4.2 s。所以光靠 3 s 固定迟滞还不够，
        // 停画的真判据必须是 settling()（这就是为什么要它，而不是再拍个时长）。
        vfddsp::MeterBank mb; vfddsp::MeterConfig mcfg; mb.prepare(48000.0, mcfg);
        std::vector<float> st(1600 * 2, 0.7f);
        for (int f = 0; f < 30; ++f) { mb.pushInterleaved(st.data(), 1600, 2); mb.process(1.0 / 30.0); }
        check(mb.settling(), "声量计：有声时 settling() = true", 1.0);
        for (int f = 0; f < 90; ++f) mb.process(1.0 / 30.0);   // 3 s 无数据
        check(mb.settling(), "声量计：3 s 后仍在回落（VU 弹道 ~4.2 s）", 1.0);
        for (int f = 0; f < 90; ++f) mb.process(1.0 / 30.0);   // 再 3 s
        check(!mb.settling(), "声量计：6 s 后落地板", 0.0);
    }

    // idle 成本：一次都不做 FFT（成本应≈0）
    vfddsp::Analyzer b; b.prepare(48000.0, cfg);
    const int FR = 300;
    auto t0 = std::chrono::steady_clock::now();
    for (int f = 0; f < FR; ++f) b.idle(1.0 / 30.0);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / FR;
    check(ms < 0.01, "idle 一拍 < 0.01 ms（≈无成本）", ms);
}

// ---------------------------------------------------------------- ③ 成本对照
static void costCase(const char* label, double shmRate, bool useDecim, int bands, bool stagger,
                     int cap, int fps, int maxOrder) {
    vfddsp::Analyzer an; vfddsp::Config cfg;
    cfg.bands = bands; cfg.stageStagger = stagger; cfg.maxStaggerDivisor = cap;
    cfg.maxFftOrder = maxOrder;
    vfddecim::Decimator dec;
    double rate = shmRate;
    if (useDecim) { dec.init(shmRate); rate = dec.outRate(); }
    an.prepare(rate, cfg);

    std::vector<float> sig((size_t)(shmRate / fps) + 1);
    for (size_t i = 0; i < sig.size(); ++i) sig[i] = 0.3f * std::sin(0.01f * i) + 0.1f * std::sin(0.6f * i);
    std::vector<float> dec48;

    auto oneFrame = [&]() {
        if (useDecim) {
            dec48.clear();
            dec.process(sig.data(), (int)sig.size(), dec48);
            an.push(dec48.data(), (int)dec48.size());
        } else {
            an.push(sig.data(), (int)sig.size());
        }
        an.process(1.0 / fps);
    };
    for (int f = 0; f < fps; ++f) oneFrame();                  // warm
    const int FR = fps * 3;
    auto t0 = std::chrono::steady_clock::now();
    for (int f = 0; f < FR; ++f) oneFrame();
    const double ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / FR;
    printf("  %-42s %6.3f ms/帧  => %5.1f%% 单核\n", label, ms, ms / (1000.0 / fps) * 100);
}

static void testCost() {
    printf("\n[③ 成本对照（本机实测）]\n");
    costCase("改前: 192k 直分析, 60fps", 192000.0, false, 0, false, 8, 60, 19);
    costCase("改后: 4:1 抽取 + 48k, 30fps", 192000.0, true, 488, true, 4, 30, 17);
    costCase("改后但关掉抽取（对照）", 192000.0, false, 488, true, 4, 30, 17);
    costCase("静音档（只做探针，不出图）", 192000.0, true, 488, true, 4, 4, 17);
}

// ---------------------------------------------------------------- ④ 静音门控的环缓冲语义
static void testRingDiscard() {
    printf("\n[④ 静音门控：FrameRingBuffer::discard]\n");
    FrameRingBuffer rb(1024, 2);
    std::vector<float> frames(512 * 2, 0.25f);
    rb.write(frames.data(), 512);
    check(rb.level() == 512, "写 512 帧后水位 512", (double)rb.level());
    const size_t d = rb.discard(rb.level());
    check(d == 512 && rb.level() == 0, "discard(level) 抽干且返回实际丢弃数");
    check(rb.discard(1024) == 0, "空环 discard 返回 0（不越界）");
    // 门控期间循环抽干：水位不得增长（否则恢复播放时先吐历史静音）
    for (int i = 0; i < 40; ++i) { rb.write(frames.data(), 512); rb.discard(rb.level()); }
    check(rb.level() == 0, "门控期间反复 write+discard，水位恒为 0", (double)rb.level());
    // 抽干后继续读仍能从最新的数据开始（tail 不被写成负数）
    rb.write(frames.data(), 256);
    std::vector<float> out(256 * 2);
    check(rb.read(out.data(), 256) == 256, "抽干后可正常读取");
}

int main() {
    printf("== 频谱链验收（vfd_decim.h + vfd_dsp.h）==\n");
    testDecimator();
    testIdleGate();
    testCost();
    testRingDiscard();
    printf("\n%s (%d FAIL)\n", g_fail ? "FAILED" : "ALL PASS", g_fail);
    return g_fail ? 1 : 0;
}

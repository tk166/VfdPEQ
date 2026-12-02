// vfd_decim.h —— 单声道整数倍抽取器（频谱分析前的抗混叠降采样）
//
// 为什么需要：
//   引擎侧虚拟声卡固定 192 kHz（架构决策：避免输出设备 rate 翻转带来的
//   overload / underrun）。频谱分析却只用得到 ≤20 kHz 的带宽，而 FFT 的
//   规模与采样率成正比 —— 在 192 kHz 上跑 262144 点 FFT，纯属把 4 倍的
//   成本花在"屏幕根本显示不到"的频率上。
//   先做一次 4:1 抗混叠抽取（192k → 48k），分析器就回到 48 kHz：
//   最大档 262144 → 65536 点，每帧成本随之降 ~4 倍。
//   ⚠️ 音频链路（192k 音频、EQ、SRC 到输出设备）完全不受影响：只有"看图"
//      这一路被降采样。
//
// 滤波器：
//   Kaiser 窗 sinc 低通，DC 增益归一到 1；阻带衰减 ≈ A（beta 决定），
//   过渡带宽 ≈ (A-8)/(2.285·2π·N)（归一化到输入采样率）。
//   默认 taps=383 + beta=8 ⇒ 阻带 ≈ 80 dB，过渡带 ≈ 2.5 kHz：
//     通带平坦到 21.6 kHz（-6 dB 点），从 24.1 kHz 起 ≥80 dB，
//   即"折叠回 0~21.6 kHz 的混叠"在 -80 dB 以下 ⇒ 点阵屏上不可见
//   （而屏的显示上限是 20 kHz）。
//
// 口径：
//   y[g] = Σ_{k=0}^{N-1} h[k] · x[g - (N-1) + k]   （h 对称 ⇒ 与常规卷积同值）
//   只在 g % factor == 0 的位置出点；g 是**全局输入样本序号**，
//   所以相位在跨帧/跨调用之间是连续的（每帧分块处理不会抖格）。
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace vfddecim {

inline double besselI0(double x) {
    // I0 的级数展开（beta≈8 时 20 项足够收敛）
    double sum = 1.0, term = 1.0;
    const double x2 = 0.25 * x * x;
    for (int k = 1; k <= 24; ++k) {
        term *= x2 / (double)(k * k);
        sum += term;
        if (term < 1e-12 * sum) break;
    }
    return sum;
}

class Decimator {
public:
    // fsIn：输入采样率；factor<=0 → 自动选 {1,2,4,8} 中使输出 ≤ 48 kHz 的最小值
    // taps：FIR 长度（奇数，>=63）。383 是"80 dB 阻带"的默认档。
    void init(double fsIn, int factor = 0, int taps = 383) {
        fsIn_ = (fsIn > 1.0) ? fsIn : 48000.0;
        if (factor > 0) {
            factor_ = factor;
        } else {
            factor_ = 8;
            for (int f : {1, 2, 4, 8}) {
                if (fsIn_ / (double)f <= 48000.0 + 1.0) { factor_ = f; break; }
            }
        }
        fsOut_ = fsIn_ / (double)factor_;
        taps_ = std::max(63, taps | 1);                 // 强制奇数（对称）
        if (factor_ == 1) {                             // 直通：不浪费 383 个乘加
            taps_ = 1;
            h_.assign(1, 1.0f);
        } else {
            designFilter();
        }
        reset();
    }

    int    factor()   const { return factor_; }
    int    taps()     const { return taps_; }
    double inRate()   const { return fsIn_; }
    double outRate()  const { return fsOut_; }

    void reset() {
        count_ = 0;
        tail_.assign((size_t)(taps_ - 1), 0.0f);        // 历史恒为 taps-1 个零
    }

    // 追加输出到 out（不清空 out）。返回本次产生的样本数。
    int process(const float* in, int n, std::vector<float>& out) {
        if (in == nullptr || n <= 0 || h_.empty()) return 0;
        const int tailLen = taps_ - 1;
        const size_t before = out.size();
        work_.resize((size_t)tailLen + (size_t)n);
        if (tailLen > 0) std::copy(tail_.begin(), tail_.end(), work_.begin());
        std::copy(in, in + n, work_.begin() + tailLen);

        out.reserve(before + (size_t)(n / (factor_ > 0 ? factor_ : 1) + 1));
        for (int j = 0; j < n; ++j) {
            const uint64_t g = count_ + (uint64_t)j;
            if (g % (uint64_t)factor_ != 0) continue;
            const float* x = work_.data() + (size_t)j;   // x[k] = 全局样本 g-(N-1)+k
            float acc = 0.0f;
            for (int k = 0; k < taps_; ++k) acc += h_[(size_t)k] * x[k];
            out.push_back(acc);
        }

        if (tailLen > 0) std::copy(work_.end() - tailLen, work_.end(), tail_.begin());
        count_ += (uint64_t)n;
        return (int)(out.size() - before);
    }

private:
    void designFilter() {
        const int M = taps_ - 1;
        // fc 归一化到**输入**采样率：0.45 * fsOut / fsIn = 0.45 / factor
        const double fc = 0.45 / (double)factor_;
        const double beta = 8.0;
        const double i0b = besselI0(beta);
        h_.assign((size_t)taps_, 0.0f);
        double sum = 0.0;
        for (int n = 0; n < taps_; ++n) {
            const double t = (double)n - 0.5 * (double)M;
            const double s = (t == 0.0)
                                 ? 1.0
                                 : std::sin(2.0 * M_PI * fc * t) / (2.0 * M_PI * fc * t);
            const double r = (M > 0) ? (2.0 * t / (double)M) : 0.0;   // ∈ [-1,1]
            const double w = besselI0(beta * std::sqrt(std::max(0.0, 1.0 - r * r))) / i0b;
            h_[(size_t)n] = (float)(2.0 * fc * s * w);
            sum += (double)h_[(size_t)n];
        }
        if (sum != 0.0)
            for (auto& v : h_) v = (float)((double)v / sum);
    }

    double              fsIn_ = 48000.0, fsOut_ = 48000.0;
    int                 factor_ = 1, taps_ = 1;
    std::vector<float>  h_, tail_, work_;
    uint64_t            count_ = 0;   // 已消费的输入样本总数（相位基准）
};

}  // namespace vfddecim

// tools/preview_layout.cpp —— 把点阵面板真实渲染成 BMP，用于宿主机自查布局
//
// 编译运行（仓库根目录）：
//   clang++ -std=c++20 -O2 -I. tools/preview_layout.cpp -o /tmp/preview_layout && /tmp/preview_layout
//   open /tmp/vfd_layout.bmp        # 或直接用图片查看器
//
// 用途：改控件行数（如 10 段 → 13 段）、改 FR/频谱高度这类"只能靠眼睛"的改动，
// 以前必须装到机器上看；这里在宿主就把 Screen 跑到像素级，标出关键行，改完立刻能看。
// 判据：① 13 条 band 行都在外框内、互不重叠；② 控件区顶行（bandTop）低于频谱底行；
//       ③ 第 11~13 行可见（默认可关，但必须看得见）。
#include "../gui/vfd/vfd_render.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

// ---- 24-bit BMP（自包含，避免外部依赖）----
static bool writeBmp(const char* path, const uint8_t* rgb, int w, int h) {
    const int rowBytes = (w * 3 + 3) & ~3;
    const int dataSize = rowBytes * h;
    const int fileSize = 54 + dataSize;
    std::vector<uint8_t> hdr((size_t)fileSize, 0);
    hdr[0] = 'B'; hdr[1] = 'M';
    auto put32 = [&](int off, uint32_t v) { memcpy(&hdr[(size_t)off], &v, 4); };
    auto put16 = [&](int off, uint16_t v) { memcpy(&hdr[(size_t)off], &v, 2); };
    put32(2, (uint32_t)fileSize);
    put32(10, 54);
    put32(14, 40);
    put32(18, (uint32_t)w);
    put32(22, (uint32_t)h);
    put16(26, 1);
    put16(28, 24);
    put32(34, (uint32_t)dataSize);
    for (int y = 0; y < h; ++y) {
        const int srcY = h - 1 - y;                     // BMP 行序自下而上
        uint8_t* dst = &hdr[(size_t)54 + (size_t)y * rowBytes];
        for (int x = 0; x < w; ++x) {
            const uint8_t* p = rgb + ((size_t)srcY * w + x) * 3;
            dst[x * 3 + 0] = p[2];                      // B
            dst[x * 3 + 1] = p[1];                      // G
            dst[x * 3 + 2] = p[0];                      // R
        }
    }
    FILE* f = fopen(path, "wb");
    if (!f) return false;
    fwrite(hdr.data(), 1, hdr.size(), f);
    fclose(f);
    return true;
}

int main() {
    using Screen = vfdrender::Screen;
    const int rows = Screen::rowsForBands();
    Screen scr(220, rows, 3, 2, -78.0f, 0.0f);
    scr.configureDual(true);          // 同 GUI 的组合屏
    scr.setTheme(vfdrender::Theme::yellowGreen);

    const int x0 = scr.ctlX0(), x1 = scr.ctlX1();
    printf("rows=%d  ctl x=[%d..%d]  specBottom=%d  frTop=%d\n", rows, x0, x1,
           scr.specBottomRow(), scr.frTopRow());

    scr.clearDynamic();

    // 频谱底边界 / FR 顶边界：各画一条贯穿线，方便肉眼确认"控件区没有压到频谱"
    scr.hLineDyn(x0, x1, scr.specBottomRow(), 0.9f);
    scr.hLineDyn(x0, x1, scr.frTopRow(), 0.9f);

    // 13 条 band 行：框 + 行号（前 10 行亮、后 3 行暗 —— 对应"默认可开/默认关"）
    for (int i = 0; i < Screen::kBandRows; ++i) {
        int y0 = 0, y1 = 0;
        scr.bandRowRect(i, y0, y1);
        const bool defaultOn = (i < 10);
        const float v = defaultOn ? 0.85f : 0.35f;
        scr.boxDyn(x0, y0, x1, y1, v);
        char label[16];
        snprintf(label, sizeof(label), "BAND %d%s", i + 1, defaultOn ? "" : " OFF");
        scr.textDyn(x0 + 2, y0 + 1, label, v, 1);
        printf("  band %2d: y=[%3d..%3d] %s\n", i + 1, y0, y1, defaultOn ? "on " : "off");
    }

    // 顶部按钮排 + 音量/preamp 行也标一下，确认没被挤走
    for (int i = 0; i < Screen::kTopButtons; ++i) {
        int a = 0, b = 0, c = 0, d = 0;
        scr.topButtonRect(i, a, b, c, d);
        scr.boxDyn(a, b, c, d, 0.6f);
    }
    for (int i = 0; i < 2; ++i) {
        int y0 = 0, y1 = 0;
        scr.volRowRect(i, y0, y1);
        scr.hLineDyn(x0, x1, y0, 0.5f);
        scr.hLineDyn(x0, x1, y1, 0.5f);
    }
    {
        int y0 = 0, y1 = 0;
        scr.preampRowRect(y0, y1);
        scr.hLineDyn(x0, x1, y0, 0.5f);
        scr.hLineDyn(x0, x1, y1, 0.5f);
    }

    scr.applyPersistence(0.016f, 0.07f);
    std::vector<uint8_t> rgb;
    scr.render(rgb);

    // 关键判据（不靠眼睛也能挂掉）
    int b0 = 0, b0b = 0, blast = 0, blastb = 0;
    scr.bandRowRect(0, b0, b0b);
    scr.bandRowRect(Screen::kBandRows - 1, blast, blastb);
    const int specBottom = scr.specBottomRow();
    const bool okTop = b0 > specBottom + 1;
    const bool okInside = blastb < rows - 1;
    printf("\n判据: 控件区顶行(%d) > 频谱底行(%d)+1 = %d\n", b0, specBottom, (int)okTop);
    printf("      最后一行底(%d) < 外框(%d) = %d\n", blastb, rows - 1, (int)okInside);
    printf("      band 行高=%d 行距=%d\n", b0b - b0 + 1, Screen::kBandRowStride);

    const char* out = "/tmp/vfd_layout.bmp";
    if (!writeBmp(out, rgb.data(), scr.width(), scr.height())) {
        printf("BMP 写入失败\n");
        return 2;
    }
    printf("写出: %s (%dx%d)\n", out, scr.width(), scr.height());
    return (okTop && okInside) ? 0 : 1;
}

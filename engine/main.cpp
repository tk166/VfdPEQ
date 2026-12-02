// VfdPEQ engine, Stage 2
//   VfdPEQ virtual device --(device IOProc)--> ring buffer --(biquad PEQ)--> real output
//
// Usage:
//   1. Set system output to "VfdPEQ 2ch"
//   2. ./build/peq_engine [peq.conf path] [output device name]
//      - if no output device given, an interactive picker is shown:
//        press Enter to accept the suggested device, or type its number
//   3. Edit peq.conf while running; settings hot-reload (~1s)
#include <AudioToolbox/AudioToolbox.h>
#include <mach-o/dyld.h>
#include <mach/mach_time.h>
#include <cerrno>     // 静音门控的时刻基准（mach_absolute_time）
#include <CoreAudio/CoreAudio.h>
#include <sys/stat.h>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "biquad.hpp"
#include "config.hpp"
#include "ringbuffer.hpp"
#include "../common/shm_ring.hpp"
#include "../common/shm_capture.h"   // 方案 C：驱动 → 引擎的音频抓取环（无输入流）
#include "../common/dbglog.h"   // debug

static constexpr size_t kRingCapacity = 1 << 17; // 131072 frames ~= 0.68s @192k
static constexpr int    kChannels     = 2;
// debug: 架构决策（用户批准）——SystemPEQ 固定 192kHz 不跟随输出设备，
// 输出侧用 Core Audio SRC（AudioConverter）转换到目标设备采样率。
// 消除驱动 nominal rate 反复重设（44.1<->48 翻转）引发的 overload/churn 与速率失配 underrun。
static constexpr int    kVirtualRate  = 192000;

struct Engine {
    FrameRingBuffer      rb{kRingCapacity, kChannels};
    PEQChannel           peq[kChannels];
    std::atomic<bool>    running{true};
    std::string          confPath;
    std::mutex cfgMx;                    // cfg 在 IO 热重载线程写、主循环热切换读
    std::shared_ptr<const PEQConfig> cfg;
    std::shared_ptr<const PEQConfig> getCfg() {
        std::lock_guard<std::mutex> lk(cfgMx);
        return cfg;
    }
    void setCfg(std::shared_ptr<const PEQConfig> p) {
        std::lock_guard<std::mutex> lk(cfgMx);
        cfg = std::move(p);
    }
    time_t               confMtime  = 0;
    int                  reloadTick = 0;
    AudioDeviceID        virtualDev = kAudioObjectUnknown;   // 只用于把它的标称率对齐到 192k
    vfd_cap_header*      cap        = nullptr;   // 驱动写入的抓取环（无音频输入流）
    uint64_t             capEpoch   = 0;         // 映射对象的出生戳（驱动重建时会变；inode 在 macOS 上恒为 0）
    Float64              capRate    = kVirtualRate;  // 抓取流的实际采样率（正常 192k；设备改不动时自适应）
    AudioDeviceID        realDev    = kAudioObjectUnknown;
    AudioDeviceIOProcID  outProc    = nullptr;
    shmring::ShmFrameRing* shm      = nullptr;   // spectrum feed for the GUI
    std::string          curOutputName;          // 当前实际绑定的输出设备名
    std::atomic<bool>    rebindOutput{false};    // conf 变更 → 主循环里热切换输出设备
    std::atomic<bool>    devicesChanged{false};  // CoreAudio 设备列表变化 → 主循环检查失联
    std::atomic<bool>    confReloadRequested{false};  // debug: IOProc 置位 → 主循环热加载
    std::atomic<time_t>  lastRebindAt{0};        // debug: rebind 完成时间（抑制乒乓：完成后 3s 内跳过失联检查）
    // debug: SRC（Core Audio AudioConverter）——rb(192k) -> 目标设备采样率
    AudioConverterRef    conv        = nullptr;
    Float64              convOutRate = 0.0;      // converter 当前输出采样率（变化时重建）
    std::mutex           convMx;                 // converter 重建与 outProc 使用的互斥
    // ---- 静音门控 ----
    // 没有应用在播时（输入 IOProc 收到的整块都是 0），192k→目标率的 SRC、EQ、峰值
    // 三件事原先一直空跑。用"最近一次有真实音频的时刻"作为判据：超过 100 ms 就
    // 直接输出静音，整段处理器跳过（音频图里的一小段静音，听不出差别）。
    std::atomic<uint64_t> lastInputAudioMs{0};   // 最近一次非静音输入（mach_absolute_time → ms）
    std::atomic<uint64_t> outGatedCb{0};         // 被门控跳过的输出回调数（诊断用）
    std::atomic<bool>     gated{false};          // 当前是否处于静音门控中（用于"进门控时复位 SRC"）
    // debug counters
    std::atomic<uint64_t> inCB{0}, inFramesGot{0}, inFramesDropped{0}, outUnderrunFrames{0}, outCB{0};
    // ⚠️ 隐藏欠载：convInputCb 在 rb 不够时会**静默补零**并返回满帧数，
    //    所以 outUnderrunFrames 永远看不到它（仪器盲区）。这里单独计"被补零的帧数"。
    std::atomic<uint64_t> convStarvedFrames{0};
    // rb 水位（每个输出回调采样 min/max，心跳里打印并清零）——抖动/前馈不足的直接依据
    std::atomic<size_t>   rbMin{0}, rbMax{0};
    // 抖动缓冲是否已攒够（攒够之前输出静音、不抽 rb）
    std::atomic<bool>     outPrimed{false};
    std::atomic<uint64_t> primeWaits{0};      // 为了攒缓冲而输出的静音拍数（诊断）
    std::atomic<uint64_t> lowWaterHits{0};    // 水位掉到 kPrefillLowWater 以下的次数（漂移预警）
    // ---- 漂移补偿（两套晶振，实测 ~-45 ppm）----
    // ε = 输入侧的微小重采样比例（|ε|≤200 ppm，音高变化 0.02% 听不出；ε=0 时纯直通）
    std::atomic<double> driftEps{0.0};
    std::atomic<double> levelEma{0.0};        // 水位 EMA（在输出回调里更新，见下）
    // 输出设备的标称采样率在运行中被改（Audio MIDI Setup / 设备重协商 / 唤醒）⇒ 主循环重建
    std::atomic<bool>   outRateChanged{false};
    std::atomic<float>    inPeak{0.0f}, outPeak{0.0f};
};

// ---------- device helpers ----------
static std::string deviceName(AudioDeviceID d) {
    AudioObjectPropertyAddress na = {kAudioObjectPropertyName,
                                     kAudioObjectPropertyScopeGlobal,
                                     kAudioObjectPropertyElementMain};
    CFStringRef cfn = nullptr;
    UInt32 sz = sizeof(cfn);
    std::string out;
    if (AudioObjectGetPropertyData(d, &na, 0, nullptr, &sz, &cfn) == noErr && cfn) {
        char buf[128] = {0};
        CFStringGetCString(cfn, buf, sizeof(buf), kCFStringEncodingUTF8);
        CFRelease(cfn);
        out = buf;
    }
    return out;
}


// ---------- 抓手：驱动 → 共享内存 ----------
// 方案 C：驱动不带任何输入流（否则 macOS 认为有人用麦克风：菜单栏常驻麦克风指示 +
// 第三方 App 弹权限框）。App 渲染进来的音频由驱动写进 /vfdpeq_capture，引擎只读它。
static vfd_cap_header* attachCapture() {
    int fd = shm_open(VFD_CAP_NAME, O_RDWR, 0600);
    if (fd < 0) {
        // 诊断：区分"驱动没建"(ENOENT) 与"权限不够"(EACCES，驱动在 coreaudiod 进程里建的对象)
        fprintf(stderr, "[peq] shm_open(%s) failed: %s\n", VFD_CAP_NAME, strerror(errno));
        return nullptr;
    }
    struct stat st{};
    if (fstat(fd, &st) != 0 || (size_t)st.st_size < sizeof(vfd_cap_header)) { ::close(fd); return nullptr; }
    void* mem = mmap(nullptr, (size_t)st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    ::close(fd);
    if (mem == MAP_FAILED) return nullptr;
    auto* h = (vfd_cap_header*)mem;
    if (h->magic != VFD_CAP_MAGIC || h->version != VFD_CAP_VERSION || h->channels != kChannels) {
        munmap(mem, (size_t)st.st_size);
        return nullptr;
    }
    return h;
}

static bool hasOutputStream(AudioDeviceID d) {
    AudioObjectPropertyAddress pa = {kAudioDevicePropertyStreams,
                                     kAudioObjectPropertyScopeOutput,
                                     kAudioObjectPropertyElementMain};
    UInt32 sz = 0;
    return AudioObjectGetPropertyDataSize(d, &pa, 0, nullptr, &sz) == noErr && sz > 0;
}

static UInt32 transportType(AudioDeviceID d) {
    AudioObjectPropertyAddress pa = {kAudioDevicePropertyTransportType,
                                     kAudioObjectPropertyScopeGlobal,
                                     kAudioObjectPropertyElementMain};
    UInt32 t = 0, sz = sizeof(t);
    AudioObjectGetPropertyData(d, &pa, 0, nullptr, &sz, &t);
    return t;
}

static Float64 deviceSampleRate(AudioDeviceID d) {
    AudioObjectPropertyAddress pa = {kAudioDevicePropertyNominalSampleRate,
                                     kAudioObjectPropertyScopeGlobal,
                                     kAudioObjectPropertyElementMain};
    Float64 r = 0;
    UInt32 sz = sizeof(r);
    AudioObjectGetPropertyData(d, &pa, 0, nullptr, &sz, &r);
    return r;
}

static AudioDeviceID defaultOutputDevice() {
    AudioObjectPropertyAddress pa = {kAudioHardwarePropertyDefaultOutputDevice,
                                     kAudioObjectPropertyScopeGlobal,
                                     kAudioObjectPropertyElementMain};
    AudioDeviceID d = kAudioObjectUnknown;
    UInt32 sz = sizeof(d);
    AudioObjectGetPropertyData(kAudioObjectSystemObject, &pa, 0, nullptr, &sz, &d);
    return d;
}

static std::vector<AudioDeviceID> allDevices() {
    AudioObjectPropertyAddress pa = {kAudioHardwarePropertyDevices,
                                     kAudioObjectPropertyScopeGlobal,
                                     kAudioObjectPropertyElementMain};
    UInt32 size = 0;
    std::vector<AudioDeviceID> out;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &pa, 0, nullptr, &size) != noErr)
        return out;
    out.resize(size / sizeof(AudioDeviceID));
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &pa, 0, nullptr, &size, out.data()) != noErr)
        out.clear();
    return out;
}

static const char* transportName(UInt32 t) {
    switch (t) {
        case kAudioDeviceTransportTypeBuiltIn:    return "built-in";
        case kAudioDeviceTransportTypeVirtual:    return "virtual";
        case kAudioDeviceTransportTypeAggregate:  return "aggregate";
        case kAudioDeviceTransportTypeUSB:        return "usb";
        case kAudioDeviceTransportTypeBluetooth:  return "bluetooth";
        case kAudioDeviceTransportTypeAirPlay:    return "airplay";
        default:                                  return "other";
    }
}

static AudioDeviceID findDeviceByName(const std::string& name) {
    for (auto d : allDevices())
        if (deviceName(d) == name) return d;
    return kAudioObjectUnknown;
}

// Interactive picker: list output devices, suggest the best real one.
// Suggestion = default output if it isn't our virtual device, else built-in, else first non-virtual.
static AudioDeviceID pickOutputDeviceInteractive(AudioDeviceID virtualDev) {
    AudioDeviceID def = defaultOutputDevice();
    std::string defName = (def != kAudioObjectUnknown) ? deviceName(def) : "";

    std::vector<AudioDeviceID> outs;
    for (auto d : allDevices())
        if (d != virtualDev && hasOutputStream(d)) outs.push_back(d);

    int suggested = -1;
    printf("\nAvailable output devices:\n");
    for (size_t i = 0; i < outs.size(); ++i) {
        AudioDeviceID d = outs[i];
        std::string n = deviceName(d);
        bool isDefault = (d == def);
        bool isVirtual = transportType(d) == kAudioDeviceTransportTypeVirtual;
        // suggestion: prefer non-virtual default, then built-in, then first non-virtual
        if (suggested < 0) {
            if (isDefault && !isVirtual) suggested = (int)i;
            else if (transportType(d) == kAudioDeviceTransportTypeBuiltIn) suggested = (int)i;
        }
        printf("  [%zu] %-40s %-10s %6.0f Hz%s%s\n", i, n.c_str(),
               transportName(transportType(d)), deviceSampleRate(d),
               isDefault ? "  <- system default" : "",
               isVirtual ? "  (virtual)" : "");
    }
    if (suggested < 0 && !outs.empty()) suggested = 0;

    AudioDeviceID chosen = kAudioObjectUnknown;
    while (chosen == kAudioObjectUnknown) {
        if (suggested >= 0)
            printf("Select output device [Enter = %d (%s), or number]: ",
                   suggested, deviceName(outs[suggested]).c_str());
        else
            printf("Select output device by number: ");
        fflush(stdout);

        char line[64] = {0};
        if (!fgets(line, sizeof(line), stdin)) return kAudioObjectUnknown;
        line[strcspn(line, "\r\n")] = 0;

        if (line[0] == 0) {                       // Enter -> suggestion
            if (suggested >= 0) chosen = outs[suggested];
        } else {
            char* end = nullptr;
            long idx = strtol(line, &end, 10);
            if (end != line && *end == 0 && idx >= 0 && idx < (long)outs.size())
                chosen = outs[idx];
        }
        if (chosen == kAudioObjectUnknown) printf("Invalid choice, try again.\n");
    }
    return chosen;
}


// ---------- 位深：把"我们只会写 float32"这件事变成契约而不是假设 ----------
// 实测（Meizu DAC / BlackHole / 内建扬声器）HAL 给客户端的 **virtual format** 都是
// Float32 32-bit packed 2ch，而物理格式可能是 int24 —— HAL 自己转换。
// 所以现在"能用"，但代码从未设置或校验过；换一台 virtual format 不是 float32 的设备
// （或第三方驱动的怪配置）就会往缓冲里写垃圾。这里显式读取 + 必要时申请 Float32。
static bool ensureClientFloat32(AudioDeviceID dev, AudioObjectPropertyScope scope, const char* who) {
    AudioObjectPropertyAddress sa = {kAudioDevicePropertyStreams, scope, kAudioObjectPropertyElementMain};
    UInt32 sz = 0;
    if (AudioObjectGetPropertyDataSize(dev, &sa, 0, nullptr, &sz) != noErr || sz == 0) return false;
    const int n = (int)(sz / sizeof(AudioStreamID));
    std::vector<AudioStreamID> streams((size_t)n);
    if (AudioObjectGetPropertyData(dev, &sa, 0, nullptr, &sz, streams.data()) != noErr) return false;

    bool allOk = true;
    for (int i = 0; i < n; ++i) {
        AudioObjectPropertyAddress fa = {kAudioStreamPropertyVirtualFormat, kAudioObjectPropertyScopeGlobal,
                                         kAudioObjectPropertyElementMain};
        AudioStreamBasicDescription asbd{};
        UInt32 asz = sizeof(asbd);
        if (AudioObjectGetPropertyData(streams[(size_t)i], &fa, 0, nullptr, &asz, &asbd) != noErr) continue;
        const bool isFloat32 = (asbd.mFormatFlags & kAudioFormatFlagIsFloat) != 0 && asbd.mBitsPerChannel == 32;
        if (isFloat32 && asbd.mChannelsPerFrame == 2) {
            peq_dbg("[fmt] %s stream %u: float32 2ch @ %.0f Hz (ok)", who, (unsigned)streams[(size_t)i],
                    asbd.mSampleRate);
            continue;
        }
        peq_dbg("[fmt] %s stream %u: NOT float32 (flags=0x%x bits=%u ch=%u) -> requesting float32 2ch",
                who, (unsigned)streams[(size_t)i], (unsigned)asbd.mFormatFlags,
                (unsigned)asbd.mBitsPerChannel, (unsigned)asbd.mChannelsPerFrame);
        AudioStreamBasicDescription want{};
        want.mSampleRate       = asbd.mSampleRate;
        want.mFormatID         = kAudioFormatLinearPCM;
        want.mFormatFlags      = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
        want.mBytesPerPacket   = sizeof(float) * 2;
        want.mFramesPerPacket  = 1;
        want.mBytesPerFrame    = sizeof(float) * 2;
        want.mChannelsPerFrame = 2;
        want.mBitsPerChannel   = 32;
        want.mChannelsPerFrame = 2;
        if (AudioObjectSetPropertyData(streams[(size_t)i], &fa, 0, nullptr, sizeof(want), &want) == noErr) {
            peq_dbg("[fmt] %s stream %u: float32 requested ok", who, (unsigned)streams[(size_t)i]);
        } else {
            fprintf(stderr, "[peq] WARNING: %s stream %u is not float32 and cannot be converted; "
                            "audio output would be garbage\n", who, (unsigned)streams[(size_t)i]);
            allOk = false;
        }
    }
    return allOk;
}

// 输出设备的标称采样率变化（不是设备列表变化）——只置标志，重活在主循环做
static OSStatus outRateChangedCb(AudioObjectID, UInt32, const AudioObjectPropertyAddress*, void* client) {
    if (client) ((Engine*)client)->outRateChanged.store(true);
    return noErr;
}
static AudioObjectPropertyAddress outRateProp() {
    return AudioObjectPropertyAddress{kAudioDevicePropertyNominalSampleRate,
                                      kAudioObjectPropertyScopeGlobal,
                                      kAudioObjectPropertyElementMain};
}
static void watchOutRate(Engine& e, AudioDeviceID dev, bool on) {
    if (dev == kAudioObjectUnknown) return;
    AudioObjectPropertyAddress pa = outRateProp();
    if (on) AudioObjectAddPropertyListener(dev, &pa, outRateChangedCb, &e);
    else    AudioObjectRemovePropertyListener(dev, &pa, outRateChangedCb, &e);
}

// EQ 系数按给定采样率重算（换设备 / 采样率变化 / conf 加载都走这里，避免三处各写一遍）
static void redesignEq(Engine& e, Float64 rate) {
    auto cfg = e.getCfg();
    if (!cfg || rate < 1.0) return;
    auto c2 = std::make_shared<PEQConfig>(*cfg);
    c2->sampleRate = (int)rate;
    for (auto& p : e.peq) p.prepare(c2, kChannels);
    e.setCfg(c2);
}

// ---------- 静音门控的时刻基准 ----------
// mach_absolute_time 是音频实时线程里最便宜的时间源（无 syscall）
static uint64_t monoNowMs() {
    static const double kNsPerTick = [] {
        mach_timebase_info_data_t tb{};
        mach_timebase_info(&tb);
        return (double)tb.numer / (double)(tb.denom > 0 ? tb.denom : 1);
    }();
    return (uint64_t)((double)mach_absolute_time() * kNsPerTick / 1e6);
}
// 静音门控的**结束迟滞**：输入静默超过这个时长才真的关门。
// 为什么是 3 s（而不是 100 ms）：
//   ① 切歌/暂停/换曲之间常有 0.5~2 s 的零样本空档，100 ms 就会"关门"⇒
//      进门控要 `AudioConverterReset` + 抽干 rb，恢复时就是一下 kick；
//   ② GUI 的峰值帽回落是 21 dB/s（满刻度到地板 ~3.7 s），门关早了屏上会
//      "卡在最后一帧"（见 Analyzer::settling / MeterBank::settling 那条判据）；
//   ③ 代价可控：门控前的那 3 s 只是照常跑 SRC/EQ（约 1.3% 单核），
//      真正的长静音（>3 s）依旧归零。
static constexpr uint64_t kSilenceGateHoldMs = 3000;

// ---- 抖动缓冲（prefill）----
// 实测症状：rb 水位全程 0~512 帧（0~2.7 ms）= 零缓冲垫 ⇒ 输入侧每 2.7 ms 才来一块，
// 输出侧一次抽 4.35 块的量，任何调度抖动都让 convInputCb 静默补零 ⇒ 听感"轻微炒豆/啪嗒"
// （而 drop/underrun 计数器全是 0，因为它不丢样本数、只丢内容）。
// 做法：先把 rb 攒到 kPrefillFrames 再开始向输出设备供流（攒的时候输出静音）。
// 代价：起播多 ~25 ms 延迟（一次性）；换来的是一条真正有弹性的抖动缓冲。
static constexpr size_t kPrefillFrames = 4800;          // 4800/192k = 25 ms
static constexpr size_t kPrefillLowWater = 2400;        // 低于此水位说明在挨饿（诊断用）
static constexpr double kDriftDeadband = 200.0;         // ±200 帧（≈1 ms）内不纠偏（死区，防抖）
static constexpr double kDriftMaxEps   = 2e-4;          // ±200 ppm 上限（0.02% 变调，听不出）
static constexpr double kDriftSettleSec = 40.0;         // 满偏差收敛时间（P 控制：抵消常量漂移的稳态偏差 ≈ 漂移×gain⁻¹）

// ---------- 抓取：把共享内存里的音频搬进引擎的 rb（原 inputProc 的职责）----------
static void pullCapture(Engine& e) {
    if (e.cap == nullptr) return;
    static thread_local std::vector<float> buf;
    constexpr int kChunk = 8192;                       // 每次最多 8192 帧（≈43 ms @192k）
    buf.resize((size_t)kChunk * kChannels);
    int got = 0;
    for (int round = 0; round < 8; ++round) {          // 最多 64k 帧/回调，够追上任何突发
        const uint32_t n = vfd_cap_read(e.cap, buf.data(), (uint32_t)kChunk);
        if (n == 0) break;
        float pk = 0.0f;
        for (size_t i = 0; i < (size_t)n * kChannels; ++i) {
            const float a = std::fabs(buf[i]);
            if (a > pk) pk = a;
        }
        if (pk > e.inPeak.load(std::memory_order_relaxed)) e.inPeak.store(pk, std::memory_order_relaxed);
        // 静音门控的判据：驱动写来的到底是真音频还是零
        if (pk > 1e-7f) e.lastInputAudioMs.store(monoNowMs(), std::memory_order_relaxed);
        const size_t written = e.rb.write(buf.data(), n);
        e.inFramesGot.fetch_add(n, std::memory_order_relaxed);
        e.inFramesDropped.fetch_add(n - written, std::memory_order_relaxed);
        if (e.shm) e.shm->write(buf.data(), n);        // GUI 频谱（EQ 之前）
        got += (int)n;
    }
    if (got > 0) e.inCB.fetch_add(1, std::memory_order_relaxed);
}

// ---------- SRC (Core Audio AudioConverter): rb(192k) -> target device rate ----------
struct ConvCtx { FrameRingBuffer* rb; Engine* eng; };

// AudioConverter 的输入回调：按需从 rb 拉取 192k 帧；欠载填静音（保持转换节奏）
static OSStatus convInputCb(AudioConverterRef /*conv*/, UInt32* ioNumPackets,
                            AudioBufferList* ioData,
                            AudioStreamPacketDescription** /*outPacketDesc*/, void* inUserData) {
    auto* ctx = static_cast<ConvCtx*>(inUserData);
    AudioBuffer& ab = ioData->mBuffers[0];
    const UInt32 wantFrames = *ioNumPackets;
    const UInt32 capFrames  = (UInt32)(ab.mDataByteSize / (sizeof(float) * kChannels));
    const UInt32 n = wantFrames < capFrames ? wantFrames : capFrames;
    float* dst = static_cast<float*>(ab.mData);
    const size_t got = ctx->rb->read(dst, n);
    if (got < n) {  // 欠载：静音补齐，converter 节奏不受影响
        std::memset(dst + got * kChannels, 0, (n - got) * kChannels * sizeof(float));
        // ⚠️ 这才是真正的"掉样本"：不计数的话，听感上的嗒嗒声查不出根
        if (ctx->eng) ctx->eng->convStarvedFrames.fetch_add(n - got, std::memory_order_relaxed);
    }
    ab.mNumberChannels   = kChannels;
    ab.mDataByteSize     = n * kChannels * sizeof(float);
    *ioNumPackets        = n;
    if (ioData->mNumberBuffers > 1)   // 单 buffer 布局
        for (UInt32 b = 1; b < ioData->mNumberBuffers; ++b) ioData->mBuffers[b].mDataByteSize = 0;
    return noErr;
}

static AudioStreamBasicDescription makeASBD(Float64 rate) {
    AudioStreamBasicDescription a{};
    a.mSampleRate       = rate;
    a.mFormatID         = kAudioFormatLinearPCM;
    a.mFormatFlags      = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    a.mBytesPerPacket   = sizeof(float) * kChannels;
    a.mFramesPerPacket  = 1;
    a.mBytesPerFrame    = sizeof(float) * kChannels;
    a.mChannelsPerFrame = kChannels;
    a.mBitsPerChannel   = 32;
    return a;
}

// 按（新的）目标设备采样率重建 converter——rebind 与启动时调用（此时输出 IO 已停止）
static void rebuildConverter(Engine& e, Float64 targetRate) {
    std::lock_guard<std::mutex> lk(e.convMx);
    if (e.conv && e.convOutRate == targetRate) return;   // 目标 rate 未变，复用
    if (e.conv) { AudioConverterDispose(e.conv); e.conv = nullptr; }
    AudioStreamBasicDescription inASBD = makeASBD(e.capRate);   // 抓取流的实际率（正常 192k）
    AudioStreamBasicDescription outASBD = makeASBD(targetRate);
    OSStatus st = AudioConverterNew(&inASBD, &outASBD, &e.conv);
    if (st != noErr) {
        peq_dbg("[peq] ERROR: AudioConverterNew failed %d", (int)st);   // debug
        e.conv = nullptr;
        return;
    }
    e.convOutRate = targetRate;
    peq_dbg("[peq] SRC converter ready: %d -> %d Hz", (int)e.capRate, (int)targetRate);   // debug
}

// ---------- output side: IOProc on the REAL device ----------
static OSStatus outputDeviceProc(AudioObjectID /*inDevice*/, const AudioTimeStamp* /*now*/,
                                 const AudioBufferList* /*inInputData*/, const AudioTimeStamp* /*inTime*/,
                                 AudioBufferList* outOutputData, const AudioTimeStamp* /*outTime*/,
                                 void* client) {
    auto* e = static_cast<Engine*>(client);
    if (outOutputData->mNumberBuffers < 1) return noErr;

    AudioBuffer& ab = outOutputData->mBuffers[0];
    const UInt32 nFrames = ab.mDataByteSize / (sizeof(float) * kChannels);

    // ---- 抓取：先把驱动写进共享内存的音频搬进 rb（原 inputProc 的职责；无输入流）----
    // 放在最前面：后面的静音门控 / prefill 都依赖 rb 水位与"最近有没有真音频"。
    pullCapture(*e);

    // hot-reload 已搬到主循环（200 ms 一拍）：文件 I/O + 系数重算不该在音频线程里做，
    // 而且那里拿的是**虚拟设备**的 192k 去设计系数（EQ 实际跑在输出率上）⇒ 频点会搬到 0.23×。
    // 见主循环的 ① 与 tools/test_eq_rate.cpp（那条判据就是为这个 bug 立的）。
    static thread_local std::vector<float> tmp;
    tmp.resize(nFrames * kChannels);

    // ---- 静音门控 ----
    // 输入连续 kSilenceGateHoldMs 没有真实音频 ⇒ 直接吐静音，整段处理器（SRC/EQ/峰值）跳过。
    // ⚠️ 3 s 迟滞：短切歌空档不进这个分支（否则 SRC 复位造成的 transient = 听感上的 kick）。
    // ⚠️ 必须把 rb 抽干：否则门控期间 rb 会被静音填满（最多 0.68 s），
    //    恢复播放时先吐出这一段历史静音 = 起播延迟。
    if (monoNowMs() - e->lastInputAudioMs.load(std::memory_order_relaxed) > kSilenceGateHoldMs) {
        if (!e->gated.exchange(true)) {
            // 刚进入门控：复位 SRC 的内部延迟线，避免恢复播放时把"上一段的尾巴"混进第一拍
            std::lock_guard<std::mutex> lk(e->convMx);
            if (e->conv) AudioConverterReset(e->conv);
        }
        e->outGatedCb.fetch_add(1, std::memory_order_relaxed);
        e->outPrimed.store(false, std::memory_order_relaxed);   // 重新起播要重新攒抖动缓冲
        e->rb.discard(e->rb.level());
        e->outCB.fetch_add(1, std::memory_order_relaxed);
        e->outPeak.store(0.0f, std::memory_order_relaxed);   // 仪表不显示陈旧值
        // write to the real device：全零
        for (UInt32 b = 0; b < outOutputData->mNumberBuffers; ++b)
            std::memset(outOutputData->mBuffers[b].mData, 0,
                        outOutputData->mBuffers[b].mDataByteSize);
        return noErr;
    }
    e->gated.store(false, std::memory_order_relaxed);

    // ---- 抖动缓冲：攒够再拉（零缓冲垫 = 每次抖动都变成补零 = 嗒嗒声）----
    if (!e->outPrimed.load(std::memory_order_relaxed)) {
        const size_t lvl = e->rb.level();
        if (lvl < kPrefillFrames) {
            e->primeWaits.fetch_add(1, std::memory_order_relaxed);
            for (UInt32 b = 0; b < outOutputData->mNumberBuffers; ++b)
                std::memset(outOutputData->mBuffers[b].mData, 0,
                            outOutputData->mBuffers[b].mDataByteSize);
            e->outCB.fetch_add(1, std::memory_order_relaxed);
            return noErr;
        }
        e->outPrimed.store(true, std::memory_order_relaxed);
        peq_dbg("[peq] output primed: %zu frames (~%.1f ms)", lvl, (double)lvl * 1000.0 / kVirtualRate);
        fprintf(stderr, "[peq] jitter buffer primed: %zu frames (~%.1f ms)\n", lvl,
                (double)lvl * 1000.0 / kVirtualRate);
    }

    // debug: 输出读取路径二选一——有 converter 走 SRC（rb 192k -> target），无则直读（降级）
    {
        std::lock_guard<std::mutex> lk(e->convMx);
        if (e->conv) {
            ConvCtx ctx{&e->rb, e};
            UInt32 packets = nFrames;
            AudioBufferList convOut;
            convOut.mNumberBuffers = 1;
            convOut.mBuffers[0].mNumberChannels = kChannels;
            convOut.mBuffers[0].mDataByteSize = nFrames * kChannels * sizeof(float);
            convOut.mBuffers[0].mData = tmp.data();
            OSStatus st = AudioConverterFillComplexBuffer(e->conv, convInputCb, &ctx, &packets,
                                                          &convOut, nullptr);
            if (st != noErr && st != kAudioConverterErr_InvalidInputSize)
                peq_dbg("[peq] SRC fill err %d (got %u/%u frames)", (int)st, (unsigned)packets, (unsigned)nFrames);   // debug
            if (packets < nFrames)   // converter 供给不足：尾部静音（ring 欠载时 converter 回调已填静音，双保险）
                std::memset(tmp.data() + packets * kChannels, 0,
                            (nFrames - packets) * kChannels * sizeof(float));
            e->outUnderrunFrames.fetch_add(nFrames - packets, std::memory_order_relaxed);
        } else {
            // 降级路径（converter 未就绪）：直读 rb（仅启动瞬间可能出现）
            size_t got = e->rb.read(tmp.data(), nFrames);
            if (got < nFrames) {
                e->outUnderrunFrames.fetch_add(nFrames - got, std::memory_order_relaxed);
                std::memset(tmp.data() + got * kChannels, 0, (nFrames - got) * kChannels * sizeof(float));
            }
        }
    }
    e->outCB.fetch_add(1, std::memory_order_relaxed);
    {   // 水位采样（CAS 无锁，避免在实时线程加锁）
        const size_t lvl = e->rb.level();
        size_t cur = e->rbMin.load(std::memory_order_relaxed);
        while (lvl < cur && !e->rbMin.compare_exchange_weak(cur, lvl, std::memory_order_relaxed)) {}
        cur = e->rbMax.load(std::memory_order_relaxed);
        while (lvl > cur && !e->rbMax.compare_exchange_weak(cur, lvl, std::memory_order_relaxed)) {}
        if (e->outPrimed.load(std::memory_order_relaxed) && lvl < kPrefillLowWater)
            e->lowWaterHits.fetch_add(1, std::memory_order_relaxed);
        // 水位 EMA（alpha = 1/1024，tau ≈ 11.4ms×1024 ≈ 11.7 s）：
        // 必须在这里算——主循环 200 ms 采样会与输出回调（~11.4 ms）混叠，读数系统性偏高，
        // 控制器会误判"还在死区内"而不纠偏（实测过：eps 一直 0、缓冲垫一路掉）。
        double ema = e->levelEma.load(std::memory_order_relaxed);
        ema += ((double)lvl - ema) * (1.0 / 1024.0);
        e->levelEma.store(ema, std::memory_order_relaxed);
    }

    e->peq[0].processInterleaved(tmp.data(), nFrames, kChannels);

    {   // peak meter (post-EQ, pre-output)
        float pk = e->outPeak.load(std::memory_order_relaxed);
        for (size_t i = 0; i < nFrames * kChannels; ++i) {
            float a = std::fabs(tmp[i]);
            if (a > pk) pk = a;
        }
        e->outPeak.store(pk, std::memory_order_relaxed);
    }

    // write to the real device (interleaved or per-channel buffers)
    if (outOutputData->mNumberBuffers == 1 && ab.mNumberChannels == kChannels) {
        std::memcpy(ab.mData, tmp.data(), nFrames * kChannels * sizeof(float));
    } else {
        for (UInt32 b = 0; b < outOutputData->mNumberBuffers && b < (UInt32)kChannels; ++b) {
            AudioBuffer& ob = outOutputData->mBuffers[b];
            float* dst = static_cast<float*>(ob.mData);
            for (UInt32 f = 0; f < nFrames; ++f) dst[f] = tmp[f * kChannels + b];
        }
    }

    return noErr;
}

// status file for the GUI (device binding + volume sliders)
static void writeEngineStatus(const Engine& e, Float64 vRate, Float64 rRate) {
    std::string dir = ".";
    const size_t slash = e.confPath.find_last_of('/');
    if (slash != std::string::npos) dir = e.confPath.substr(0, slash);
    FILE* sf = fopen((dir + "/engine.status").c_str(), "w");
    if (sf) {
        fprintf(sf, "output_name=%s\noutput_rate=%.0f\nvirtual_rate=%.0f\n",
                deviceName(e.realDev).c_str(), rRate, vRate);
        fclose(sf);
    }
}

// 把 VfdPEQ 标称采样率对齐到目标率：SetProperty 可能返回 noErr 但值未生效
// （HAL 侧异步/客户端清理时序），所以设置后必须回读验证，失败带间隔重试。
static bool alignVirtualRate(Engine& e, Float64 want) {
    AudioObjectPropertyAddress ra = {kAudioDevicePropertyNominalSampleRate,
                                     kAudioObjectPropertyScopeGlobal,
                                     kAudioObjectPropertyElementMain};
    for (int i = 0; i < 5; ++i) {
        Float64 cur = deviceSampleRate(e.virtualDev);
        if (std::fabs(cur - want) < 1.0) return true;       // 已一致（含前次生效）
        Float64 w = want;
        OSStatus err = AudioObjectSetPropertyData(e.virtualDev, &ra, 0, nullptr, sizeof(w), &w);
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        if (err == noErr && std::fabs(deviceSampleRate(e.virtualDev) - want) < 1.0) return true;
    }
    return std::fabs(deviceSampleRate(e.virtualDev) - want) < 1.0;
}

// conf 的 output_name 变化 → 切换真实输出设备（主循环线程调用，不在 IO 线程动设备）
//
// 顺序至关重要：VfdPEQ 标称采样率的重对齐必须在它的 IOProc 停止时做——
// 设备 IO 运行中 SetProperty(nominal rate) 会被拒绝（启动时能对齐是因为当时 IO 还没起），
// 拒绝后输入/输出采样率持续失配 = 环形缓冲欠载 = 声音断断续续。
// 核心重绑定：把输出切到指定设备（含 IO 停/对齐/重启的完整顺序）
static void rebindToDevice(Engine& e, AudioDeviceID nd) {
    if (nd == kAudioObjectUnknown || nd == e.realDev) return;
    // 设备刚插回时枚举可能延迟：按名字确认存在，最多重试 1.5s
    for (int i = 0; i < 5; ++i) {
        if (findDeviceByName(deviceName(nd)) != kAudioObjectUnknown) break;
        peq_dbg("[peq] rebind target '%s' not enumerated yet, retry (%d/5)",deviceName(nd).c_str(), i + 1);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
    }
    {
        auto cfg = e.getCfg();
        if (cfg && !cfg->outputName.empty() && cfg->outputName == deviceName(nd)) {
            // 与配置一致：正常热切换
        }
    }
    const AudioDeviceID oldDev = e.realDev;
    peq_dbg("[peq] switching output: '%s' -> '%s'",oldDev != kAudioObjectUnknown ? deviceName(oldDev).c_str() : "(none)", deviceName(nd).c_str());

    // debug: A1——输入侧（SystemPEQ @192k 固定）在切换期间持续运行，不再 Stop/Start：
    // ① rate 已固定，无需停启腾位；② rb 持续有数据，输出 Start 无静默 IO cycles
    // （overload 风暴的诱因）；③ 减少 coreaudiod 的 IO workloop deinit/init 次数。
    // 2. 停+销毁旧输出（必须在真实设备上做，否则旧回调继续跑、和新回调抢数据）
    if (oldDev != kAudioObjectUnknown) watchOutRate(e, oldDev, false);
    if (oldDev != kAudioObjectUnknown && e.outProc) {
        AudioDeviceStop(oldDev, e.outProc);
        AudioDeviceDestroyIOProcID(oldDev, e.outProc);
        e.outProc = nullptr;
    }

    // debug: 3. 架构决策（用户批准）——SystemPEQ 固定 192k，不再重对齐到输出设备。
    // rate 翻转（44.1<->48）是驱动 IO 卡死 / overload 风暴 / underrun 的共同诱因。
    // 输出侧改用 Core Audio SRC 转换到目标设备采样率。
    ensureClientFloat32(nd, kAudioObjectPropertyScopeOutput, "output");   // 位深契约（见上）
    const Float64 rRate = deviceSampleRate(nd);
    rebuildConverter(e, rRate);   // SRC converter 按（新的）目标 rate 重建
    // ⚠️ EQ 系数也要按新率重算：biquad 的 a1/a2 是"以采样率归一化"的，
    //    44.1k↔48k 换设备不重算 ⇒ 频点偏 8.8%（宿主机判据见 tools/test_eq_rate.cpp）。
    redesignEq(e, rRate);          // 系数按新率重算（否则频点偏 8.8%）
    peq_dbg("[peq] EQ coefficients re-designed for %d Hz", (int)rRate);

    // 4. 绑定并启动新输出；失败则尽力恢复旧设备
    // debug: A2——输出 Start 前 rb 水位观测（A1 后输入持续写入，水位应充足；
    // 若不足说明切换耗时超过 rb 容量，需要扩容或延迟 Start）
    peq_dbg("[peq] rebind: rb level before output start = %zu frames (~%zu ms @192k)",
            e.rb.level(), e.rb.level() * 1000 / kVirtualRate);   // debug
    e.realDev = nd;
    bool ok = AudioDeviceCreateIOProcID(nd, outputDeviceProc, &e, &e.outProc) == noErr &&
              AudioDeviceStart(nd, e.outProc) == noErr;
    if (!ok) {
        peq_dbg("[peq] ERROR: cannot bind new output; restoring previous");
        e.realDev = oldDev;
        ok = oldDev != kAudioObjectUnknown &&
             AudioDeviceCreateIOProcID(oldDev, outputDeviceProc, &e, &e.outProc) == noErr &&
             AudioDeviceStart(oldDev, e.outProc) == noErr;
        if (ok) peq_dbg("[peq] restored output '%s'", deviceName(oldDev).c_str());
    }

    // debug: A1——输入侧持续运行，无需重启（见上）

    if (ok) {
        e.curOutputName = deviceName(e.realDev);
        watchOutRate(e, e.realDev, true);   // 运行中改采样率也能跟上（D）
        e.lastRebindAt.store(time(NULL));   // 抑制窗：rebind 完成后 3 s 内不做失联判定（防乒乓）
        writeEngineStatus(e, (Float64)kVirtualRate, rRate);
        peq_dbg("rebind DONE: '%s' @ %.0f Hz", deviceName(e.realDev).c_str(), rRate);   // debug
        peq_dbg("[peq] output now '%s' @ %.0f Hz", deviceName(e.realDev).c_str(), rRate);
    } else {
        peq_dbg("rebind FAILED to '%s'", deviceName(nd).c_str());   // debug
    }
}

// ---- 设备列表变化监听（VfdPEQ 之外设备的拔插检测）----
static OSStatus sysDevicesChangedCb(AudioObjectID, UInt32, const AudioObjectPropertyAddress*, void* client) {
    // debug: 设备列表变化 → 置引擎标志，主循环 2s 拍检查失联并降级
    // （⚠️ 修复记录：曾误用独立全局标志与 e.devicesChanged 断链，导致失联降级永不触发）
    if (client) ((Engine*)client)->devicesChanged.store(true);
    return noErr;
}
static void installDevicesListener(Engine& e) {
    static AudioObjectPropertyAddress pa = {kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal,
                                            kAudioObjectPropertyElementMain};
    AudioObjectAddPropertyListener(kAudioObjectSystemObject, &pa, sysDevicesChangedCb, &e);
}

// 配置驱动的热切换（conf output_name 变化时由主循环调用）
static void rebindOutputDevice(Engine& e) {
    auto cfg = e.getCfg();
    if (!cfg || cfg->outputName.empty()) return;
    AudioDeviceID nd = findDeviceByName(cfg->outputName);
    if (nd == kAudioObjectUnknown) {
        peq_dbg("[peq] output '%s' not found; keeping '%s'",cfg->outputName.c_str(), e.realDev != kAudioObjectUnknown ? deviceName(e.realDev).c_str() : "(none)");
        return;
    }
    rebindToDevice(e, nd);
}

// 输出设备失联（拔出/失联）时的自动降级：选一个可用输出重绑，保证声音不断
static void fallbackOutputDevice(Engine& e) {
    auto cfg = e.getCfg();
    AudioDeviceID nd = kAudioObjectUnknown;
    if (cfg && !cfg->outputName.empty()) nd = findDeviceByName(cfg->outputName);   // 配置设备若已恢复优先
    if (nd == kAudioObjectUnknown || nd == e.virtualDev) {
        for (auto d : allDevices()) {
            if (d == e.virtualDev || !hasOutputStream(d)) continue;
            if (transportType(d) == kAudioDeviceTransportTypeVirtual) continue;
            nd = d; break;                          // 第一个物理输出（通常是内建扬声器）
        }
    }
    if (nd == kAudioObjectUnknown) {
        peq_dbg("[peq] no output device available for fallback");
        return;
    }
    peq_dbg("[peq] output device lost, falling back to '%s'", deviceName(nd).c_str());
    rebindToDevice(e, nd);
}

// 虚拟设备（apps 往这里播放的那个）在 coreaudiod 重启 / 驱动重载 / 唤醒后会换 id、
// 标称率也会回到默认值。引擎没有它的输入流了（见方案 C），但仍必须：
//   ① 按名字重新找到它（只为了改采样率）；② 把它对齐回 192k（否则 App 按 44.1/48k 渲染，
//   而我们的 SRC/抓取环全按 192k 算 ⇒ 变调）；③ 重挂抓取共享内存（驱动会重建它）。
static void realignVirtual(Engine& e) {
    const AudioDeviceID nd = findDeviceByName("VfdPEQ 2ch");
    if (nd != kAudioObjectUnknown) e.virtualDev = nd;
    if (e.virtualDev == kAudioObjectUnknown) return;

    // 首选 192k（与 SRC/环的标称一致）。⚠️ 有 App 正在往设备里放音时 HAL 会拒绝改率，
    // 这种时候**不能硬当成 192k**（否则抓 48k 却按 192k 解释 = 4 倍速）。
    // 所以：对齐失败就跟随设备实际率，并把 SRC 按实际率重建。
    if (alignVirtualRate(e, (Float64)kVirtualRate)) {
        if (std::fabs(e.capRate - (Float64)kVirtualRate) > 1.0) {
            e.capRate = (Float64)kVirtualRate;
            rebuildConverter(e, e.convOutRate > 0 ? e.convOutRate : deviceSampleRate(e.realDev));
            fprintf(stderr, "[peq] capture rate -> %.0f Hz (aligned)\n", e.capRate);
        }
        return;
    }
    const Float64 cur = deviceSampleRate(e.virtualDev);
    if (cur > 1.0 && std::fabs(cur - e.capRate) > 1.0) {
        e.capRate = cur;
        rebuildConverter(e, e.convOutRate > 0 ? e.convOutRate : deviceSampleRate(e.realDev));
        fprintf(stderr, "[peq] capture rate -> %.0f Hz (device refused 192k; following device)\n", cur);
    }
}

// 抓取环可能被驱动重建（coreaudiod 重启）：magic 不对 / 长时间没有心跳 → 重挂
static void refreshCapture(Engine& e) {
    // ⚠️ 不能用"head 多久没动"判断对象是否被换掉：驱动重建环之后，如果没人消费，环会**写满**
    //    （head 卡在 capacity），head 同样"不动"⇒ 会误判成生产者停摆并反复重挂（实测死循环）。
    //    正确判据：名字对应的 shm 对象是否还是我们映射的那一个 —— 重建必然换 inode。
    // 读"当前名字指向的对象"的出生戳（短暂映射头部即可）
    uint64_t liveEpoch = 0;
    {
        int fd = shm_open(VFD_CAP_NAME, O_RDWR, 0600);
        if (fd >= 0) {
            struct stat st{};
            if (fstat(fd, &st) == 0 && (size_t)st.st_size >= sizeof(vfd_cap_header)) {
                void* m = mmap(nullptr, sizeof(vfd_cap_header), PROT_READ, MAP_SHARED, fd, 0);
                if (m != MAP_FAILED) {
                    const vfd_cap_header* h = (const vfd_cap_header*)m;
                    if (h->magic == VFD_CAP_MAGIC) liveEpoch = h->epoch;
                    munmap(m, sizeof(vfd_cap_header));
                }
            }
            ::close(fd);
        }
    }
    const bool objectChanged = (liveEpoch != 0 && e.capEpoch != 0 && liveEpoch != e.capEpoch);
    const bool broken = (e.cap != nullptr && e.cap->magic != VFD_CAP_MAGIC);
    if (e.cap != nullptr && !objectChanged && !broken) return;

    if (e.cap) {
        munmap(e.cap, vfd_cap_bytes(e.cap->capacity_frames, e.cap->channels));
        e.cap = nullptr;
    }
    e.cap = attachCapture();
    e.capEpoch = e.cap ? e.cap->epoch : 0;
    if (e.cap == nullptr) return;
    // 丢掉环里的残留（驱动重建后可能已经写满）：把 tail 推到 head，从"现在"开始播
    __atomic_store_n(&e.cap->tail, __atomic_load_n(&e.cap->head, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
    e.rb.discard(e.rb.level());
    e.outPrimed.store(false, std::memory_order_relaxed);
    fprintf(stderr, "[peq] capture ring (re)attached: %llu frames (epoch %llu)\n",
            (unsigned long long)e.cap->capacity_frames, (unsigned long long)e.capEpoch);
}

// 每 2 s 拍校验一次「当前绑定是否还成立」。
// 为什么不能只靠 devicesChanged 通知：睡眠唤醒 / coreaudiod 重启这类场景下，
// 设备列表可能只是「同一台设备换了 id」——名字没变，失联检查看不见；
// 而旧 id 上的 IOProc 已经是死的（声音没了但无人报错）。
static void verifyBindings(Engine& e) {
    // ① 输入侧：虚拟设备必须在，且 id / 名字与本地记录一致
    realignVirtual(e);
    refreshCapture(e);
    // ② 输出侧：名字还在但 id 变了 ⇒ 按名字重绑；名字都没了 ⇒ 降级
    if (e.realDev == kAudioObjectUnknown || e.curOutputName.empty()) return;
    if (time(NULL) - e.lastRebindAt.load() < 3) return;   // 刚 rebind 过：给它 3 s 静默期
    if (deviceName(e.realDev) == e.curOutputName) return;  // 一切正常
    const AudioDeviceID nd = findDeviceByName(e.curOutputName);
    if (nd != kAudioObjectUnknown) {
        peq_dbg("[peq] output id changed -> rebind '%s'", e.curOutputName.c_str());
        rebindToDevice(e, nd);
    } else {
        peq_dbg("[peq] output '%s' vanished -> fallback", e.curOutputName.c_str());
        fallbackOutputDevice(e);
    }
}

int main(int argc, char** argv) {
    peq_dbg_init("ENG");   // debug
    Engine e;
    peq_dbg("engine starting (pid %d)", (int)getpid());   // debug
    // 默认 conf 路径相对可执行文件定位（engine/build/peq_engine -> engine/peq.conf），
    // 不受启动目录影响；argv[1] 仍可覆盖
    {
        char buf[4096];
        uint32_t sz = sizeof(buf);
        std::string def = "peq.conf";
        if (_NSGetExecutablePath(buf, &sz) == 0) {
            std::string p = buf;
            const size_t s1 = p.find_last_of('/');      // .../engine/build
            const size_t s2 = (s1 == std::string::npos) ? std::string::npos : p.rfind('/', s1 - 1);
            if (s2 != std::string::npos) def = p.substr(0, s2) + "/peq.conf";   // .../engine/peq.conf
        }
        e.confPath = argc > 1 ? argv[1] : def;
    }

    // 抓取环（方案 C）：驱动在 Initialize 里创建；coreaudiod 刚重启时可能还没建好，重试
    for (int i = 0; i < 10 && e.cap == nullptr; ++i) {
        e.cap = attachCapture();
        if (e.cap) e.capEpoch = e.cap->epoch;
        if (e.cap) break;
        peq_dbg("[peq] capture ring not ready, retrying (%d/10)...", i + 1);
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    if (e.cap == nullptr) {
        fprintf(stderr, "ERROR: capture ring /vfdpeq_capture missing.\n");
        fprintf(stderr, "       driver too old or not installed (needs VfdPEQ.driver >= 0.2.0).\n");
        return 1;
    }
    fprintf(stderr, "[peq] capture ring: %llu frames, %u ch @ %u Hz\n",
            (unsigned long long)e.cap->capacity_frames, e.cap->channels, e.cap->sample_rate);
    e.virtualDev = findDeviceByName("VfdPEQ 2ch");   // 只用于对齐标称率
    Float64 vRate = deviceSampleRate(e.virtualDev);

    // ---- pick real output device: conf output_name > argv[2] > interactive ----
    AudioDeviceID realDev = kAudioObjectUnknown;
    std::string confOutput;
    {
        auto pre = loadConfig(e.confPath.c_str(), (int)vRate);
        if (pre) confOutput = pre->outputName;
    }
    if (argc > 2) {
        realDev = findDeviceByName(argv[2]);
        if (realDev == kAudioObjectUnknown) {
            peq_dbg("[peq] output device '%s' not found, showing picker", argv[2]);
        }
    }
    if (realDev == kAudioObjectUnknown && !confOutput.empty()) {
        realDev = findDeviceByName(confOutput);
        if (realDev != kAudioObjectUnknown)
            peq_dbg("[peq] output device from config: '%s'", confOutput.c_str());
        else
            peq_dbg("[peq] output device '%s' (from config) not found, showing picker",confOutput.c_str());
    }
    // 配置设备彻底不可用时：降级到第一个可用输出（通常内建扬声器），保证引擎总能启动。
    // 运行期失联的降级语义与此一致（fallbackOutputDevice）。
    if (realDev == kAudioObjectUnknown) {
        for (auto d : allDevices()) {
            if (d == e.virtualDev || !hasOutputStream(d)) continue;
            if (transportType(d) == kAudioDeviceTransportTypeVirtual) continue;
            realDev = d;
            peq_dbg("[peq] falling back to first available output: '%s'",deviceName(d).c_str());
            break;
        }
    }
    if (realDev == kAudioObjectUnknown)
        realDev = pickOutputDeviceInteractive(e.virtualDev);
    if (realDev == kAudioObjectUnknown) {
        fprintf(stderr, "ERROR: no output device selected\n");
        return 1;
    }
    e.realDev = realDev;   // 尽早赋值：writeEngineStatus 等下游都依赖它
    e.curOutputName = deviceName(realDev);
    Float64 rRate = deviceSampleRate(realDev);
    fprintf(stderr, "\n[peq] VfdPEQ @ %.0f Hz  ->  '%s' @ %.0f Hz\n",
            vRate, deviceName(realDev).c_str(), rRate);

    // debug: 架构决策（用户批准）——SystemPEQ 固定 192kHz，输出侧用 Core Audio SRC
    // 转换到目标设备采样率；不再跟随输出设备重对齐（rate 翻转是 overload/churn/underrun 的共同诱因）
    vRate = (Float64)kVirtualRate;
    if (alignVirtualRate(e, kVirtualRate)) {
        vRate = deviceSampleRate(e.virtualDev);
        peq_dbg("[peq] SystemPEQ nominal rate fixed at %.0f Hz", vRate);   // debug
    } else {
        peq_dbg("[peq] WARNING: SystemPEQ 192k align failed (running at %.0f Hz); SRC input rate mismatch", vRate);   // debug
    }

    // status file for the GUI (device binding + volume sliders)
    writeEngineStatus(e, vRate, rRate);

    // ---- initial config ----
    // debug: EQ 系数采样率 = 输出设备 rate（EQ 在 SRC 之后的目标 rate 域做）
    struct stat st{};
    if (stat(e.confPath.c_str(), &st) == 0) e.confMtime = st.st_mtime;
    rebuildConverter(e, rRate);   // debug: 启动即建 SRC converter（目标 = 初始输出设备）
    e.setCfg(loadConfig(e.confPath.c_str(), (int)rRate));
    auto initCfg = e.getCfg();
    if (initCfg) peq_dbg_set_enabled(initCfg->debugLogging);   // 默认关，由 conf 的 debug_logging 打开
    if (!initCfg) {
        peq_dbg("[peq] WARNING: %s not found, starting bypass (0 bands)", e.confPath.c_str());
        auto bypass = std::make_shared<PEQConfig>();
        bypass->sampleRate = (int)rRate;
        e.setCfg(bypass);
        initCfg = e.getCfg();
    } else {
        peq_dbg("[peq] loaded L=%zu R=%zu bands from %s (lr=%d)",initCfg->bands[0].size(), initCfg->bands[1].size(), e.confPath.c_str(), (int)initCfg->lrMode);
    }
    for (auto& p : e.peq) p.prepare(e.getCfg(), kChannels);

    // shared-memory spectrum feed for the GUI (best-effort)
    e.shm = shmring::ShmFrameRing::create("/vfdpeq_audio", kChannels, (uint32_t)vRate, 1 << 16);
    if (!e.shm) peq_dbg("[peq] WARNING: shm create failed, GUI spectrum unavailable");

    // 位深契约：我们只会写 float32（见 ensureClientFloat32 注释），启动时就把这件事校验/声明清楚
    ensureClientFloat32(realDev, kAudioObjectPropertyScopeOutput, "output");
    ensureClientFloat32(e.virtualDev, kAudioObjectPropertyScopeInput, "input");

    // ---- output: IOProc directly on the chosen real device (no AudioUnit ambiguity) ----
    // ⚠️ realDev 必须写入 e.realDev：rebind 的停/销毁旧回调都依赖它
    e.realDev = realDev;
    if (AudioDeviceCreateIOProcID(realDev, outputDeviceProc, &e, &e.outProc) != noErr) {
        fprintf(stderr, "ERROR: cannot create IOProc on output device\n");
        return 1;
    }
    if (AudioDeviceStart(realDev, e.outProc) != noErr) { fprintf(stderr, "ERROR: cannot start output IOProc\n"); return 1; }
    watchOutRate(e, e.realDev, true);   // 启动路径也要挂：运行中改采样率（D）全靠它

    // ---- input：方案 C —— 没有输入流，音频来自驱动写的共享内存（见 pullCapture）----
    peq_dbg("IO started: virtualDev=0x%x realDev=0x%x (%s)",   // debug
            (unsigned)e.virtualDev, (unsigned)e.realDev, deviceName(e.realDev).c_str());

    installDevicesListener(e);
    peq_dbg("[peq] engine running. Ctrl+C to stop. Editing %s hot-reloads.", e.confPath.c_str());

    // Ctrl+C / SIGTERM -> graceful shutdown (release devices + shm unlink)
    static std::atomic<bool>* stopFlag = &e.running;
    signal(SIGINT,  [](int){ stopFlag->store(false); });
    signal(SIGTERM, [](int){ stopFlag->store(false); });

    // debug: main loop 0.2s tick — hot-reload + device management all here (non-RT thread)
    int hbCount = 0;
    int verifyTick = 0;   // 绑定校验计数（每 10 拍 = 2 s，与心跳同拍）
    while (e.running) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        // ① 热加载（200 ms 一拍，主循环线程）：stat + 解析 + 系数重算都在这里做。
        //    ⚠️ 系数必须按**输出设备采样率**设计——EQ 处理的是 SRC 之后的目标率音频。
        //    （历史 bug：这段曾在 IOProc 里用虚拟设备的 192k 设计 ⇒ 频点搬到 44.1/192 = 0.23×）
        {
            struct stat st{};
            if (stat(e.confPath.c_str(), &st) == 0 && st.st_mtime != e.confMtime) {
                e.confMtime = st.st_mtime;
                peq_dbg("hot-reload: loadConfig begin");   // debug
                if (auto cfg = loadConfig(e.confPath.c_str(),
                                          (int)(e.realDev != kAudioObjectUnknown ? deviceSampleRate(e.realDev)
                                                                                 : (Float64)kVirtualRate))) {
                    for (auto& p : e.peq) p.prepare(cfg, kChannels);
                    e.setCfg(cfg);
                    peq_dbg("hot-reload: config reloaded (eqRate=%d Hz, L=%zu R=%zu lr=%d preamp=%.1f/%.1f bypass=%d)",
                            cfg->sampleRate, cfg->bands[0].size(), cfg->bands[1].size(),
                            (int)cfg->lrMode, cfg->preampDb[0], cfg->preampDb[1], (int)cfg->bypass);
                    if (!cfg->outputName.empty() && cfg->outputName != e.curOutputName) {
                        peq_dbg("hot-reload: output target changed -> rebind");   // debug
                        e.rebindOutput.store(true);
                    }
                } else {
                    peq_dbg("hot-reload: loadConfig returned NULL");   // debug
                }
            }
        }
        // ② 设备失联降级（拔出耳机 → 自动切到可用输出）
        if (e.devicesChanged.exchange(false)) {
            if (time(NULL) - e.lastRebindAt.load() < 3) {
                peq_dbg("skip lost-device check: within rebind suppression window");   // debug
            } else if (e.realDev != kAudioObjectUnknown &&
                       findDeviceByName(deviceName(e.realDev)) == kAudioObjectUnknown) {
                fallbackOutputDevice(e);
            }
        }
        // ②.5 漂移控制（慢环）：把 rb 水位拉回 kPrefillFrames。
        // 两套晶振实测 ~-45 ppm：不纠偏的话 25 ms 缓冲垫 8 分钟就被吃干 ⇒ 又回到补零嗒嗒声。
        {
            const double sm = e.levelEma.load(std::memory_order_relaxed);   // 音频线程维护，无偏
            const double err = (double)kPrefillFrames - sm;
            double eps = 0.0;
            if (std::fabs(err) > kDriftDeadband) {               // 死区防抖
                const double e2 = err - (err > 0 ? kDriftDeadband : -kDriftDeadband);
                // ⚠️ 符号：重采样环的**平均产出率 = 1/(1+ε)**（宿主机仿真已验：
                //    ε=+200ppm ⇒ 实际 -199ppm，ε=-200ppm ⇒ +201ppm）。
                //    所以"篮子浅了要补帧" 必须用 ε<0 ⇒ 这里取负号。
                eps = -e2 / (kVirtualRate * kDriftSettleSec);
                eps = std::max(-kDriftMaxEps, std::min(kDriftMaxEps, eps));
            }
            e.driftEps.store(eps, std::memory_order_relaxed);
        }
        // ②.6 输出设备采样率在运行中被改？（Audio MIDI Setup / 设备重协商 / 唤醒后）
        //     不跟上的话：SRC 还按旧率产出，设备按新率消费 ⇒ 变调（44.1→48 = +8.8%）。
        if (e.outRateChanged.exchange(false) && e.realDev != kAudioObjectUnknown) {
            const Float64 nr = deviceSampleRate(e.realDev);
            if (nr > 0.0 && std::fabs(nr - e.convOutRate) > 1.0) {
                peq_dbg("[peq] output nominal rate changed %.0f -> %.0f Hz -> rebuild SRC + EQ",
                        e.convOutRate, nr);
                fprintf(stderr, "[peq] output rate %.0f -> %.0f Hz (SRC + EQ rebuilt)\n",
                        e.convOutRate, nr);
                ensureClientFloat32(e.realDev, kAudioObjectPropertyScopeOutput, "output");  // 变率后重校位深
                rebuildConverter(e, nr);
                redesignEq(e, nr);
                writeEngineStatus(e, (Float64)kVirtualRate, nr);
            }
        }
        // ③ rebind（conf 的 output_name 变化 → 引擎热切换输出设备）
        if (e.rebindOutput.exchange(false)) rebindOutputDevice(e);
        // ④ 每 2 s 拍校验绑定是否还成立（睡眠唤醒 / coreaudiod 重启 / 同名字新 id）
        if (++verifyTick % 10 == 0) verifyBindings(e);
        // ④ heartbeat（每 10 拍 = 2s 一条）+ stats
        if (++hbCount % 10 != 0) continue;
        static uint64_t lastIn = 0, lastInF = 0, lastOutU = 0, lastOutCB = 0;
        static bool rbInit = false;
        if (!rbInit) { rbInit = true; e.rbMin.store(SIZE_MAX); }
        uint64_t inCB   = e.inCB.load();
        uint64_t inF    = e.inFramesGot.load();
        uint64_t dropF  = e.inFramesDropped.load();
        uint64_t outU   = e.outUnderrunFrames.load();
        uint64_t outCBn = e.outCB.load();
        float inPk      = e.inPeak.exchange(0.0f, std::memory_order_relaxed);
        float outPk     = e.outPeak.exchange(0.0f, std::memory_order_relaxed);
        // 隐藏欠载 + rb 水位（心跳窗口内）：starve 是"内容被补零"的真凶指标
        const uint64_t starveF = e.convStarvedFrames.load();
        static uint64_t lastStarve = 0;
        const size_t rbLo = e.rbMin.exchange(SIZE_MAX), rbHi = e.rbMax.exchange(0);
        e.rbMin.store(SIZE_MAX);
        peq_dbg("hb: inCB=%llu(+%llu) drop=%llu underrun=%llu(+%llu) starve=%llu(+%llu) rb[%lld..%lld] primed=%d primeWait=%llu low=%llu eps=%+.1fppm gated=%llu | outCB=%llu(+%llu) peak: in=%.4f out=%.4f",
                (unsigned long long)inCB, (unsigned long long)(inCB - lastIn),
                (unsigned long long)dropF,
                (unsigned long long)outU, (unsigned long long)(outU - lastOutU),
                (unsigned long long)starveF, (unsigned long long)(starveF - lastStarve),
                (long long)(rbLo == SIZE_MAX ? 0 : rbLo), (long long)rbHi,
                (int)e.outPrimed.load(std::memory_order_relaxed),
                (unsigned long long)e.primeWaits.load(),
                (unsigned long long)e.lowWaterHits.load(),
                e.driftEps.load() * 1e6,
                (unsigned long long)e.outGatedCb.load(),
                (unsigned long long)outCBn, (unsigned long long)(outCBn - lastOutCB),
                inPk, outPk);
        lastStarve = starveF;
        lastIn = inCB; lastInF = inF; lastOutU = outU; lastOutCB = outCBn;
    }

    AudioDeviceStop(e.realDev, e.outProc);
    AudioDeviceDestroyIOProcID(e.realDev, e.outProc);
    if (e.shm) e.shm->destroy();
    peq_dbg("[peq] bye");
    return 0;
}

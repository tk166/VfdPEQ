// shm_capture.h —— 驱动(生产者) → 引擎(消费者) 的音频抓取环
//
// 背景（方案 C）：如果驱动暴露输入流，任何 App（包括我们自己的引擎）打开它都会被 macOS
// 算作"访问麦克风"：菜单栏出现常驻麦克风占用指示、第三方 App 反复弹权限框。
// 所以驱动**完全不带输入流**，改为把 App 渲染进来的音频直接写进这块共享内存；
// 引擎只读共享内存 ⇒ 全链路没有任何音频输入，也就没有麦克风图标。
//
// 布局：spSC 单生产者/单消费者，head 单调递增（写入帧数），tail 单调递增（消费帧数）。
// ⚠️ 两边都要用 __atomic 内置函数访问 head/tail：驱动是 C、引擎是 C++，
//    用同一套内置函数才能保证同一份 ABI（不要用 std::atomic 与裸变量混搭）。
#pragma once

#include <stddef.h>
#include <string.h>
#include <stdint.h>

#define VFD_CAP_NAME    "/vfdpeq_capture"
#define VFD_CAP_MAGIC   0x56434650u   /* 'VCFP' */
#define VFD_CAP_VERSION 3u

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t channels;
    uint32_t sample_rate;
    uint64_t capacity_frames;
    uint64_t head;          // 生产者：已写入帧数（单调）
    uint64_t tail;          // 消费者：已消费帧数（单调）
    uint64_t dropped;       // 环满时丢掉的帧数（诊断）
    uint32_t writing;       // 最近一次写入的帧数（心跳，0 = 生产者停了）
    uint32_t reserved0;
    // 「出生戳」：驱动每次创建对象时写入（mach_absolute_time）。
    // 引擎用它判定"我映射的还是不是当前这个对象"——驱动重建环时它会变。
    // ⚠️ 不能用 inode：macOS 的 POSIX shm 对象 fstat().st_ino 恒为 0（实测）。
    uint64_t epoch;
} vfd_cap_header;

typedef char vfd_cap_header_size_check[(sizeof(vfd_cap_header) == 64) ? 1 : -1];

static inline float* vfd_cap_data(vfd_cap_header* h) {
    return (float*)((char*)h + sizeof(vfd_cap_header));
}
static inline const float* vfd_cap_data_c(const vfd_cap_header* h) {
    return (const float*)((const char*)h + sizeof(vfd_cap_header));
}
static inline size_t vfd_cap_bytes(uint64_t capacity_frames, uint32_t channels) {
    return sizeof(vfd_cap_header) + (size_t)capacity_frames * channels * sizeof(float);
}

// ---- 生产者（驱动）----
// 返回实际写入的帧数；环满时丢弃并累加 dropped（不阻塞实时线程）
static inline uint32_t vfd_cap_write(vfd_cap_header* h, const float* src, uint32_t frames) {
    if (h == NULL || frames == 0) return 0;
    const uint64_t cap = h->capacity_frames;
    const uint32_t ch = h->channels;
    uint64_t head = __atomic_load_n(&h->head, __ATOMIC_RELAXED);
    const uint64_t tail = __atomic_load_n(&h->tail, __ATOMIC_ACQUIRE);
    const uint64_t freeFrames = cap - (head - tail);
    if ((uint64_t)frames > freeFrames) {
        __atomic_fetch_add(&h->dropped, (uint64_t)frames - freeFrames, __ATOMIC_RELAXED);
        frames = (uint32_t)freeFrames;
        if (frames == 0) return 0;
    }
    float* buf = vfd_cap_data(h);
    const uint64_t pos = head % cap;
    const uint64_t lin = ((uint64_t)frames < cap - pos) ? (uint64_t)frames : (cap - pos);
    memcpy(buf + pos * ch, src, (size_t)lin * ch * sizeof(float));
    if ((uint64_t)frames > lin)
        memcpy(buf, src + lin * ch, (size_t)((uint64_t)frames - lin) * ch * sizeof(float));
    __atomic_store_n(&h->head, head + frames, __ATOMIC_RELEASE);
    __atomic_store_n(&h->writing, frames, __ATOMIC_RELAXED);
    return frames;
}

// ---- 消费者（引擎）----
// 返回实际读到的帧数（不超过 frames）
static inline uint32_t vfd_cap_read(vfd_cap_header* h, float* dst, uint32_t frames) {
    if (h == NULL || frames == 0) return 0;
    const uint64_t cap = h->capacity_frames;
    const uint32_t ch = h->channels;
    uint64_t tail = __atomic_load_n(&h->tail, __ATOMIC_RELAXED);
    const uint64_t head = __atomic_load_n(&h->head, __ATOMIC_ACQUIRE);
    const uint64_t avail = head - tail;
    if (avail == 0) return 0;
    if ((uint64_t)frames > avail) frames = (uint32_t)avail;
    const float* buf = vfd_cap_data_c(h);
    const uint64_t pos = tail % cap;
    const uint64_t lin = ((uint64_t)frames < cap - pos) ? (uint64_t)frames : (cap - pos);
    memcpy(dst, buf + pos * ch, (size_t)lin * ch * sizeof(float));
    if ((uint64_t)frames > lin)
        memcpy(dst + lin * ch, buf, (size_t)((uint64_t)frames - lin) * ch * sizeof(float));
    __atomic_store_n(&h->tail, tail + frames, __ATOMIC_RELEASE);
    return frames;
}

// 可用帧数（引擎用来判断是新驱动还是旧驱动：旧驱动压根不建这块内存）
static inline uint64_t vfd_cap_avail(const vfd_cap_header* h) {
    if (h == NULL) return 0;
    return __atomic_load_n(&h->head, __ATOMIC_ACQUIRE) - __atomic_load_n(&h->tail, __ATOMIC_RELAXED);
}

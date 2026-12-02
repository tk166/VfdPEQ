# VfdPEQ 状态报告

## 最终状态：✅ 已通关（重启电脑后全部功能正常）

- coreaudiod: 4.6% 稳定
- VfdPEQ 驱动: /Library/Audio/Plug-Ins/HAL/VfdPEQ.driver 已安装
- 引擎: 运行中，192k 固定采集 + SRC 转换到 DX1 II @ 48k
- LaunchAgent: ~/Library/LaunchAgents/dev.vfdpeq.gui.plist（开机自启）
- 配置: ~/.config/vfdpeq/peq.conf

## 已解决的问题 ✓

1. 192kHz 固定采样率 + Core Audio SRC（AudioConverter 拉取模式）—— 切换丝滑、声音正常、underrun=0
2. 驱动常驻架构 —— Core 开关只管引擎启停；驱动按需安装（启动时检测）；卸载走 uninstall.sh
3. NSMenu 模态跟踪吞右键 UP → 0.5s hover 自恢复（注入"全键释放 + leave/re-enter"事件对）
4. About 窗口（ImGui 模态弹窗）—— 仓库链接（Selectable + NSWorkspace openURL）+ Debug 开关（NSSwitch 持久化 conf）
5. 配置路径 ~/.config/vfdpeq/（双模式 dev/bundle 统一；App Support 旧位置自动迁移）
6. Launch at login（plist 写 /tmp → privileged script 安装到 ~/Library/LaunchAgents → 用户身份 launchctl load）
7. Quit 零密码（驱动常驻后无卸载，退出只停引擎）
8. 密码框 prompt 带中文说明（osascript prompt 前置语序修复）
9. App 形态：Accessory（Dock 隐藏）+ 窗口无三键 + 状态栏全权控制
10. 状态栏 SVG 图标三态（Swift NSImage 渲染 alpha 保留 → template 模式）
11. DMG 打包（Applications 快捷方式 + 一键卸载 .command）
12. coreOn 安装驱动后等待 coreaudiod 就绪（轮询 + 3s 稳定延迟）

## 曾关闭的 P0

### coreaudiod spin 死循环（已通过重启电脑解决）
- **现象**：VfdPEQ 驱动加载后 coreaudiod 进入 100%+ CPU spin
- **隔离实验实锤**：移走 VfdPEQ → coreaudiod 恢复 0%；装回 → 复发
- **根因层**：Apple 的 AudioServerPlugIn 框架在 macOS 26.5.2 上不稳定
  - `HALS_IOContext_Legacy_Impl::IOWorkLoopDeinit` 后 spin
  - `HALS_Object::Activate/ReleaseObject` churn
  - OverloadReporter 队列积压
  - TCC 拒绝无 NSMicrophoneUsageDescription 的 app（已修复：Info.plist 加 key）
- **上游关联**：BlackHole #904（macOS 27 同类）、#889（macOS 26 已关闭）
- **解决**：重启电脑清除 coreaudiod 深层状态；TCC 修复后不再复发
- **遗留**：如频繁装卸驱动后复发，重启电脑即可恢复；长期方案是 DriverKit 迁移

## 关键文件

| 文件 | 说明 |
|---|---|
| `driver/src/VfdPEQ.c` | 驱动（= BlackHole HEAD + 符号改名，零功能差异） |
| `engine/main.cpp` | 引擎（192k 固定 + SRC + 热加载 + 设备管理 + 确认制编辑） |
| `gui/main.mm` | GUI（托盘 + ImGui/Metal + About 弹窗 + 全部生命周期管理） |
| `common/peq_conf.hpp` | 配置解析（含 debug_logging 字段） |
| `common/dbglog.h` | 统一日志（运行时开关 + 驱动/O2 兼容） |
| `package.sh` | 一键构建+打包（--build 参数全组件重编 → .app → DMG） |
| `scripts/uninstall.command` | DMG 一键卸载（双击运行） |
| `scripts/uninstall.sh` | 手动彻底清痕 |
| `tools/svg2png.swift` | SVG→PNG 渲染工具（Swift NSImage，alpha 保留） |
| `gui/vfd/vfd_decim.h` | 频谱前级 4:1 抗混叠抽取（192k→48k，383 tap Kaiser FIR） |
| `tools/test_peq_conf.cpp` | 配置层验收（`restore_name` 往返 + 引擎不把设备名当 band） |
| `tools/test_vfd_spectrum.cpp` | 频谱链宿主机验收（抽取/静音空转/成本对照/环缓冲 discard） |
| `tools/measure_cpu.sh` | 三态 CPU 采样（静音 / 播放中 / 窗口隐藏，增量口径） |

## 构建与安装

```bash
./package.sh --build 0.3.12   # 全组件重编 + .app + DMG
sudo scripts/uninstall.sh    # 彻底卸载（清全部痕迹）
```

### v0.3.12 包含（0.3.0 + 0.3.1 采样率/位深 + 0.3.2 minos 门禁 + 方案 C 无输入流）

| 批次 | 内容 | 验证 |
|---|---|---|
| 能耗 | 频谱 4:1 抽取→48k、错开刷新、静音不算 FFT；引擎静音门（3 s 迟滞）；30 fps + 只在变化时出图 + 不可见零绘制；debug 默认关 | 真机 A/B：播放 54.8%→15%、静音 54.3%→2%、遮挡 54.2%→0.6% |
| 生命周期 | 控制面 1 Hz 心跳（与渲染解耦）、信号掩码重解（退出/重启不再卡死）、睡眠唤醒监听、引擎 `verifyBindings`（输入重绑 + 192k 重对齐） | 托盘隐藏态下掉线→记录→重连→恢复全链路通过；`kill -TERM` 干净退出 |
| 设备 | `restore_name`「掉线前设备」+ 重连自动恢复；用户手选则改写为惰性值避免误生效 | 本批已真机验证（含聚合设备造“同名新 id”） |
| UI | `DEVICE>` / 托盘 Device 菜单显示 `Running: <真在跑的设备>` + ✓，同名设备去重，待恢复提示 | `running ≠ conf` 瞬间已实测 |
| **EQ 段数** | **13 段 slots（`Screen::kBandRows`），默认只开前 10 段**；老用户的 10 段 conf 不动，只追加 3 个「可启用但默认关」的槽位；屏高/窗口高度由段数推导（`rowsForBands()`） | 宿主机 `test_peq_conf` 的 `ensureBandSlots` 5 组判据 + 真机 `layout ok: rows=265 bands=13 gap=19`；窗口 680×854 |

新增工具：`tools/preview_layout.cpp`——把点阵面板在宿主机渲染成 BMP，改行数/段数这类"只能靠眼睛"的改动不用装机就能自查（本次就是靠它确认 13 行不重叠、后 3 行是暗的）。

### 安装后自检（生命周期测试前先看这两条）

1. **About 弹窗顶部应显示 `VfdPEQ v0.3.12 (app)`**（从 dev 构建启动会显示 `vdev (dev build)`）——用来确认装的不是旧二进制。
2. 托盘 Device 菜单第一行 `Running: <设备>` 应等于你实际在听的那台。
3. ⚠️ **必须从 `/Applications` 里启动后再开启 Launch at Login**（代码已加防呆：从 `/Volumes/…` 启用会被拒并弹提示）。
4. 开机时若声音先落在另一台设备、1~3 秒后切回你的 DAC：这是「掉线记录 + 自动恢复」在工作（预期行为），不是故障。

## 能耗优化（第 1 批，针对 macOS 报「高耗能」）

三个乘数叠在一起才是「高耗能」的来源：**192 kHz 把频谱 FFT 档位整体放大 4 倍 ×
每帧全档重算 × 60 fps 无条件出图**（都不是 EQ 本身的问题——10 段 biquad 便宜到测不出来）。

| 项 | 改前 | 改后 |
|---|---|---|
| 频谱分析 | 7.1 ms/帧 @60 fps ≈ **43% 单核** | 0.6 ms/帧 @30 fps ≈ **1.8% 单核** |
| 静音时 | 补静音样本 ⇒ 照样全档跑 FFT | `Analyzer::idle()` 只回落，**0 次 FFT** |
| 引擎静音时 | 192k→目标率 SRC + EQ 一直空跑 | 输入静默 >3 s ⇒ 全零直出，跳过 SRC/EQ |
| 出图 | 60 fps 无条件整帧渲染 + 全量纹理上传 | 30 fps，只在有变化时出图；窗口不可见零绘制 |
| 调试日志 | 常驻写日志（≈1.3 行/秒）+ `log stream` 子进程 | 默认关；只在 conf `debug_logging 1` 时开 |

实现要点：

1. **`gui/vfd/vfd_decim.h`（新）** —— 4:1 抗混叠抽取（192k→48k，383 tap Kaiser-sinc FIR，
   通带 ≤21.6 kHz 0 dB、阻带 ≥24 kHz ~-120 dB、成本 0.2 ms/帧）。分析器从此固定跑 48 kHz；
   **音频链路（192k / EQ / SRC）完全不动**，只有「看图」这一路降采样。
2. **分析器参数**（`gui/main.mm::rebuildAnalyzer`）：`maxFftOrder=17`、`stageStagger=true`、
   `maxStaggerDivisor=4`（最慢档 30 fps 下 133 ms 一拍，不至于「半秒跳一下」）、
   `bands=488`（显示只有 122 列，原来的 16385 个频段纯属白算）。
3. **`Analyzer::idle(dt)`**（`gui/vfd/vfd_dsp.h`）：静音/无数据时只做柱体回落，不碰 FFT。
4. **GUI 三级门控**（`gui/main.mm`）：
   - ① 窗口隐藏/被完全遮挡 ⇒ `MTKView.paused`，**零回调零绘制**；
   - ② 静默探针档 4 fps：只推进音频拍（抽 shm / 抽取 / 门控），不碰屏幕与纹理；
   - ③ 动画档 30 fps：有音频 / 有鼠标键盘 / 参数在改 / 辉光在收尾时才画。
5. **引擎静音门控**（`engine/main.cpp`）：`mach_absolute_time` 判「最近 >3 s 没有非零输入」
   ⇒ 输出全零、`rb.discard()` 抽干（否则恢复播放要先吐 0.68 s 历史静音）、进门控时
   `AudioConverterReset`。心跳行新增 `gated=` 计数，可验证门控真的生效。
   ⚠️ **3 s 是结束迟滞**（不是 100 ms）：切歌/换曲之间常有 0.5~2 s 零样本空档，
   100 ms 就关门 ⇒ 进门控要复位 SRC，恢复时听感上是**一下 kick**。
6. **回落动画走完才算完工**：`Analyzer::settling()` + `MeterBank::settling()`
   （`gui/vfd/vfd_dsp.h`）——柱体 55 dB/s（~1.4 s）、峰值帽 21 dB/s（~3.7 s）、
   VU 弹道（功率 0.3 s 一阶）≈ 14.5 dB/s（~4.2 s）三者**时间常数差一倍多**，
   用固定时长收尾必然「卡在最后一帧」；GUI 在静音后先保 3 s（`kSilenceHoldSeconds`），
   之后只要 `settling()` 还为真就继续按 30 fps 画，真落地板才降到 4 fps。
7. **`debug_logging` 默认 0**（`common/dbglog.h`）；引擎也读同一字段；
   `/usr/bin/log stream` 子进程只在开调试时启动。

## 生命周期（开机 / 重启 / 睡眠唤醒 / 托盘隐藏）

本批发现并修掉了 5 个使“生命周期”不成立的问题：

| # | 问题（实测） | 修法 |
|---|---|---|
| L1 | 所有控制面逻辑（设备失联降级/自动恢复、status 同步、配置落盘、退出请求）都挂在 `drawFrame`；**托盘隐藏窗口 ⇒ `MTKView.paused` ⇒ 这些全部停摆** | 新增 1 Hz 主队列心跳 `guiHousekeepTick()`（与渲染完全解耦）+ `dispatch_source` 定时器；渲染帧只剩 UI |
| L2 | SIGTERM/SIGINT **被掩码屏蔽**（lldb 读 `sigprocmask` 得 `0xFBF7FFE7`，bit1/bit14 置位）⇒ handler 永不投递 ⇒ 退出/重启/关机时 App 不退、引擎留孤儿 | 启动 + 每秒幂等 `SIG_UNBLOCK`（TERM/INT/USR1/USR2）；handler 只做 async-signal-safe 的 `write()` self-pipe，退出动作移到主队列 |
| L3 | `stopEngineManaged()` 在**主队列**上无界 `waitUntilExit`，而该 task 的 terminationHandler 又要回主队列 ⇒ 自锁 | 改为「泵 2 s 主运行循环 + `SIGKILL` 兜底」，绝不把引擎留成孤儿 |
| L4 | 引擎只在启动时找一次设备：coreaudiod 重启/驱动重载/唤醒后 **虚拟设备 id 变、标称率回 48k** ⇒ 输入 IOProc 挂死尸、变调；输出设备"同名新 id"也看不见（失联检查只比名字） | 引擎新增 `verifyBindings()`（2 s 拍）：① 虚拟设备按名字重绑输入 IOProc + **重新对齐 192k**；② 输出同名新 id ⇒ 原地重绑，名字消失 ⇒ 降级。并把 `lastRebindAt` 真正赋值（原先只声明未用，抑制窗从未生效） |
| L5 | 无任何睡眠/唤醒监听；`pkill -f` 用裸子串（会误杀命令行里含该路径的其它进程） | 注册 `NSWorkspaceWillSleep/DidWake/ScreensDidWake` ⇒ 刷设备缓存 + 强制重读 status + 1 s/3 s 后复查 + 鼠标状态复位；`pkill` 改**锚定** `^/.*/engine/build/peq_engine$` |

**开机自启现状**：`~/Library/LaunchAgents/dev.vfdpeq.gui.plist` **不存在** ⇒ 重启后什么都没在跑。
机制已验证（写 plist → `launchctl load` 接住 → 单实例 flock 让第二实例立刻退出），
试验性安装已撤销。启用方式：托盘右键 → “Launch at Login”（需一次密码）；
⚠️ 建议从**打包后的 .app** 启用（dev 模式下 plist 会指向 `gui/build/peq_gui`，清构建目录就失效）。

生命周期回归钩子（不用真睡/真拔硬件）：

```bash
kill -USR2 <gui_pid>   # 模拟托盘单击隐藏/显示（走的就是 guiToggleWindow()）
kill -USR1 <gui_pid>   # 模拟睡眠唤醒 -> guiOnWake()
kill -TERM <gui_pid>   # 应干净退出（引擎一起走）
```

实测记录（隐藏态下用聚合设备制造“真实掉线 + 同名重连（新 id）”，无需拔硬件）：

```
[gui] tray: window hidden (MTKView paused, 0 draws)          ← 托盘隐藏
[gui] output lost -> fell back to 'Meizu ...'; pending restore 'VfdPEQ Test Agg'
[gui] restore output device: 'Meizu ...' -> 'VfdPEQ Test Agg'
[gui] restore done: 'VfdPEQ Test Agg'                        ← 隐藏态里完成恢复
[ENG] rebind DONE: 'VfdPEQ Test Agg' @ 44100 Hz
```
隐藏态 GUI CPU = **0.0%**（10 s 增量口径，含 1 Hz 心跳）；`kill -TERM` ⇒ marker `TERM`
+ 引擎 `[peq] bye` + 两个进程全退。

## 炒豆/啦嗒声（间歇轻微）——根因与修法

症状：播放时偶尔出现轻微"炒豆/啦嗒"，像位错误。

**取证（把仪器先补上）**：原来的 `underrun` 计数器对这个毛病是**瞎的**——
`convInputCb` 在 rb 不够时会**静默补零**并返回满帧数，所以 `packets` 永远等于 `nFrames`、
计数器恒为 0。新增两个实体后一眼就看出来了：

| 指标 | 修前（240 s 连续音） | 修后（300 s 连续音） |
|---|---|---|
| `starve`（被补零的帧数） | **84/120 个心跳窗口非零**（每次 3~11 帧） | **0/148**，`low=0` |
| `rb[lo..hi]`（抖动缓冲水位） | **0..512 帧 = 0~2.7 ms（缓冲垫为零）** | **4241..4980（约 21~25 ms）** |
| `drop` / `underrun` | 0 / 0（所以之前一直误以为链路健康） | 0 / 0 |

两个独立原因：

1. **零缓冲垫**：虚拟设备每 2.7 ms 才给一块 512 帧，而 SRC 一次抽 4.35 块的量 ⇒
   rb 永远被抽干，**任何调度抖动都变成补零**。
   → 修法：**prefill**（先把 rb 攒到目标水位再开始供流，`kPrefillFrames = 4800`；
   实际到位 6656~7168 帧 ≈ 35 ms，因为水位按输入块跳变）。代价：起播多 ~35 ms 延迟（一次性）。
2. **两套晶振漂移**：实测 468 s 内缓冲垫从 4083 帧被吃干到 0（≈-45 ppm）⇒
   光加缓冲垫只能买 8 分钟。
   → 修法：**在 192k 输入侧做微比例分数延迟线性插值**（`|ε| ≤ 200 ppm`，音高变化 ≤0.02% 听不出；
   `ε=0` 时 `phase` 恒为 0 ⇒ `out = prev`，就是**纯直通（仅 1 样本延迟）**、零失真），
   由 rb 水位 EMA（在**音频线程**里算，α=1/1024）做慢环 P 控制。
   稳态实测 `ε ≈ -7 ~ -22 ppm`，正好抵消观测到的漂移。

⚠️ 踩过的坑（都写进注释了）：
* 符号：重采样环的平均产出率是 **1/(1+ε)**（宿主机仿真已验：ε=+200 ppm ⇒ 实际 −199 ppm），
  所以"篮子浅了要补帧"必须用 **ε<0**；一开始写反了，结果控制器拉到满值仍在饿死。
* 水位平滑不能放在主循环：200 ms 采样与 11.4 ms 的输出回调**混叠**，读数系统性偏高，
  控制器会误判"还在死区内"而不纠偏（实测：`eps` 一直 0、缓冲垫一路掉）。

验证（真机，连续音 300 s + 5 轮换曲空档）：“`starve = 0` 全窗口、`low = 0`、缓冲垫稳定在目标附近；
换曲空档里每次出门控都会自动重新 prefill（`primeWait` +2/轮）。

## 设备菜单：显示"当前正在运行"的设备

旧行为：菜单勾选依据是 `conf` 的 `output_name`（"意图"），而引擎真实绑定要等 2 s 一轮的
`engine.status` 同步。差异窗口里（切换进行中 / 刚失联降级）菜单会**勾在一个没在响的设备上**。

现在：新增 `runningOutputName()`（取 `engine.status` 的 `output_name`，引擎未运行时回落
`conf`），两处菜单都改用它：

* 窗口内 `DEVICE>` 弹出菜单（ImGui）：顶部 `Running: <设备>` 灰字 + 当前设备名前 `✓`
  （`MenuItem(label, nullptr, selected)` → ImGui 的 `RenderCheckMark`），
  底部在有 pending 时多一行不可点的 `will restore: <设备>`；
* 托盘右键 → `Device ▸`：顶部 `Running: <设备>`（disabled 项，以保证不被当成可点项）+ `√` 同上。

另：**同名设备只列一条**（实测机器上有两台 `Meizu HiFi DAC Headphone Amplifier`，id 不同）：
选择本来就是按名字完成的，列两条只会让勾选与点选都变成歧义。

实测（改 conf 触发引擎热切换的瞬间，心跳打出的口径）：

```
[gui] running output = 'BlackHole 2ch' (conf='Meizu HiFi DAC Headphone Amplifier', pending='Meizu ...')
```
即：**running ≠ conf**——旧版此时会把 Meizu 打勾（没在响的那台）。

## 掉线设备自动恢复（`restore_name`）

旧行为：输出设备拔掉 → 引擎自己降级到另一台可用输出 → GUI 把 conf 的 `output_name`
改成那台临时设备 ⇒ **掉线前那台的名字从此丢了**，插回来也不会自动切回。

现在 conf 多一个字段 `restore_name <device>`（「掉线前设备」），由 GUI（conf 的唯一写者）维护：

| 事件 | 动作 |
|---|---|
| 引擎的 output 与 conf 不符（只可能是失联降级） | `restore_name = <掉线前的 output_name>`；`output_name` 跟随引擎 |
| 待恢复设备重新出现在设备列表（每 2 s 查一次缓存） | `output_name = restore_name` ⇒ 引擎走已有的「conf 变化 ⇒ hot rebind」链路切回去；落地后清空 `restore_name` |
| 用户手动选设备（`deviceSelect`） | `restore_name` **改写成用户选的那台** ⇒ 与当前相同 ⇒ 惰性记录，旧设备重连也不会抢（避免误生效） |
| 用户选 Off | `restore_name` 一并清空 |
| 设备在列表里但引擎绑不上（5 s 判失败） | 放弃本次，`restore_name` 变惰性值，不再反复切/反复写盘 |

恢复尝试只做一次并在引擎侧判成败（`g_restoreTriedName` + 5 s 宽限），不会与
`refreshEngineStatus` 的「status→conf 同步」互相打架。

真机验证（`restore_name=Meizu DAC` / 当前 BlackHole）：
`[gui] restore output device: 'BlackHole 2ch' -> 'Meizu HiFi DAC Headphone Amplifier'`
⇒ 引擎 `rebind DONE: 'Meizu ...' @ 44100 Hz` ⇒ conf 里 `restore_name` 被清空 ✓
惰性态（`restore_name == output_name`）：12 s 无任何切换动作 ✓
降级记录（conf 指向不存在的设备 `DX1 II`）：`[gui] output lost -> fell back to 'Meizu ...';
pending restore 'DX1 II'` ✓

+ 真机实测（M4 MacBook Air，CPU 增量口径，`tools/measure_cpu.sh`，屏上一次 = 一层系统音乐播放）

| 场景 | 改前（0.2.1 旧构建） | 改后 |
|---|---|---|
| 播放中 + 窗口前台 | **54.8%** | **14.7~15.3%**（30 fps） |
| 静音 + 窗口前台 | **54.3%**（旧版从不停下来） | **1.9~2.0%**（3 s 迟滞后降 4 fps；回落期间仍走 30 fps） |
| 播放中 + 窗口被完全遮挡 | **54.2%**（旧版照画） | **0.6%**（`MTKView.paused`） |
| engine（静音时） | 1.3%（SRC/EQ 空跑零样本） | **0.5%**（`gated` 每个回调 +175/2s、peak 全 0） |
| coreaudiod（192k 链路） | 10~14% | 13%（**未改架构，持平**） |

验收依据：门的诊断行（debug 打开时）——
`gate: vis=1 full=1 need=1 input=0 until=+1.57 silent=0 fps=30 occ=1`（播放档）
`gate: vis=1 full=0 need=0 input=0 until=-4.03 silent=1 fps=4 occ=1`（静音档）

3 s 迟滞的真机轨迹（把默认输出切走 ⇒ VfdPEQ 收不到流）：
引擎 `gated=` 在静默后 **~3.2 s** 才从 2759 开始涨（`+60`），GUI 在静默后
**~3 s** 从 `full=1` 落到 `full=0`，且中间 `until` 被 `settling()` 继续续命到 ~4.9 s
（VU 弹道比峰值帽慢，所以真落地板比 3 s 更晚）。

⚠️ 测试中顺带发现一个**与本批改动无关**的旧 bug：给 GUI 发 SIGTERM 时
引擎会被杀、但 GUI 自己不退出（`~/.sighandler_marker` 记了 39 次 HIT）。
怀疑是 `stopEngineManaged()` 在主队列里等 NSTask 退出，而该 task 的
terminationHandler 又要回主队列 ⇒ 自锁。日常从托盘 Quit 不受影响。

验收（宿主机，无需设备）：

```bash
clang++ -std=c++20 -O2 -I. tools/test_vfd_spectrum.cpp -o /tmp/t_spectrum && /tmp/t_spectrum
# 29 项判据：抽取器倍率/长度/通带/混叠抑制/分块相位/直通、idle 归零与再起振、
#           成本对照表、环缓冲 discard 的水位语义
```

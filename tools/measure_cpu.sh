#!/bin/sh
# tools/measure_cpu.sh —— 采样 VfdPEQ 相关进程的 CPU（% 单核），用于改动前后对照
#
# 用法：tools/measure_cpu.sh [窗口秒数，默认 5]
#
# 原理：ps 的 %cpu 是"生命期平均"，不能直接用；这里取**累计 CPU 时间**两次，
#       差分再除以窗口时长 ⇒ 得到的才是窗口内的真实占用（1.0 = 一个核）。
#
# 判据（改后应有的样子）：
#   * 静音（没有应用在播）
#        peq_gui     ≈ 0%     （4 fps 探针档：绝大多数拍连命令缓冲都不提交）
#        peq_engine  ≈ 0%     （静音门控生效：日志里 gated= 在涨、peak 全 0）
#   * 播放音乐、窗口在前台
#        peq_gui     ≈ 2~5%   （30 fps 绘制档：频谱 ~1.8% + 出图一半）
#        peq_engine  ≈ 1~3%
#   * 播放音乐、窗口隐藏
#        peq_gui     ≈ 0%     （display link 已暂停：一帧都不画）
#   * coreaudiod / Core Audio Driver (VfdPEQ.driver)：192k 链路的固有成本，与本次改动无关
#
# 更硬的口径（可选，需要 sudo）：sudo powermetrics -i 1000 --samplers tasks -o /tmp/pm.txt，
# 然后看 tasks 段里 peq_gui / peq_engine 的 "CPU ms/s"。
set -u
N=${1:-5}

snapshot() {
    ps -A -o pid=,time=,comm= 2>/dev/null |
        grep -E 'peq_gui|peq_engine|VfdPEQengine|coreaudiod|VfdPEQ\.driver' 2>/dev/null
}

T0=$(snapshot)
if [ -z "$T0" ]; then
    echo "没有在跑的 VfdPEQ 进程（先在托盘里把 Core 打开，再回来测）。" >&2
    exit 1
fi
sleep "$N"
T1=$(snapshot)

printf '%s\n__SPLIT__\n%s\n' "$T0" "$T1" | awk -v win="$N" '
function secs(t,    a, n, i, s) {
    n = split(t, a, ":"); s = 0
    for (i = 1; i <= n; i++) s = s * 60 + a[i]
    return s
}
$0 == "__SPLIT__" { phase = 1; next }
NF < 2            { next }
{
    pid = $1; tm = $2; comm = $3
    for (i = 4; i <= NF; i++) comm = comm " " $i
    if (phase == 0) { t0[pid] = secs(tm); c[pid] = comm }
    else            { t1[pid] = secs(tm); if (!(pid in c)) c[pid] = comm }
}
END {
    printf "窗口 %ss（增量口径）\n\n", win
    printf "%-8s %-44s %9s\n", "PID", "PROCESS", "CPU%"
    for (pid in t1) {
        if (!(pid in t0)) continue
        d = (t1[pid] - t0[pid]) / win * 100
        printf "%-8s %-44s %9.1f\n", pid, c[pid], d
    }
}'
echo
echo "三种状态分别测：静音 / 播放中（窗口前台） / 播放中（托盘隐藏窗口）。"

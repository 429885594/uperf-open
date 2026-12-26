# Uperf Open（SD870 省电流畅版）

一个**从零编写、完全开源（GPL-3.0）**的 Android 用户态性能控制器，用来替代 [yc9559/uperf](https://github.com/yc9559/uperf) 闭源的核心二进制。
目前**只适配一台设备**：Motorola edge s pro（骁龙 870，`ro.board.platform=kona`，Android 12，Magisk root，内核 4.19）。

设计目标：**省电的同时兼顾流畅**——平时保守，手指一碰立刻给满响应，滑动/启动时短促爆发，渲染一停马上收手。

- 原生 C++17 守护进程，静态链接 arm64，单文件 `uperf-open`（约 1.4 MB），无任何运行时依赖
- 事件驱动：epoll + inotify + evdev；只有在交互时才 20–50 Hz 采样，静止时 10–12 Hz，熄屏时不采样
- **不用 eBPF / uprobe，不注入 SurfaceFlinger，不关厂商温控，不改系统文件**
- 启动前快照所有要改的 sysfs 值，停止 / 崩溃 / 卸载时还原

---

## 1. 功能一览

| 功能 | 状态 | 说明 |
|---|---|---|
| evdev 触摸识别 | ✅ | 自动找带 `ABS_MT_POSITION_X/Y` 的触摸屏；区分点击 / 长按 / 滑动；按内核事件时间戳算抬手末速度，用 AOSP OverScroller 公式估算惯性滚动时长 |
| 前台应用切换 | ✅ | inotify 监听 `/dev/cpuset/top-app/cgroup.procs` 和 `tasks`，40 ms 去抖；按 `oom_score_adj==0` 选出真正的前台 App，`/proc/pid/cmdline` 得包名；400 ms 后复查一次 |
| 亮/熄屏 | ✅ | 轮询背光亮度节点（500 ms，熄屏时系统挂起不会被唤醒），熄屏 1.5 s 去抖；熄屏期间有触摸/前台变动立即复查 |
| 能效感知调频 | ✅ | 在 schedutil 之上写每簇 `scaling_min_freq` / `scaling_max_freq`，只用真实 OPP；uperf 功耗模型（sweet/plain/free/typical 频点）；负载低时留大余量、负载高时留小余量；功耗预算 + 爆发能量桶 |
| 状态机 | ✅ | `screenoff / idle / touch / tap / swipe / fling / launch / heavy` |
| 启动加速 | ✅ | 切 App 进 `launch`，负载回落到 `idleLoad` 以下 150 ms 即提前结束（最长 1.5 s）；交互中的重负载 `heavy` 有 3 s burst slack 防止游戏常驻高频 |
| 渲染结束提前退出 | ✅ | 交互期间读 SurfaceFlinger 主线程 `schedstat`（无则退回 `stat`），渲染停 200 ms 即结束 tap/fling 加速；点击后 700 ms 内渲染重新开始会恢复一次加速（对应 uperf 的“滞后 UI 响应”） |
| 线程放置 | ✅ | `sched_setaffinity` + `setpriority`(nice)；规则表沿用 uperf 正则格式。触摸时前台主线程/RenderThread → 大核(4-6)，游戏主线程 → 超大核(7)，OkHttp/Push/Bugly/MSF/mars/Beacon/Jit/HeapTaskDaemon… → 小核 + nice 10 |
| uclamp | ⚠️ 自动探测 | 启动时用 `sched_setattr` 探测，可用才对 UI 线程设 `uclamp.min`；kona 4.19 很可能没有（日志会写明），此时只用 affinity/nice |
| cpuset | ✅ | 亮屏 top-app 0-7 / foreground 0-2,4-7 / background 0-2 / system-background 0-2 / restricted 0-3；熄屏 0-6 / 0-3 / 0-1 / 0-1 / 0-1 |
| 四种模式 + 分应用 | ✅ | powersave / balance(默认) / performance / fast；`auto` 时按 `perapp_powermode.txt`（格式与 uperf 相同，`-` 熄屏规则 → powersave，`*` 默认 → balance） |
| Scene 接口 | ✅ | `/data/powercfg.sh <mode>` + `/data/powercfg.json`，与 uperf 相同 |
| 配置热重载 | ✅ | 改完 JSON 保存即生效；JSON 写坏了会保留旧配置并在日志报错；开机时用户配置坏了退回模块自带配置 |
| 快照还原 | ✅ | `/data/adb/uperf_open/snapshot.txt`（按 boot_id 区分，守护进程重启不会把自己改过的值当原值） |
| 测试前缀 | ✅ | `--sysfs-root / --proc-root / --dev-root / --input-device / --no-sched` |
| SurfaceFlinger 注入 (sfanalysis) | ❌ 不做 | 需要注入系统进程 + 绕 SELinux，风险大；用 SF 线程 CPU 时间轮询代替 |
| eBPF 帧/负载采集、FAS 逐帧调频 | ❌ 不做 | 4.19 内核不可靠；游戏用 perapp 指定 `fast`（3 W 稳定功耗预算）即可 |
| RT 优先级（uperf 的 rtusr/rtsys） | ❌ 有意不做 | 给 App 线程上 SCHED_FIFO 容易饿死其他任务、反而费电；配置里的 1–99 优先级会被忽略 |
| 停 perfhal / 关温控 / 关 core_ctl | ❌ 有意不做 | 保留厂商机制，只关掉内核 `cpu_boost` 的触摸升频（会快照还原） |
| GPU / DDR 调频 | ❌ 未做 | 第一版只管 CPU |

---

## 2. 设计

```
                 ┌────────── epoll 主循环（单线程，自身绑小核 0-3，timer slack 1ms）──────────┐
 /dev/input/event* ──► TouchInput ──► Down / Move(swipe) / Up(tap | fling v→时长)          │
 cpuset top-app   ──► inotify ─► 去抖 ─► 前台 App(oom_adj=0) ─► launch 提示 + 线程重扫描    │
 背光亮度节点     ──► 轮询 ─► screen on/off ─► cpuset 切换 + 熄屏模式                       │
 用户目录(inotify)──► cur_powermode / perapp / JSON 热重载                                 │
 /proc/stat       ──► LoadSampler（只在需要时按 state 的 sampleMs 采样）                    │
 SF 主线程 schedstat ─► 渲染活跃/空闲（仅交互期间）                                         │
                                │                                                            │
                         状态机 resolve() ──► StateParams(mode, state)                       │
                                │                                                            │
             FreqController（每簇 min/max） + ThreadPlacer（scene: idle/touch/boost）        │
                                │                                                            │
                         Sysfs（去重写入 + 快照/还原）                                       │
                 └────────────────────────────────────────────────────────────────────────────┘
```

### 2.1 状态机（优先级从高到低）

| 状态 | 进入条件 | 退出 |
|---|---|---|
| `screenoff` | 背光为 0 持续 1.5 s | 背光 > 0 → 进入 `launch`（解锁动画爆发） |
| `launch` | 前台包名变化（两次间隔 ≥500 ms）/ 亮屏 | 已持续 ≥300 ms 且系统负载 < `idleLoad` 150 ms，或满 1.5 s |
| `heavy` | 在 tap/swipe/fling/按住时系统负载 > `heavyLoad` 且不在 burst slack 内 | 负载 < `idleLoad` 两个采样，或满 1.5 s；之后 3 s 内不再进入 |
| `swipe` | 手指移动超过屏幕 3% | 抬手 → `fling` |
| `tap` | 按下后 800 ms 内未移动；或点击抬手后 | 抬手后 ≥300 ms 且渲染空闲 200 ms，最长 1.5 s |
| `fling` | 滑动抬手 | ≥300 ms 后渲染空闲 200 ms，或到估算时长（≤3 s） |
| `touch` | 长按，或任何加速结束后 1 s 余温 | 余温结束 |
| `idle` | 其余 | |

`tap` 的**频率地板只在按下后 150 ms 和抬手后 150 ms 生效**（“满强度点击响应”），其余时间用 `touch` 的地板，避免每次点击都锁高频 1.5 s。

### 2.2 频率算法（每簇，每次采样）

1. `u = 簇内各核最大利用率`，`cur = scaling_cur_freq`
2. 余量 `m = margin + lowLoadMargin × (1 − u)` → 负载低时余量大（波动比例大、低频段能效差别小），负载高时余量小（高频段每档功耗差别大）——这是 uperf README 的“调整后性能需求-性能容量模型”
3. `target = u × cur × (1 + m)`；若 `u ≥ 0.95`（饱和）则至少 `cur × (1 + 2m)`，快速爬升
4. 取 `≥ target` 的最低真实 OPP；若只略高于 sweet 频点（≤ +8%）且未饱和，**吸附回 sweet 频点**
5. 降频要等 `downDelayMs`（uperf 的 latencyTime）防抖动
6. 夹在 `[max(floor, capMin), ceil]` 内；`limitEfficiency=true` 时上限压在 sweet，除非该簇饱和持续 `sustainMs`
7. **功耗预算**：估算 `P = Σ 簇利用率和 × P_core(f)`，`P_core(f) = typicalPower × (f/typicalFreq)^2.6`。能量桶有电时允许 `fastLimitPower`，否则 `slowLimitPower`；超预算时优先把“每单位性能最费电”的簇（通常是超大核）降一档，直到满足
8. 写 `scaling_min_freq` = floor，`scaling_max_freq` = cap（按升/降顺序写，避免 min > max 写失败），相同值不重复写

schedutil 仍在 `[floor, cap]` 区间内自由选频，所以这是“给 schedutil 划区间”，不是替代它。

### 2.3 渲染结束检测（无注入）

交互状态下每次采样读 `/proc/<sf_pid>/task/<sf_pid>/schedstat` 的运行纳秒数，两次差值 ≥ `renderActiveUs`(300 µs) 视为在渲染。SurfaceFlinger 只在有新帧时才工作，所以“连续 200 ms 不工作”= 界面静止了。

### 2.4 线程放置

规则表与 uperf 相同：`进程正则 → [线程正则 → 亲和性类(ac) + 优先级类(pc)]`，`/MAIN_THREAD/` 代表 tid==pid，`/HOME_PACKAGE/` 由 service.sh 查询桌面包名替换。`pinned` 规则（桌面、SurfaceFlinger、system_server、SystemUI、MediaProvider、kswapd）开机/亮屏/每 5 分钟应用；其余规则只作用于 top-app 里的进程，在切换 App、切换后 0.6 s / 2.5 s、以及距上次扫描 >5 s 的按下时重扫。scene 改变（idle/touch/boost）时只对掩码变化的线程重新 `sched_setaffinity`。Android 把线程移到别的 cpuset 时内核会重置亲和性，所以不会“粘”在错误的核上；停止时所有动过的线程恢复全核亲和性和原 nice 值。

### 2.5 模式与分应用

`cur_powermode.txt`：`auto` 或 `powersave|balance|performance|fast`（`pedestal`→performance）。
`auto` 时：亮屏按前台包名查 `perapp_powermode.txt`，查不到用 `*`；熄屏用 `-`（默认 powersave）。

各模式在 `balance`（默认）下的关键取值（MHz，小核/大核/超大核）：

| 状态 | floor | ceil | 采样 | 预算 |
|---|---|---|---|---|
| idle | 300/710/844 | sweet 1420/1766/2169（持续饱和 1 s 才放开到 1804/2419/2841） | 80 ms | 1.6 W，桶 10 J 内可到 2.2 W |
| touch | — | capMin plain | 40 ms | 同上 |
| tap | 1420/1766/1401（按下/抬手各 150 ms） | 最高 | 20 ms | 2.5/4.0 W |
| swipe/fling | 1171/1056/844 | 1804/2419/2841 | 20 ms | 2.0/3.0 W |
| launch | 1420/1766/2169 | 最高 | 20 ms | 2.5/4.5 W |
| heavy（继承 launch） | 1420/2054/2169 | 最高 | 20 ms | 2.5/4.5 W |
| screenoff | 最低 | 1171/1056/844（静态，不采样） | — | — |

（安装时 `uperf-open --check` 会打印你手机上真实 OPP 对应的整张表。）

---

## 3. 安装与使用

1. **先在 Magisk 里禁用或移除原版 uperf 模块并重启**（本模块检测到原版 uperf 启用时会拒绝安装，开机时也不会启动）。
2. 刷入 `uperf-open-sd870-magisk.zip`，重启。
3. 解锁后约 5 秒启动。检查 `/sdcard/Android/yc/uperf-open/log.txt`：应有 `topology`、`input: touchscreen ...`、`render: surfaceflinger pid ...`、`uperf-open 0.1.0 started` 等行。

切换模式：
```sh
sh /data/powercfg.sh balance        # 或 powersave / performance / fast / auto
# 或直接
echo powersave > /sdcard/Android/yc/uperf-open/cur_powermode.txt
```
Scene 工具箱会自动识别 `/data/powercfg.json`，也可以在 Scene 里按应用绑定模式。

管理脚本：
```sh
sh /data/adb/modules/uperf_open/script/ctl.sh status|stop|start|restart|restore|check
```
`stop` 会让守护进程还原所有原始值；Magisk 里的“操作”按钮显示状态。

文件位置：

| 路径 | 内容 |
|---|---|
| `/sdcard/Android/yc/uperf-open/uperf-open.json` | 配置（保存即热重载） |
| `/sdcard/Android/yc/uperf-open/cur_powermode.txt` | 当前模式 |
| `/sdcard/Android/yc/uperf-open/perapp_powermode.txt` | 分应用模式 |
| `/sdcard/Android/yc/uperf-open/log.txt`（`.last` 为上次开机） | 日志，>512 KB 自动轮转 |
| `/sdcard/Android/yc/uperf-open/initsvc.log` | 启动/看门狗日志 |
| `/data/adb/uperf_open/snapshot.txt` | 原始 sysfs 快照 |

---

## 4. 调参指南

把 `modules.log.level` 改为 `"debug"` 保存，日志里会出现每次采样的 `ctl load=… c0[u=… floor-cap]` 和状态切换，调完记得改回 `info`（debug 日志本身有开销）。

| 想要 | 改哪里 |
|---|---|
| 更省电 | `presets.balance.idle.ceil` 改 `"sweet"`；`"*".slowLimitPower` 1.6 → 1.3；`touchLingerMs` 1000 → 600 |
| 点击更跟手 | `tap.floor` 改 `["sweet","typical","sweet"]` 或 `timing.tapBoostMs` 150 → 250 |
| 列表滑动更稳 | `swipe.floor` 改 `["sweet","sweet","plain"]`；`swipe.margin` 0.5 → 0.6 |
| App 启动更快 | `launch.floor` 改 `["sweet","typical","typical"]`；`timing.launchMaxMs` 1500 → 2000 |
| 滑动后加速收得太早/太晚 | `render.renderIdleMs`（默认 200）；`render.renderActiveUs`（默认 300，越小越敏感） |
| 游戏 | `perapp_powermode.txt` 加 `包名 fast`（3 W 稳定预算）或 `performance` |
| 熄屏更省 | `cpusetOff`、`screenoff.ceil` |
| 识别不到熄屏 | `screen.backlight` 填你手机真实的亮度节点 |

参数含义：`sampleMs` 采样周期（0=静态上下限不采样）、`margin` 高负载余量、`lowLoadMargin` 低负载额外余量、`downDelayMs` 降频保持时间、`floor` 频率地板、`capMin` 上限的最低值、`ceil` 上限、`limitEfficiency`/`sustainMs` 能效上限、`slowLimitPower`/`fastLimitPower`/`fastLimitCapacity`/`recoverScale` 功耗预算与爆发能量桶、`burst` 把地板按比例抬向 sweet、`scene` 线程放置场景。
频点可写 `min / free / plain / sweet / typical / max`（取功耗模型里的值，再找最近的真实 OPP），也可直接写 GHz（如 `1.5`）或 kHz。

---

## 5. 构建与测试

```sh
./build.sh                    # 在 aarch64 主机上用 g++，或 x86 主机上用 aarch64-linux-gnu-g++，生成 build/uperf-open（静态）
python3 test/smoke_test.py    # 在假的 sysfs/proc/dev 树上跑守护进程（x86 主机: QEMU=qemu-aarch64 python3 test/smoke_test.py）
./package.sh                  # 生成 Magisk 包和源码包
```

冒烟测试会：构造 kona 的 3 个 policy 与真实 OPP 表、背光节点、cpuset、假的 SurfaceFlinger/桌面/App 进程与线程；通过 FIFO 注入 evdev 触摸（点击、滑动+惯性、按住+重负载）；模拟 `/proc/stat` 负载和 SF 渲染；切换前台 App、写模式文件、熄屏/亮屏、热改配置、写坏配置；最后检查日志中的状态转换、sysfs 写入、线程规则，以及退出后所有值是否还原。

---

## 6. 首次上机注意 / 已知风险

- **Qualcomm perfhal 仍在运行**：它在启动 App 时可能通过 `msm_performance` 把最低频率抬高，这会盖过我们的上限（结果是更流畅但多耗点电）。日志不会显示这一点；如果发现 launch 时频率一直顶满，再考虑处理 perfhal。
- **熄屏识别依赖背光节点**：默认试 `/sys/class/backlight/panel0-backlight/brightness`。若日志出现 `no backlight node found`，或开着“动态显示/Peek”时熄屏不生效，请把真实节点填到 `screen.backlight`。
- **触摸屏识别**：日志应出现 `input: touchscreen ... "<驱动名>"`；如果是 `no touchscreen found`，点击/滑动加速不会工作（其余功能照常）。
- **前台识别**基于 `oom_score_adj==0`；个别情况（分屏、小窗）会选错，影响的只是分应用模式和 launch 加速。
- **静态 glibc**：日志时间用 service.sh 传入的 `date +%z` 时区；未传时为 UTC。
- 我们关掉了内核 `cpu_boost` 的触摸升频（`input_boost_ms=0`、`sched_boost_on_input=0`），停止时还原。
- 还原 `scaling_max_freq` 时写回 `cpuinfo_max_freq`（防止把开机时温控临时压低的值当原值）。
- 首次建议：开机后用 `ctl.sh status` 看三簇 min/max 是否在变化；用一天对比耗电；有问题 `ctl.sh stop` 立即还原，或在 Magisk 里禁用模块重启。

---

## 7. 致谢与来源

| 想法 / 内容 | 来源 |
|---|---|
| 整体设计（触摸/点击/滑动提示、重负载+burst slack、渲染结束提前退出、UX 线程亲和、cpuset 切换识别、熄屏）、SD865/870 功耗模型、线程正则规则表、cpuset 值、预设结构和参数名、Scene `powercfg` 接口、`perapp_powermode.txt` 格式、kona 平台识别 | [yc9559/uperf](https://github.com/yc9559/uperf)（Apache-2.0） |
| 四模式接入 Scene、模式节点监听、帧/渲染感知的控制思路 | [shadow3aaa/fas-rs](https://github.com/shadow3aaa/fas-rs)（GPL-3.0） |
| 负载调速器形态（随负载变化的余量、升降不对称、降频限速）、事件循环、top-app 前台检测、熄屏 doze 上限、停止时释放并恢复原频率范围、热重载 | [imacte/yumi](https://github.com/imacte/yumi)（GPL-3.0） |
| 分模式 JSON + cpuset 段、切 App 启动加速、日志等级 | [MoWei-2077/MW_CpuTurboScheduler](https://github.com/MoWei-2077/MW_CpuTurboScheduler)（GPL-3.0） |
| 接管前快照/还原、保留厂商温控、看门狗“先还原再退避重启”、熄屏省电 | [QGhostQ555/G_CTS](https://github.com/QGhostQ555/G_CTS)（GPL-3.0） |
| 小型原生 C++ 守护进程、不改系统文件不注入 | [chenzyadb/CuprumTurbo-Scheduler](https://github.com/chenzyadb/CuprumTurbo-Scheduler)（BSD-3-Clause） |
| 交互/启动 hint 概念；OverScroller 惯性时长公式 | AOSP libperfmgr / OverScroller（Apache-2.0） |

没有复制任何一个项目的源代码；uperf 的配置数据经改写后放在 `config/uperf-open.json`，详见 `NOTICE`。

## 许可证

GPL-3.0-or-later，见 `LICENSE`。

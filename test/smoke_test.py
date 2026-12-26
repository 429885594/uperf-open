#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Smoke test: build a fake kona sysfs/proc/dev tree, run uperf-open against it,
# inject touch events through a FIFO, simulate CPU load and SurfaceFlinger
# rendering, switch apps / modes / screen, hot-reload the config, then check
# the log and that every touched node is restored on exit.
import json, os, re, shutil, struct, subprocess, sys, threading, time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
BIN = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, "build", "uperf-open")
QEMU = os.environ.get("QEMU", "")  # e.g. qemu-aarch64 on an x86 host
T = os.path.join(ROOT, "test", "fake")

OPP = {
    0: [300000, 403200, 518400, 614400, 691200, 787200, 883200, 979200, 1075200, 1171200, 1248000, 1344000, 1420800,
        1516800, 1612800, 1708800, 1804800],
    4: [710400, 825600, 940800, 1056000, 1171200, 1286400, 1382400, 1478400, 1574400, 1670400, 1766400, 1862400,
        1958400, 2054400, 2150400, 2246400, 2342400, 2419200],
    7: [844800, 960000, 1075200, 1190400, 1305600, 1401600, 1516800, 1632000, 1747200, 1862400, 1977600, 2073600,
        2169600, 2265600, 2361600, 2457600, 2553600, 2649600, 2745600, 2841600, 3187200],
}
REL = {0: "0 1 2 3", 4: "4 5 6", 7: "7"}
CPUSET_ORIG = {"top-app": "0-7", "foreground": "0-7", "background": "0-3", "system-background": "0-3", "restricted": "0-7"}


def w(path, val):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w") as f:
        f.write(val)


def watomic(path, val):
    tmp = path + ".tmp"
    with open(tmp, "w") as f:
        f.write(val)
    os.rename(tmp, path)


def r(path):
    with open(path) as f:
        return f.read().strip()


def build_tree():
    shutil.rmtree(T, ignore_errors=True)
    sysd = T + "/sys/devices/system/cpu/cpufreq"
    for p, opps in OPP.items():
        d = f"{sysd}/policy{p}"
        w(d + "/related_cpus", REL[p] + "\n")
        w(d + "/scaling_available_frequencies", " ".join(map(str, opps)) + " \n")
        w(d + "/cpuinfo_min_freq", str(opps[0]))
        w(d + "/cpuinfo_max_freq", str(opps[-1]))
        w(d + "/scaling_min_freq", str(opps[0]))
        w(d + "/scaling_max_freq", str(opps[-1]))
        w(d + "/scaling_cur_freq", str(opps[0]))
        w(d + "/scaling_governor", "schedutil")
    w(T + "/sys/class/backlight/panel0-backlight/brightness", "512\n")
    w(T + "/sys/module/cpu_boost/parameters/input_boost_ms", "40\n")
    w(T + "/sys/module/cpu_boost/parameters/sched_boost_on_input", "1\n")
    w(T + "/proc/sys/kernel/random/boot_id", "fake-boot-1\n")
    procs = {
        700: ("/system/bin/surfaceflinger", "surfaceflinger", {700: "surfaceflinger", 701: "RenderEngine", 702: "Binder:700_1", 703: "app"}),
        900: ("system_server", "system_server", {900: "system_server", 901: "CachedAppOptimi", 902: "android.anim"}),
        1100: ("com.android.systemui", "ndroid.systemui", {1100: "ndroid.systemui", 1101: "HeapTaskDaemon", 1102: "RenderThread"}),
        1200: ("com.motorola.launcher3", "ola.launcher3", {1200: "ola.launcher3", 1201: "RenderThread", 1202: "hwui-worker"}),
        2000: ("com.example.news", "example.news", {2000: "example.news", 2001: "RenderThread", 2002: "OkHttp Dispatch",
                                                     2003: "Jit thread pool", 2004: "pool-3-thread-1", 2005: "Bugly-thread"}),
        2100: ("com.example.news:push", "ple.news:push", {2100: "ple.news:push", 2101: "HeapTaskDaemon"}),
        3000: ("com.miHoYo.Yuanshen", "iHoYo.Yuanshen", {3000: "iHoYo.Yuanshen", 3001: "UnityMain", 3002: "UnityGfxDeviceW",
                                                          3003: "Worker Thread", 3004: "MSF-Report"}),
        50: ("", "kswapd0", {50: "kswapd0"}),
    }
    adj = {700: -1000, 900: -900, 1100: -800, 1200: 0, 2000: 700, 2100: 700, 3000: 900, 50: 0}
    for pid, (cmd, comm, threads) in procs.items():
        d = f"{T}/proc/{pid}"
        w(d + "/cmdline", cmd + ("\0" if cmd else ""))
        w(d + "/comm", comm + "\n")
        w(d + "/oom_score_adj", f"{adj[pid]}\n")
        for tid, tc in threads.items():
            w(f"{d}/task/{tid}/comm", tc + "\n")
            w(f"{d}/task/{tid}/schedstat", "1000000 0 1\n")
    for g, v in CPUSET_ORIG.items():
        w(f"{T}/dev/cpuset/{g}/cpus", v + "\n")
        w(f"{T}/dev/cpuset/{g}/cgroup.procs", "")
        w(f"{T}/dev/cpuset/{g}/tasks", "")
    w(f"{T}/dev/cpuset/top-app/cgroup.procs", "1100\n1200\n")
    os.makedirs(T + "/dev/input", exist_ok=True)
    os.mkfifo(T + "/touch.fifo")
    ud = T + "/user"
    os.makedirs(ud)
    cfg = json.load(open(os.path.join(ROOT, "config", "uperf-open.json")))
    cfg["modules"]["switcher"]["userDir"] = ud
    cfg["modules"]["switcher"]["switchInode"] = ud + "/cur_powermode.txt"
    cfg["modules"]["switcher"]["perapp"] = ud + "/perapp_powermode.txt"
    cfg["modules"]["log"]["level"] = "debug"
    json.dump(cfg, open(ud + "/uperf-open.json", "w"), indent=2, ensure_ascii=False)
    w(ud + "/cur_powermode.txt", "auto\n")
    w(ud + "/perapp_powermode.txt", "# test\ncom.miHoYo.Yuanshen fast\n- powersave\n* balance\n")
    write_stat()


# ---------------- simulated load & render ----------------
stat = {c: [1000, 0, 1000, 100000, 0, 0, 0, 0] for c in range(8)}
load = {"little": 0.05, "big": 0.02, "prime": 0.0}
rendering = {"until": 0.0}
sf_ns = [1000000]
stop = threading.Event()


def write_stat():
    lines = ["cpu  0 0 0 0 0 0 0 0 0 0"]
    for c in range(8):
        lines.append("cpu%d %s 0 0" % (c, " ".join(map(str, stat[c]))))
    watomic(T + "/proc/stat", "\n".join(lines) + "\nintr 0\nctxt 0\n")


def sim():
    while not stop.is_set():
        for c in range(8):
            l = load["little"] if c < 4 else (load["big"] if c < 7 else load["prime"])
            busy = int(100 * l)
            stat[c][0] += busy
            stat[c][3] += 100 - busy
        write_stat()
        # cur freq follows load inside [min,max] like schedutil would
        for p, key in ((0, "little"), (4, "big"), (7, "prime")):
            d = f"{T}/sys/devices/system/cpu/cpufreq/policy{p}"
            try:
                mn, mx = int(r(d + "/scaling_min_freq")), int(r(d + "/scaling_max_freq"))
            except Exception:
                continue
            want = int(load[key] * OPP[p][-1] * 1.25)
            watomic(d + "/scaling_cur_freq", str(max(mn, min(mx, want))))
        if time.time() < rendering["until"]:
            sf_ns[0] += 2_000_000 // 2  # ~1ms per 10ms tick
        watomic(f"{T}/proc/700/task/700/schedstat", f"{sf_ns[0]} 0 1\n")
        time.sleep(0.01)


# ---------------- touch injection ----------------
EV_SYN, EV_KEY, EV_ABS = 0, 1, 3
SYN_REPORT, BTN_TOUCH = 0, 0x14A
ABS_MT_SLOT, ABS_MT_POSITION_X, ABS_MT_POSITION_Y, ABS_MT_TRACKING_ID = 0x2F, 0x35, 0x36, 0x39


class Touch:
    def __init__(self, path):
        self.fd = os.open(path, os.O_RDWR | os.O_NONBLOCK)
        self.tid = 1

    def ev(self, t, c, v):
        now = time.time()
        os.write(self.fd, struct.pack("<qqHHi", int(now), int((now % 1) * 1e6), t, c, v))

    def down(self, x, y):
        self.ev(EV_ABS, ABS_MT_SLOT, 0)
        self.ev(EV_ABS, ABS_MT_TRACKING_ID, self.tid)
        self.tid += 1
        self.ev(EV_ABS, ABS_MT_POSITION_X, x)
        self.ev(EV_ABS, ABS_MT_POSITION_Y, y)
        self.ev(EV_KEY, BTN_TOUCH, 1)
        self.ev(EV_SYN, SYN_REPORT, 0)

    def move(self, x, y):
        self.ev(EV_ABS, ABS_MT_POSITION_X, x)
        self.ev(EV_ABS, ABS_MT_POSITION_Y, y)
        self.ev(EV_SYN, SYN_REPORT, 0)

    def up(self):
        self.ev(EV_ABS, ABS_MT_TRACKING_ID, -1)
        self.ev(EV_KEY, BTN_TOUCH, 0)
        self.ev(EV_SYN, SYN_REPORT, 0)


def main():
    build_tree()
    th = threading.Thread(target=sim, daemon=True)
    th.start()
    touch = Touch(T + "/touch.fifo")
    ud = T + "/user"
    cmd = ([QEMU] if QEMU else []) + [BIN, "-c", ud + "/uperf-open.json", "-o", ud + "/log.txt",
                                      "--state-dir", T + "/state", "--sysfs-root", T, "--proc-root", T, "--dev-root", T,
                                      "--input-device", T + "/touch.fifo", "--no-sched", "--run-for", "19",
                                      "--home-package", "com.motorola.launcher3", "--utc-offset", "+0800"]
    print("RUN:", " ".join(cmd))
    p = subprocess.Popen(cmd)
    marks = []

    def mark(s):
        marks.append((time.time(), s))
        print(f"[test {time.time() - t0:5.2f}s] {s}")

    t0 = time.time()
    time.sleep(1.2)

    mark("tap (render 350ms afterwards)")
    touch.down(540, 1200); time.sleep(0.08); rendering["until"] = time.time() + 0.35; touch.up()
    time.sleep(1.6)

    mark("swipe + fling (render 600ms)")
    touch.down(540, 2000)
    for i in range(16):
        time.sleep(0.008)
        touch.move(540, 2000 - 60 * (i + 1))
    rendering["until"] = time.time() + 0.6
    touch.up()
    time.sleep(1.8)

    mark("heavy load while touching")
    touch.down(300, 800)
    load.update(little=0.9, big=0.95, prime=0.9)
    time.sleep(0.5)
    touch.up()
    load.update(little=0.05, big=0.02, prime=0.0)
    time.sleep(1.0)

    mark("app switch -> com.example.news (load 0.8 for 0.5s)")
    load.update(little=0.8, big=0.8, prime=0.6)
    w(f"{T}/proc/1200/oom_score_adj", "700\n")
    w(f"{T}/proc/2000/oom_score_adj", "0\n")
    with open(f"{T}/dev/cpuset/top-app/cgroup.procs", "w") as f:
        f.write("1100\n2000\n2100\n")
    time.sleep(0.5)
    load.update(little=0.05, big=0.02, prime=0.0)
    time.sleep(1.2)

    mark("app switch -> com.miHoYo.Yuanshen (perapp: fast)")
    w(f"{T}/proc/2000/oom_score_adj", "700\n")
    w(f"{T}/proc/3000/oom_score_adj", "0\n")
    with open(f"{T}/dev/cpuset/top-app/cgroup.procs", "w") as f:
        f.write("1100\n3000\n")
    time.sleep(1.0)

    mark("Scene writes powersave to cur_powermode.txt")
    w(ud + "/cur_powermode.txt", "powersave\n")
    time.sleep(1.0)
    mark("back to auto")
    w(ud + "/cur_powermode.txt", "auto\n")
    time.sleep(0.6)

    mark("screen off (brightness 0)")
    w(T + "/sys/class/backlight/panel0-backlight/brightness", "0\n")
    time.sleep(3.2)
    cpus_off = {g: r(f"{T}/dev/cpuset/{g}/cpus") for g in CPUSET_ORIG}
    caps_off = {p: r(f"{T}/sys/devices/system/cpu/cpufreq/policy{p}/scaling_max_freq") for p in OPP}
    mark(f"while off: cpusets={cpus_off} caps={caps_off}")

    mark("screen on")
    w(T + "/sys/class/backlight/panel0-backlight/brightness", "300\n")
    time.sleep(1.6)

    mark("hot reload: edit config (tap margin)")
    cfgp = ud + "/uperf-open.json"
    c = json.load(open(cfgp))
    c["presets"]["balance"]["tap"]["margin"] = 0.45
    c["meta"]["name"] += " (edited)"
    json.dump(c, open(cfgp, "w"), indent=2, ensure_ascii=False)
    time.sleep(0.8)
    mark("broken config must be rejected")
    with open(cfgp, "a") as f:
        f.write("{ broken")
    time.sleep(1.0)

    _, status, ru = os.wait4(p.pid, 0)
    rc = os.waitstatus_to_exitcode(status)
    cpu_ms = (ru.ru_utime + ru.ru_stime) * 1000
    stop.set()
    mark(f"daemon exited rc={rc}")

    # ---------------- checks ----------------
    log = open(ud + "/log.txt").read()
    restored = {p: (r(f"{T}/sys/devices/system/cpu/cpufreq/policy{p}/scaling_min_freq"),
                    r(f"{T}/sys/devices/system/cpu/cpufreq/policy{p}/scaling_max_freq")) for p in OPP}
    cs = {g: r(f"{T}/dev/cpuset/{g}/cpus") for g in CPUSET_ORIG}
    checks = [
        ("touchscreen forced device opened", "input: forced device" in log),
        ("surfaceflinger found", "render: surfaceflinger pid 700" in log),
        ("pinned rules applied", re.search(r"pinned rules matched [1-9]", log) is not None),
        ("state idle->tap on touch", "state: idle -> tap" in log),
        ("tap boost ended by render idle", re.search(r"tap boost end after \d+ms \(render idle\)", log) is not None),
        ("tap floor written (little 1420800 = sweet 1.4GHz)", "policy0/scaling_min_freq = 1420800" in log),
        ("swipe detected", "touch: swipe" in log and "-> swipe" in log),
        ("fling estimated + ended early by render idle", re.search(r"fling v=\d+px/s est=\d+ms", log) is not None and
         re.search(r"fling end after \d+ms \(render idle\)", log) is not None),
        ("heavy load hint", "hint: heavy load" in log),
        ("app switch detected (news)", "top-app -> com.example.news" in log),
        ("launch boost on switch + load-gated end", "-> launch" in log and "launch boost end after" in log),
        ("per-app mode fast for Yuanshen", "-> fast (app switch, app=com.miHoYo.Yuanshen)" in log),
        ("mode file powersave honoured", re.search(r"-> powersave \(mode file", log) is not None),
        ("screen off detected", "screen: off" in log and "-> screenoff" in log),
        ("screen-off cpusets applied", cpus_off["background"] == "0-1" and cpus_off["top-app"] == "0-6"),
        ("screen-off static caps (little 1171200)", caps_off[0] == "1171200"),
        ("screen-off perapp '-' -> powersave", re.search(r"-> powersave \(screen off", log) is not None),
        ("screen on wake burst", "screen: on" in log),
        ("config hot reload", "(hot reload)" in log),
        ("broken config rejected", "keeping previous config" in log),
        ("kernel input boost disabled during run", "input_boost_ms = 0" in log),
        ("freq restored to cpuinfo range", all(restored[p] == (str(OPP[p][0]), str(OPP[p][-1])) for p in OPP)),
        ("cpusets restored", cs == CPUSET_ORIG),
        ("input_boost_ms restored", r(T + "/sys/module/cpu_boost/parameters/input_boost_ms") == "40"),
        ("thread rules: OkHttp -> bg", "'OkHttp Dispatch' -> ac=bg pc=bg" in log),
        ("thread rules: app RenderThread -> ui", re.search(r"\[Default rule \(top-app\)\] 2001 'RenderThread' -> ac=ui pc=ui", log) is not None),
        ("thread rules: UnityMain -> gtmain (prime on touch)", "'UnityMain' -> ac=gtmain" in log),
        ("thread rules: launcher main -> crit (pinned)", re.search(r"\[Launcher\] 1200 .* -> ac=crit", log) is not None),
        ("thread rules: kswapd -> little cores", "'kswapd0' -> ac=bg" in log),
        ("clean exit", rc == 0),
    ]
    ok = True
    print("\n==== smoke test results ====")
    for name, res in checks:
        ok &= bool(res)
        print(("PASS " if res else "FAIL ") + name)
    writes = len(re.findall(r"\] write ", log))
    print(f"sysfs writes logged: {writes}; log lines: {log.count(chr(10))}; daemon CPU time {cpu_ms:.0f} ms over ~19 s (debug logging on)")
    print("RESULT:", "ALL PASS" if ok else "SOME FAILED")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())

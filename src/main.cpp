// SPDX-License-Identifier: GPL-3.0-or-later
//
// uperf-open — an open-source userspace performance controller for
// Motorola edge s pro (Snapdragon 870 / kona, Android 12).
//
// Ideas credited in NOTICE: yc9559/uperf (Apache-2.0) design + config,
// imacte/yumi & shadow3aaa/fas-rs (GPL-3.0) control ideas,
// MoWei-2077/MW_CpuTurboScheduler & QGhostQ555/G_CTS (GPL-3.0) snapshot/restore
// and screen-off ideas, AOSP libperfmgr hint concepts.
//
#include <linux/input.h>
#include <sched.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/signalfd.h>
#include <sys/syscall.h>

#include <algorithm>
#include <cmath>
#include <deque>
#include <set>
#include <unordered_map>

#include "config.hpp"

namespace uo {
Roots g_roots;
Logger g_log;
}  // namespace uo

using namespace uo;

#ifndef UO_STATS_MS
#define UO_STATS_MS 600000
#endif
static const char* kVersion = "0.2.3";

// ============================================================================
// Sysfs writer with snapshot / restore / dedup
// ============================================================================
class Sysfs {
public:
    void init(const std::string& snapPath) {
        snapPath_ = snapPath;
        bootId_ = readStr(PROC("/proc/sys/kernel/random/boot_id"), "unknown");
        std::string text;
        if (readFile(snapPath_, text)) {
            auto lines = split(text, "\n");
            if (!lines.empty() && lines[0] == "bootid " + bootId_) {
                for (size_t i = 1; i < lines.size(); i++) {
                    auto tab = lines[i].find('\t');
                    if (tab == std::string::npos) continue;
                    add(lines[i].substr(0, tab), lines[i].substr(tab + 1));
                }
                LOGI("sysfs: reusing snapshot of this boot (%zu entries) from %s", snap_.size(), snapPath_.c_str());
            } else {
                LOGI("sysfs: stale snapshot (other boot) discarded");
            }
        }
    }
    void remember(const std::string& path) {
        if (idx_.count(path)) return;
        std::string v;
        if (!readFile(path, v, 4096)) return;
        v = trim(v);
        for (auto& ch : v)
            if (ch == '\n' || ch == '\t') ch = ' ';
        add(path, v);
        dirty_ = true;
    }
    bool write(const std::string& path, const std::string& val, bool dedup = true) {
        remember(path);
        auto it = cache_.find(path);
        if (dedup && it != cache_.end() && it->second == val) return true;
        bool ok = writeFile(path, val);
        if (ok) {
            cache_[path] = val;
            LOGD("write %s = %s", path.c_str(), val.c_str());
        } else if (!failed_.count(path)) {
            failed_.insert(path);
            LOGW("sysfs: cannot write '%s' to %s (%s)", val.c_str(), path.c_str(), strerror(errno));
        }
        return ok;
    }
    void forget(const std::string& path) { cache_.erase(path); }
    void persist() {
        if (!dirty_ || snapPath_.empty()) return;
        std::string out = "bootid " + bootId_ + "\n";
        for (auto& kv : snap_) out += kv.first + "\t" + kv.second + "\n";
        std::string tmp = snapPath_ + ".tmp";
        if (writeFileCreate(tmp, out)) rename(tmp.c_str(), snapPath_.c_str());
        dirty_ = false;
    }
    void restore(bool maxToCpuinfo) { restoreEntries(snap_, maxToCpuinfo); }
    static void restoreEntries(const std::vector<std::pair<std::string, std::string>>& e, bool maxToCpuinfo) {
        // 1) raise max first, 2) then min, 3) everything else
        for (auto& kv : e) {
            if (kv.first.find("scaling_max_freq") == std::string::npos) continue;
            std::string v = kv.second;
            if (maxToCpuinfo) {
                std::string dir = kv.first.substr(0, kv.first.rfind('/'));
                std::string m = readStr(dir + "/cpuinfo_max_freq");
                if (!m.empty()) v = m;
            }
            writeFile(kv.first, v);
        }
        for (auto& kv : e)
            if (kv.first.find("scaling_min_freq") != std::string::npos) writeFile(kv.first, kv.second);
        for (auto& kv : e) {
            if (kv.first.find("scaling_max_freq") != std::string::npos || kv.first.find("scaling_min_freq") != std::string::npos)
                continue;
            if (!writeFile(kv.first, kv.second)) LOGW("restore: failed %s = %s", kv.first.c_str(), kv.second.c_str());
        }
        LOGI("sysfs: restored %zu original values", e.size());
    }
    static bool restoreFromFile(const std::string& path, bool maxToCpuinfo) {
        std::string text;
        if (!readFile(path, text)) return false;
        std::vector<std::pair<std::string, std::string>> e;
        auto lines = split(text, "\n");
        for (size_t i = 1; i < lines.size(); i++) {
            auto tab = lines[i].find('\t');
            if (tab != std::string::npos) e.emplace_back(lines[i].substr(0, tab), lines[i].substr(tab + 1));
        }
        restoreEntries(e, maxToCpuinfo);
        return true;
    }

private:
    void add(const std::string& p, const std::string& v) {
        idx_[p] = snap_.size();
        snap_.emplace_back(p, v);
    }
    std::string snapPath_, bootId_;
    std::vector<std::pair<std::string, std::string>> snap_;
    std::map<std::string, size_t> idx_;
    std::map<std::string, std::string> cache_;
    std::set<std::string> failed_;
    bool dirty_ = false;
};

// ============================================================================
// CPU topology
// ============================================================================
struct Cluster {
    int id = 0;
    std::string dir;
    std::vector<int> cpus;
    std::vector<long> opps;  // kHz ascending
    ClusterModel model;
    long wMin = -1, wMax = -1;  // last written
    long lastCap = 0;
    int64_t lastRaise = 0;
    int64_t satSince = -1;

    long nearest(long khz) const {
        long best = opps.front();
        for (long f : opps)
            if (std::labs(f - khz) < std::labs(best - khz) || (std::labs(f - khz) == std::labs(best - khz) && f > best)) best = f;
        return best;
    }
    long atLeast(long khz) const {
        for (long f : opps)
            if (f >= khz) return f;
        return opps.back();
    }
    long atMost(long khz) const {
        long r = opps.front();
        for (long f : opps)
            if (f <= khz) r = f;
        return r;
    }
    long stepDown(long khz) const {
        long r = opps.front();
        for (long f : opps)
            if (f < khz) r = f;
        return r;
    }
    long level(const LevelSpec& l) const {
        if (l.name.empty()) return nearest(l.ghz < 20 ? (long)(l.ghz * 1e6) : (long)l.ghz);
        if (l.name == "min") return opps.front();
        if (l.name == "max") return opps.back();
        if (l.name == "free") return nearest((long)(model.freeFreq * 1e6));
        if (l.name == "plain") return nearest((long)(model.plainFreq * 1e6));
        if (l.name == "sweet") return nearest((long)(model.sweetFreq * 1e6));
        if (l.name == "typical") return nearest((long)(model.typicalFreq * 1e6));
        return opps.back();
    }
    long levelOf(const std::vector<LevelSpec>& v, size_t ci) const {
        if (v.empty()) return opps.front();
        return level(v[std::min(ci, v.size() - 1)]);
    }
};

static std::vector<Cluster> discoverClusters() {
    std::vector<Cluster> cl;
    std::string base = SYS("/sys/devices/system/cpu/cpufreq");
    auto ents = listDir(base);
    std::vector<int> ids;
    for (auto& e : ents)
        if (startsWith(e, "policy")) ids.push_back(atoi(e.c_str() + 6));
    std::sort(ids.begin(), ids.end());
    for (int id : ids) {
        Cluster c;
        c.id = id;
        c.dir = base + "/policy" + std::to_string(id);
        std::string rel = readStr(c.dir + "/related_cpus");
        if (rel.empty()) rel = readStr(c.dir + "/affected_cpus");
        for (auto& t : split(rel)) c.cpus.push_back(atoi(t.c_str()));
        if (c.cpus.empty()) c.cpus.push_back(id);
        for (auto& t : split(readStr(c.dir + "/scaling_available_frequencies"))) c.opps.push_back(atol(t.c_str()));
        if (c.opps.empty()) {
            std::string tis;
            if (readFile(c.dir + "/stats/time_in_state", tis))
                for (auto& ln : split(tis, "\n")) {
                    auto f = split(ln);
                    if (!f.empty()) c.opps.push_back(atol(f[0].c_str()));
                }
        }
        if (c.opps.empty()) {
            long mn = readLL(c.dir + "/cpuinfo_min_freq"), mx = readLL(c.dir + "/cpuinfo_max_freq");
            if (mn > 0) c.opps.push_back(mn);
            if (mx > 0 && mx != mn) c.opps.push_back(mx);
        }
        std::sort(c.opps.begin(), c.opps.end());
        c.opps.erase(std::unique(c.opps.begin(), c.opps.end()), c.opps.end());
        c.opps.erase(std::remove(c.opps.begin(), c.opps.end(), 0L), c.opps.end());
        if (c.opps.empty()) {
            LOGW("topology: policy%d has no frequency table, skipped", id);
            continue;
        }
        c.wMin = readLL(c.dir + "/scaling_min_freq", c.opps.front());
        c.wMax = readLL(c.dir + "/scaling_max_freq", c.opps.back());
        c.lastCap = c.wMax;
        cl.push_back(c);
    }
    return cl;
}

// ============================================================================
// /proc/stat load sampler
// ============================================================================
class LoadSampler {
public:
    bool sample() {
        std::string s;
        if (!readFileHot(PROC("/proc/stat"), s, 16384)) return false;
        const char* p = s.c_str();
        std::fill(util_.begin(), util_.end(), 0.0);
        while (*p) {
            if (p[0] == 'c' && p[1] == 'p' && p[2] == 'u' && p[3] >= '0' && p[3] <= '9') {
                char* q;
                long cpu = strtol(p + 3, &q, 10);
                unsigned long long v[10] = {0};
                for (int i = 0; i < 10; i++) {
                    char* e;
                    v[i] = strtoull(q, &e, 10);
                    if (e == q) break;
                    q = e;
                }
                if (cpu >= 0 && cpu < 64) {
                    unsigned long long total = 0;
                    for (int i = 0; i < 8; i++) total += v[i];  // exclude guest
                    unsigned long long idle = v[3] + v[4];
                    auto& pr = prev_[cpu];
                    if (pr.valid && total > pr.total) {
                        double dt = (double)(total - pr.total);
                        double di = (double)(idle >= pr.idle ? idle - pr.idle : 0);
                        util_[cpu] = std::min(1.0, std::max(0.0, 1.0 - di / dt));
                    }
                    pr.total = total;
                    pr.idle = idle;
                    pr.valid = true;
                }
            }
            while (*p && *p != '\n') p++;
            if (*p) p++;
        }
        return true;
    }
    double util(int cpu) const { return (cpu >= 0 && cpu < 64) ? util_[cpu] : 0; }

private:
    struct T {
        unsigned long long total = 0, idle = 0;
        bool valid = false;
    };
    std::array<T, 64> prev_{};
    std::array<double, 64> util_{};
};

// ============================================================================
// Energy-aware frequency controller (caps on top of schedutil)
// ============================================================================
static double corePower(const ClusterModel& m, long khz) {
    double f = khz / 1e6;
    return m.typicalPower * std::pow(f / m.typicalFreq, 2.6);
}

class FreqController {
public:
    std::vector<Cluster>* cl = nullptr;
    Sysfs* fs = nullptr;
    double bucketJ = -1;
    double lastSysLoad = 0;

    // returns system load (uperf heavyLoad metric)
    double update(int64_t now, const StateParams& p, const std::vector<LevelSpec>& floorSpec, const LoadSampler& ls,
                  double dtSec, bool staticCaps) {
        auto& C = *cl;
        size_t n = C.size();
        std::vector<long> floorF(n), capF(n);
        std::vector<double> usum(n, 0), umaxv(n, 0);
        double sysLoad = 0;
        for (size_t i = 0; i < n; i++) {
            Cluster& c = C[i];
            double umax = 0, us = 0;
            for (int cpu : c.cpus) {
                double u = ls.util(cpu);
                umax = std::max(umax, u);
                us += u;
            }
            usum[i] = us;
            umaxv[i] = umax;
            long cur = readLLHot(c.dir + "/scaling_cur_freq", c.lastCap);
            if (cur <= 0) cur = c.lastCap;
            sysLoad += c.model.efficiency * us * (cur / 1e6);

            long fl = c.levelOf(floorSpec, i);
            if (p.burst > 0) {
                long sweet = c.level({"sweet", -1});
                if (sweet > fl) fl = c.atLeast(fl + (long)((sweet - fl) * std::min(1.0, p.burst)));
            }
            long ce = c.levelOf(p.ceil, i);
            if (ce < fl) ce = fl;

            if (staticCaps) {
                floorF[i] = fl;
                capF[i] = ce;
                continue;
            }
            // saturation tracking for limitEfficiency
            bool sat = umax >= 0.95;
            if (sat) {
                if (c.satSince < 0) c.satSince = now;
            } else {
                c.satSince = -1;
            }
            if (p.limitEfficiency && !(c.satSince >= 0 && now - c.satSince >= p.sustainMs)) {
                long sweet = c.level({"sweet", -1});
                if (ce > sweet) ce = std::max(sweet, fl);
            }
            // demand with load-dependent margin: more headroom when lightly loaded
            double m = p.margin + p.lowLoadMargin * (1.0 - umax);
            double demand = umax * (double)cur;
            double target = demand * (1.0 + m);
            if (sat) target = std::max(target, (double)cur * (1.0 + 2.0 * m));
            long cap = c.atLeast((long)target);
            // prefer the sweet spot: snap down when target is only slightly above it
            long sweet = c.level({"sweet", -1});
            if (cap > sweet && target <= sweet * 1.08 && umax < 0.9) cap = sweet;
            // hold the cap for downDelayMs before lowering (avoid oscillation)
            if (cap >= c.lastCap) {
                c.lastRaise = now;
            } else if (now - c.lastRaise < p.downDelayMs) {
                cap = c.lastCap;
            }
            cap = std::max(cap, std::min(ce, c.levelOf(p.capMin, i)));
            cap = std::max(fl, std::min(ce, cap));
            floorF[i] = fl;
            capF[i] = cap;
        }

        if (!staticCaps) {
            // power budget (uperf slow/fast limit + burst bucket)
            if (bucketJ < 0 || bucketJ > p.fastLimitCapacity) bucketJ = p.fastLimitCapacity;
            double limit = bucketJ > 0.05 ? p.fastLimitPower : p.slowLimitPower;
            auto est = [&]() {
                double P = 0;
                for (size_t i = 0; i < n; i++) P += std::max(usum[i], 0.05) * corePower(C[i].model, capF[i]);
                return P;
            };
            double P = est();
            for (int it = 0; it < 32 && P > limit; it++) {
                int worst = -1;
                double worstCost = 0;
                for (size_t i = 0; i < n; i++) {
                    if (capF[i] <= floorF[i] || usum[i] < 0.02) continue;
                    double cost = corePower(C[i].model, capF[i]) / (C[i].model.efficiency * capF[i] / 1e6);
                    if (worst < 0 || cost > worstCost) {
                        worst = (int)i;
                        worstCost = cost;
                    }
                }
                if (worst < 0) break;
                capF[worst] = std::max(floorF[worst], C[worst].stepDown(capF[worst]));
                capF[worst] = std::max(capF[worst], std::min(capF[worst], C[worst].levelOf(p.capMin, worst)));
                P = est();
            }
            if (P > p.slowLimitPower) bucketJ -= (P - p.slowLimitPower) * dtSec;
            else bucketJ += (p.slowLimitPower - P) * p.recoverScale * dtSec;
            bucketJ = std::max(0.0, std::min(p.fastLimitCapacity, bucketJ));
        }

        for (size_t i = 0; i < n; i++) {
            Cluster& c = C[i];
            if (!staticCaps) c.lastCap = capF[i];
            else c.lastCap = capF[i];
            setRange(c, floorF[i], capF[i]);
        }
        if (g_log.level() <= LV_DEBUG) {
            char buf[256];
            int o = 0;
            for (size_t i = 0; i < n; i++)
                o += snprintf(buf + o, sizeof(buf) - o, " c%zu[u=%.2f %ld-%ld]", i, umaxv[i], floorF[i] / 1000, capF[i] / 1000);
            LOGD("ctl load=%.0f bucket=%.1fJ%s", sysLoad, bucketJ, buf);
        }
        lastSysLoad = sysLoad;
        return sysLoad;
    }

    void setRange(Cluster& c, long mn, long mx) {
        if (mn == c.wMin && mx == c.wMax) return;
        std::string pmin = c.dir + "/scaling_min_freq", pmax = c.dir + "/scaling_max_freq";
        if (mn > c.wMax) {
            fs->write(pmax, std::to_string(mx), false);
            fs->write(pmin, std::to_string(mn), false);
        } else {
            fs->write(pmin, std::to_string(mn), false);
            fs->write(pmax, std::to_string(mx), false);
        }
        c.wMin = mn;
        c.wMax = mx;
    }
};

// ============================================================================
// Touch input (evdev)
// ============================================================================
struct TouchEvent {
    enum Kind { Down, Move, Up } kind;
    bool moved = false;
    double velocity = 0;  // px/s at release
};

class TouchInput {
public:
    struct Dev {
        int fd = -1;
        std::string path;
        int xmin = 0, xmax = 1080, ymin = 0, ymax = 2520;
        int slot = 0;
        std::map<int, int> tids;  // slot -> tracking id
        int primary = -1;
        bool hasBtnTouch = false;
        int btnTouch = -1;  // pending BTN_TOUCH value
        double x = 0, y = 0;
        bool posDirty = false;
        bool down = false, moved = false;
        double dx0 = 0, dy0 = 0;
        std::deque<std::array<double, 3>> hist;  // t, x, y
    };
    std::vector<Dev> devs;
    const Config* cfg = nullptr;

    static bool testBit(const unsigned long* bits, int b) { return bits[b / (8 * sizeof(long))] & (1UL << (b % (8 * sizeof(long)))); }

    void open(const std::string& forced) {
        closeAll();
        if (!forced.empty()) {
            int fd = ::open(forced.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            if (fd >= 0) {
                Dev d;
                d.fd = fd;
                d.path = forced;
                d.xmax = cfg->displayW;
                d.ymax = cfg->displayH;
                devs.push_back(d);
                LOGI("input: forced device %s (range %dx%d)", forced.c_str(), d.xmax, d.ymax);
            } else {
                LOGE("input: cannot open %s: %s", forced.c_str(), strerror(errno));
            }
            return;
        }
        std::string dir = DEV("/dev/input");
        for (auto& e : listDir(dir)) {
            if (!startsWith(e, "event")) continue;
            std::string p = dir + "/" + e;
            int fd = ::open(p.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            if (fd < 0) continue;
            unsigned long abs[(ABS_MAX + 1) / (8 * sizeof(long)) + 1] = {0};
            if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs)), abs) < 0 || !testBit(abs, ABS_MT_POSITION_X) ||
                !testBit(abs, ABS_MT_POSITION_Y)) {
                close(fd);
                continue;
            }
            Dev d;
            d.fd = fd;
            d.path = p;
            input_absinfo ai;
            if (ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &ai) == 0) { d.xmin = ai.minimum; d.xmax = ai.maximum; }
            if (ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &ai) == 0) { d.ymin = ai.minimum; d.ymax = ai.maximum; }
            char name[128] = "?";
            ioctl(fd, EVIOCGNAME(sizeof(name)), name);
            LOGI("input: touchscreen %s \"%s\" x[%d,%d] y[%d,%d]", p.c_str(), name, d.xmin, d.xmax, d.ymin, d.ymax);
            devs.push_back(d);
        }
        if (devs.empty()) LOGW("input: no touchscreen found under %s", dir.c_str());
    }
    void closeAll() {
        for (auto& d : devs)
            if (d.fd >= 0) close(d.fd);
        devs.clear();
    }

    // read & parse; append high-level events
    void read(Dev& d, int64_t now, std::vector<TouchEvent>& out) {
        input_event evs[64];
        for (;;) {
            ssize_t n = ::read(d.fd, evs, sizeof(evs));
            if (n <= 0) break;
            int cnt = n / sizeof(input_event);
            for (int i = 0; i < cnt; i++) handle(d, evs[i], now, out);
            if (n < (ssize_t)sizeof(evs)) break;
        }
    }

private:
    void handle(Dev& d, const input_event& e, int64_t now, std::vector<TouchEvent>& out) {
        if (e.type == EV_ABS) {
            switch (e.code) {
                case ABS_MT_SLOT: d.slot = e.value; break;
                case ABS_MT_TRACKING_ID:
                    if (e.value < 0) {
                        d.tids.erase(d.slot);
                        if (d.slot == d.primary) d.primary = d.tids.empty() ? -1 : d.tids.begin()->first;
                    } else {
                        d.tids[d.slot] = e.value;
                        if (d.primary < 0) d.primary = d.slot;
                    }
                    break;
                case ABS_MT_POSITION_X:
                    if (d.slot == d.primary || d.primary < 0) { d.x = e.value; d.posDirty = true; }
                    break;
                case ABS_MT_POSITION_Y:
                    if (d.slot == d.primary || d.primary < 0) { d.y = e.value; d.posDirty = true; }
                    break;
            }
        } else if (e.type == EV_KEY && e.code == BTN_TOUCH) {
            d.hasBtnTouch = true;
            d.btnTouch = e.value;
        } else if (e.type == EV_SYN && e.code == SYN_REPORT) {
            // kernel timestamp of this frame (per-fd clock, REALTIME by default): exact
            // spacing even when several frames are read in one batch
            double evt = e.time.tv_sec * 1000.0 + e.time.tv_usec / 1000.0;
            if (evt <= 0) evt = (double)now;
            bool fingers = !d.tids.empty();
            if (d.hasBtnTouch && d.btnTouch >= 0 && d.tids.empty() && d.primary < 0) fingers = d.btnTouch > 0;
            d.btnTouch = -1;
            if (fingers && !d.down) {
                d.down = true;
                d.moved = false;
                d.dx0 = d.x;
                d.dy0 = d.y;
                d.hist.clear();
                d.hist.push_back({evt, d.x, d.y});
                out.push_back({TouchEvent::Down});
            } else if (fingers && d.down) {
                if (d.posDirty) {
                    d.hist.push_back({evt, d.x, d.y});
                    while (d.hist.size() > 2 && evt - d.hist.front()[0] > 120) d.hist.pop_front();
                    double rx = std::max(1, d.xmax - d.xmin), ry = std::max(1, d.ymax - d.ymin);
                    if (!d.moved && (std::fabs(d.x - d.dx0) / rx > cfg->swipeThd || std::fabs(d.y - d.dy0) / ry > cfg->swipeThd)) {
                        d.moved = true;
                        out.push_back({TouchEvent::Move, true});
                    }
                }
            } else if (!fingers && d.down) {
                d.down = false;
                TouchEvent te{TouchEvent::Up, d.moved};
                if (d.moved && d.hist.size() >= 2) {
                    // end velocity over the last ~80ms of samples
                    auto& last = d.hist.back();
                    size_t k = 0;
                    while (k + 1 < d.hist.size() && last[0] - d.hist[k][0] > 80) k++;
                    auto& first = d.hist[k];
                    double dt = (last[0] - first[0]) / 1000.0;
                    if (dt >= 0.008) {
                        double sx = cfg->displayW / (double)std::max(1, d.xmax - d.xmin);
                        double sy = cfg->displayH / (double)std::max(1, d.ymax - d.ymin);
                        double vx = (last[1] - first[1]) * sx / dt, vy = (last[2] - first[2]) * sy / dt;
                        te.velocity = std::sqrt(vx * vx + vy * vy);
                    }
                }
                out.push_back(te);
            }
            d.posDirty = false;
        }
    }
};

// Android OverScroller spline fling duration (AOSP OverScroller.java)
static int flingDurationMs(double velocity, double densityDpi) {
    if (velocity <= 0) return 0;
    const double INFLEXION = 0.35, FRICTION = 0.015;
    const double DECEL = std::log(0.78) / std::log(0.9);
    double coeff = 9.80665 * 39.37 * densityDpi * 0.84;
    double l = std::log(INFLEXION * velocity / (FRICTION * coeff));
    return (int)(1000.0 * std::exp(l / (DECEL - 1.0)));
}

// ============================================================================
// process helpers
// ============================================================================
static std::string procCmdline(int pid) {
    std::string s;
    if (!readFile(PROC("/proc/" + std::to_string(pid) + "/cmdline"), s, 512)) return "";
    auto z = s.find('\0');
    if (z != std::string::npos) s.resize(z);
    return trim(s);
}
static std::string procComm(int pid, int tid = -1) {
    if (tid < 0) return readStr(PROC("/proc/" + std::to_string(pid) + "/comm"));
    return readStr(PROC("/proc/" + std::to_string(pid) + "/task/" + std::to_string(tid) + "/comm"));
}
static bool looksLikePackage(const std::string& s) {
    return !s.empty() && s[0] != '/' && s.find('.') != std::string::npos && s.find(' ') == std::string::npos;
}
static std::string packageOf(const std::string& cmd) {
    auto c = cmd.find(':');
    return c == std::string::npos ? cmd : cmd.substr(0, c);
}

// ============================================================================
// Thread placement (affinity / nice / uclamp)
// ============================================================================
struct sched_attr_compat {
    uint32_t size;
    uint32_t sched_policy;
    uint64_t sched_flags;
    int32_t sched_nice;
    uint32_t sched_priority;
    uint64_t sched_runtime, sched_deadline, sched_period;
    uint32_t sched_util_min, sched_util_max;
};
#ifndef SCHED_FLAG_KEEP_POLICY
#define SCHED_FLAG_KEEP_POLICY 0x08
#define SCHED_FLAG_KEEP_PARAMS 0x10
#define SCHED_FLAG_UTIL_CLAMP_MIN 0x20
#endif

class ThreadPlacer {
public:
    const Config* cfg = nullptr;
    bool dry = false;
    bool uclampOk = false;
    int scene = -1;

    struct Entry {
        int pid, tid, ac, pc;
    };
    std::vector<Entry> pinned, top;

    void probe() {
        sched_attr_compat a{};
        a.size = sizeof(a);
        a.sched_flags = SCHED_FLAG_KEEP_POLICY | SCHED_FLAG_KEEP_PARAMS | SCHED_FLAG_UTIL_CLAMP_MIN;
        a.sched_util_min = 0;
        uclampOk = !dry && syscall(SYS_sched_setattr, 0, &a, 0) == 0;
        LOGI("sched: per-task uclamp %s", uclampOk ? "available" : "not available (nice/affinity only)");
    }

    const ProcRule* matchProc(const std::string& name, bool topOnly) {
        for (auto& r : cfg->rules) {
            if (!topOnly && !r.pinned) continue;
            if (std::regex_search(name, r.re)) return &r;
        }
        return nullptr;
    }

    void collect(int pid, const ProcRule* r, std::vector<Entry>& out) {
        if (!r) return;
        std::string tdir = PROC("/proc/" + std::to_string(pid) + "/task");
        for (auto& t : listDir(tdir)) {
            if (!isNumeric(t.c_str())) continue;
            int tid = atoi(t.c_str());
            std::string comm = procComm(pid, tid);
            for (auto& tr : r->rules) {
                bool hit = tr.matchAll || (tr.mainThread ? tid == pid : std::regex_search(comm, tr.re));
                if (!hit) continue;
                if (tr.ac >= 0 || tr.pc >= 0) {
                    out.push_back({pid, tid, tr.ac, tr.pc});
                    LOGD("sched: [%s] %d '%s' -> ac=%s pc=%s", r->name.c_str(), tid, comm.c_str(),
                         tr.ac >= 0 ? cfg->aff[tr.ac].name.c_str() : "auto", tr.pc >= 0 ? cfg->prio[tr.pc].name.c_str() : "auto");
                }
                break;
            }
        }
    }

    void scanPinned() {
        pinned.clear();
        int procs = 0;
        for (auto& e : listDir(PROC("/proc"))) {
            if (!isNumeric(e.c_str())) continue;
            int pid = atoi(e.c_str());
            std::string name = procCmdline(pid);
            if (name.empty()) name = procComm(pid);
            if (name.empty()) continue;
            const ProcRule* r = matchProc(name, false);
            if (r && r->pinned) {
                collect(pid, r, pinned);
                procs++;
            }
        }
        LOGI("sched: pinned rules matched %d processes, %zu threads", procs, pinned.size());
        applyList(pinned, true);
    }

    void scanTop(const std::vector<int>& pids) {
        top.clear();
        for (int pid : pids) {
            std::string name = procCmdline(pid);
            if (name.empty()) continue;
            const ProcRule* r = matchProc(name, true);
            if (r && r->pinned) continue;  // already handled by pinned list
            collect(pid, r, top);
        }
        LOGD("sched: top-app threads tracked: %zu", top.size());
        applyList(top, true);
    }

    void setScene(int sc) {
        if (sc == scene) return;
        scene = sc;
        applyList(pinned, false);
        applyList(top, false);
    }

    void resetAll() {
        cpu_set_t all;
        CPU_ZERO(&all);
        for (int i = 0; i < 8; i++) CPU_SET(i, &all);
        int n = 0;
        for (auto& kv : applied_) {
            int tid = kv.first;
            if (dry) continue;
            if (kv.second.mask) sched_setaffinity(tid, sizeof(all), &all);
            auto o = origNice_.find(tid);
            if (o != origNice_.end()) setpriority(PRIO_PROCESS, tid, o->second);
            if (kv.second.uclamp >= 0 && uclampOk) setUclamp(tid, 0);
            n++;
        }
        applied_.clear();
        LOGI("sched: reset %d threads", n);
    }

private:
    struct Applied {
        uint64_t mask = 0;
        int nice = 999;
        int uclamp = -1;
    };
    std::unordered_map<int, Applied> applied_;
    std::unordered_map<int, int> origNice_;
    std::set<int> deadSet_;

    bool setUclamp(int tid, int v) {
        sched_attr_compat a{};
        a.size = sizeof(a);
        a.sched_flags = SCHED_FLAG_KEEP_POLICY | SCHED_FLAG_KEEP_PARAMS | SCHED_FLAG_UTIL_CLAMP_MIN;
        a.sched_util_min = v;
        return syscall(SYS_sched_setattr, tid, &a, 0) == 0;
    }

    void applyList(std::vector<Entry>& list, bool force) {
        if (scene < 0) return;
        int changed = 0, dead = 0;
        for (auto& e : list) {
            uint64_t mask = 0;
            int nice = 999, uc = -1;
            if (e.ac >= 0) {
                const std::string& mn = cfg->aff[e.ac].mask[scene];
                if (!mn.empty()) mask = cfg->cpumask.at(mn);
            }
            if (e.pc >= 0) {
                int pv = cfg->prio[e.pc].prio[scene];
                if (pv >= 100 && pv <= 139) nice = pv - 120;
                uc = cfg->prio[e.pc].uclampMin[scene];
            }
            if (!mask && nice == 999 && uc < 0) continue;
            Applied& a = applied_[e.tid];
            if (!force && a.mask == mask && a.nice == nice && a.uclamp == uc) continue;
            bool ok = true;
            if (mask && (force || a.mask != mask)) {
                cpu_set_t cs;
                CPU_ZERO(&cs);
                for (int i = 0; i < 64; i++)
                    if (mask & (1ULL << i)) CPU_SET(i, &cs);
                if (!dry && sched_setaffinity(e.tid, sizeof(cs), &cs) != 0 && errno == ESRCH) ok = false;
            }
            if (nice != 999 && (force || a.nice != nice)) {
                if (!origNice_.count(e.tid) && !dry) {
                    errno = 0;
                    int cur = getpriority(PRIO_PROCESS, e.tid);
                    if (errno == 0) origNice_[e.tid] = cur;
                }
                if (!dry && setpriority(PRIO_PROCESS, e.tid, nice) != 0 && errno == ESRCH) ok = false;
            }
            if (uc >= 0 && uclampOk && (force || a.uclamp != uc)) setUclamp(e.tid, uc);
            if (!ok) {
                dead++;
                deadSet_.insert(e.tid);
                applied_.erase(e.tid);
                continue;
            }
            a.mask = mask;
            a.nice = nice;
            a.uclamp = uc;
            changed++;
        }
        if (dead) list.erase(std::remove_if(list.begin(), list.end(), [&](const Entry& e) { return deadSet_.count(e.tid) > 0; }), list.end());
        deadSet_.clear();
        if (changed) LOGD("sched: scene=%s applied to %d threads%s", kSceneNames[scene], changed, dry ? " (dry)" : "");
        if (applied_.size() > 20000) applied_.clear();
    }
};

// ============================================================================
// Daemon
// ============================================================================
struct Args {
    std::string config = "/sdcard/Android/yc/uperf-open/uperf-open.json";
    std::string stateDir = "/data/adb/uperf_open";
    std::string inputDevice, homePackage, logFile, fallbackConfig;
    bool logStderr = false, noSched = false, restore = false, check = false;
    int runFor = 0;
    int logLevelOverride = -1;
};

static volatile sig_atomic_t g_stop = 0;

class Daemon {
public:
    explicit Daemon(const Args& a) : args_(a) {}

    int run();

private:
    // ---- config / files
    bool loadCfg(bool initial);
    std::string realUserPath(const std::string& p) const;
    void reloadModeFiles();
    std::string effectiveMode() const;
    void applyMode(const char* why);
    void checkUserFiles(int64_t now);
    bool isWatchedName(const char* n) const {
        auto base = [](const std::string& p) { return p.substr(p.rfind('/') + 1); };
        return base(cfg_.modeFile) == n || base(cfg_.perappFile) == n || base(cfgPath_) == n;
    }

    // ---- events
    void onTouch(const TouchEvent& e, int64_t now);
    void onTopAppChanged(int64_t now);
    void evaluateTopApp(int64_t now, bool second);
    void pollScreen(int64_t now);
    void setScreen(bool on, int64_t now);

    // ---- state machine
    State resolve(int64_t now) const;
    void updateTimers(int64_t now, double sysLoad);
    void refresh(int64_t now, bool forceSample);
    void control(int64_t now, bool fresh);
    void applyCpusets();
    void sampleRender(int64_t now);
    void findSf();

    Args args_;
    Config cfg_;
    std::string cfgText_;
    Sysfs fs_;
    std::vector<Cluster> clusters_;
    LoadSampler ls_;
    FreqController fc_;
    TouchInput touch_;
    ThreadPlacer placer_;

    int ep_ = -1, ino_ = -1, sfd_ = -1;
    int wdTopProcs_ = -1, wdTopTasks_ = -1, wdUser_ = -1, wdCfgDir_ = -1, wdInput_ = -1;
    std::string cfgPath_, userReal_;

    // mode
    std::string fixedMode_;  // "" = auto
    std::map<std::string, std::string> perapp_;
    std::string curMode_;
    long long mtMode_ = -2, mtPerapp_ = -2, mtCfg_ = -2;
    int64_t nextFileCheck_ = 0;
    bool forceUserReload_ = false;

    // screen
    std::string blPath_;
    bool screenOn_ = true;
    int64_t screenOffSince_ = -1;
    int64_t nextScreenPoll_ = 0;

    // top app
    int topPid_ = -1;
    std::string topPkg_;
    std::vector<int> topPids_;
    int64_t topPendingAt_ = -1, topSecondAt_ = -1;
    std::unordered_map<int, std::string> cmdCache_;
    int64_t topRescanAt_[2] = {-1, -1};
    int64_t lastTouchWake_ = 0;
    int64_t lastTopScan_ = 0;
    int64_t nextPinnedScan_ = 0;

    // interaction state
    State state_ = S_IDLE;
    bool fingerDown_ = false, moved_ = false;
    int64_t downAt_ = 0;
    bool tapActive_ = false;
    int64_t tapUntil_ = 0, tapHardUntil_ = 0, tapFloorUntil_ = 0, lastTapRelease_ = -100000, tapEndedAt_ = -100000;
    bool restartUsed_ = true;
    bool flingActive_ = false;
    int64_t flingStart_ = 0, flingUntil_ = 0;
    bool launchActive_ = false;
    int64_t launchStart_ = 0, launchUntil_ = 0, lastLaunch_ = -100000, lowLoadSince_ = -1;
    bool heavyActive_ = false;
    int64_t heavyStart_ = 0, heavyUntil_ = 0, heavyAllowedAt_ = 0;
    int heavyLowCnt_ = 0;
    int64_t lingerUntil_ = 0;

    // render tracking
    int sfPid_ = -1;
    unsigned long long sfPrevNs_ = 0;
    bool sfPrevValid_ = false, sfUseStat_ = false;
    int64_t lastRenderActive_ = 0, sfLastSample_ = 0;
    int renderStreak_ = 0;

    // sampling
    int64_t nextSample_ = 0, lastSample_ = 0;
    double sysLoad_ = 0;
    int64_t startedAt_ = 0;
    // --- stats / diagnostics (v0.2) ---
    int64_t stMs_[S_COUNT] = {};
    int64_t lastStateAt_ = 0, nextStats_ = 0, nextOvCheck_ = 0, lastOvLog_ = 0, statsSince_ = 0;
    long loops_ = 0;
    int ovMin_ = 0, ovMax_ = 0, boosts_ = 0;
    std::vector<std::vector<std::pair<long, long long>>> tis_;
    long long selfTicks_ = 0;
    void statsTick(int64_t now);
    static std::vector<std::pair<long, long long>> readTis(const std::string& dir);
};

std::string Daemon::realUserPath(const std::string& p) const {
    // /sdcard is FUSE on Android 11+: watch the lower filesystem so inotify sees
    // writes coming from any view (Scene, root shell, MT manager...)
    static const char* pref[] = {"/sdcard/", "/storage/emulated/0/"};
    for (auto pr : pref) {
        if (startsWith(p, pr) && isDir("/data/media/0")) return "/data/media/0/" + p.substr(strlen(pr));
    }
    return p;
}

bool Daemon::loadCfg(bool initial) {
    std::string text;
    if (!readFile(cfgPath_, text)) {
        LOGE("config: cannot read %s", cfgPath_.c_str());
        return false;
    }
    try {
        Config c = loadConfig(text, args_.homePackage);
        cfg_ = std::move(c);
        cfgText_ = text;
    } catch (std::exception& e) {
        LOGE("config: %s -> %s (keeping previous config)", cfgPath_.c_str(), e.what());
        return false;
    }
    g_log.setLevel(args_.logLevelOverride >= 0 ? args_.logLevelOverride : cfg_.logLevel);
    LOGI("config: using [%s] by [%s]%s", cfg_.name.c_str(), cfg_.author.c_str(), initial ? "" : " (hot reload)");
    touch_.cfg = &cfg_;
    placer_.cfg = &cfg_;
    for (size_t i = 0; i < clusters_.size(); i++) clusters_[i].model = cfg_.model[std::min(i, cfg_.model.size() - 1)];
    if (clusters_.size() != cfg_.model.size())
        LOGW("config: %zu clusters found but powerModel has %zu entries", clusters_.size(), cfg_.model.size());
    return true;
}

void Daemon::reloadModeFiles() {
    std::string m = readStr(realUserPath(cfg_.modeFile));
    if (m.empty()) m = readStr(cfg_.modeFile);
    m = split(m.empty() ? std::string("auto") : m).front();
    if (m == "pedestal") m = "performance";
    if (m == "auto" || m == "init" || m == "igoned" || m == "ignored") fixedMode_ = (m == "auto") ? "" : fixedMode_;
    else if (cfg_.modes.count(m)) fixedMode_ = m;
    else LOGW("mode: unknown mode '%s' in %s, ignored", m.c_str(), cfg_.modeFile.c_str());

    perapp_.clear();
    std::string txt;
    if (readFile(realUserPath(cfg_.perappFile), txt) || readFile(cfg_.perappFile, txt)) {
        for (auto& ln : split(txt, "\n")) {
            std::string l = trim(ln);
            if (l.empty() || l[0] == '#') continue;
            auto f = split(l);
            if (f.size() < 2) continue;
            std::string md = f[1] == "pedestal" ? "performance" : f[1];
            if (!cfg_.modes.count(md)) {
                LOGW("perapp: unknown mode '%s' for %s", md.c_str(), f[0].c_str());
                continue;
            }
            perapp_[f[0]] = md;
        }
    }
    LOGI("mode: switch file says '%s', %zu per-app rules", fixedMode_.empty() ? "auto" : fixedMode_.c_str(), perapp_.size());
}

std::string Daemon::effectiveMode() const {
    if (!fixedMode_.empty()) return fixedMode_;
    if (!screenOn_) {
        auto it = perapp_.find("-");
        return it != perapp_.end() ? it->second : cfg_.screenOffMode;
    }
    auto it = perapp_.find(topPkg_);
    if (it != perapp_.end()) return it->second;
    it = perapp_.find("*");
    if (it != perapp_.end()) return it->second;
    return cfg_.defaultMode;
}

void Daemon::applyMode(const char* why) {
    std::string m = effectiveMode();
    if (!cfg_.modes.count(m)) m = cfg_.defaultMode;
    if (m != curMode_) {
        LOGI("mode: %s -> %s (%s%s%s)", curMode_.empty() ? "(none)" : curMode_.c_str(), m.c_str(), why,
             topPkg_.empty() ? "" : ", app=", topPkg_.c_str());
        curMode_ = m;
        fc_.bucketJ = -1;
    }
}

void Daemon::checkUserFiles(int64_t now) {
    nextFileCheck_ = now + 5000;
    long long a = mtimeNs(realUserPath(cfg_.modeFile)), b = mtimeNs(realUserPath(cfg_.perappFile)), c = mtimeNs(cfgPath_);
    if (c != mtCfg_) {
        bool first = mtCfg_ == -2;
        mtCfg_ = c;
        if (!first) {
            std::string text;
            if (readFile(cfgPath_, text) && text != cfgText_ && loadCfg(false)) {
                touch_.open(args_.inputDevice);
                for (auto& d : touch_.devs) {
                    epoll_event ev{};
                    ev.events = EPOLLIN;
                    ev.data.u64 = 100 + (&d - &touch_.devs[0]);
                    epoll_ctl(ep_, EPOLL_CTL_ADD, d.fd, &ev);
                }
                applyCpusets();
                placer_.scene = -1;
                placer_.scanPinned();
                placer_.scanTop(topPids_);
                mtMode_ = -3;  // force mode re-read with the new config
            }
        }
    }
    if (a != mtMode_ || b != mtPerapp_ || forceUserReload_) {
        forceUserReload_ = false;
        mtMode_ = a;
        mtPerapp_ = b;
        reloadModeFiles();
        applyMode("mode file");
        refresh(now, true);
    }
}

// ---------------------------------------------------------------------------
void Daemon::applyCpusets() {
    auto& list = screenOn_ ? cfg_.cpusetOn : cfg_.cpusetOff;
    for (auto& kv : list) {
        std::string p = DEV("/dev/cpuset/" + kv.first + "/cpus");
        if (!exists(p)) continue;
        fs_.write(p, kv.second);
    }
}

void Daemon::findSf() {
    sfPid_ = -1;
    sfPrevValid_ = false;
    for (auto& e : listDir(PROC("/proc"))) {
        if (!isNumeric(e.c_str())) continue;
        int pid = atoi(e.c_str());
        if (procComm(pid) == "surfaceflinger") {
            sfPid_ = pid;
            break;
        }
    }
    if (sfPid_ > 0) {
        std::string ss = PROC("/proc/" + std::to_string(sfPid_) + "/task/" + std::to_string(sfPid_) + "/schedstat");
        sfUseStat_ = readStr(ss).empty();
        LOGI("render: surfaceflinger pid %d, using %s", sfPid_, sfUseStat_ ? "stat ticks" : "schedstat ns");
    } else {
        LOGW("render: surfaceflinger not found, render-end detection disabled");
    }
}

void Daemon::sampleRender(int64_t now) {
    if (!cfg_.sfEnable || sfPid_ <= 0) return;
    std::string base = PROC("/proc/" + std::to_string(sfPid_) + "/task/" + std::to_string(sfPid_));
    unsigned long long ns = 0;
    std::string s;
    if (!sfUseStat_) {
        if (!readFileHot(base + "/schedstat", s, 256)) { findSf(); return; }
        ns = strtoull(s.c_str(), nullptr, 10);
    } else {
        if (!readFileHot(base + "/stat", s, 1024)) { findSf(); return; }
        auto rp = s.rfind(')');
        auto f = split(rp == std::string::npos ? s : s.substr(rp + 2));
        if (f.size() > 13) ns = (strtoull(f[11].c_str(), nullptr, 10) + strtoull(f[12].c_str(), nullptr, 10)) * 10000000ULL;
    }
    if (now - sfLastSample_ > 150) sfPrevValid_ = false;  // stale baseline after idle
    if (sfPrevValid_) {
        unsigned long long d = ns >= sfPrevNs_ ? ns - sfPrevNs_ : 0;
        bool active = sfUseStat_ ? d > 0 : d >= (unsigned long long)(cfg_.renderActiveUs * 1000);
        if (active) {
            lastRenderActive_ = now;
            renderStreak_++;
        } else {
            renderStreak_ = 0;
        }
    }
    sfPrevNs_ = ns;
    sfPrevValid_ = true;
    sfLastSample_ = now;
}

// ---------------------------------------------------------------------------
State Daemon::resolve(int64_t now) const {
    if (!screenOn_) return S_SCREENOFF;
    if (launchActive_) return S_LAUNCH;
    if (heavyActive_) return S_HEAVY;
    if (fingerDown_) {
        if (moved_) return S_SWIPE;
        return (now - downAt_ < cfg_.holdEnterMs) ? S_TAP : S_TOUCH;
    }
    if (flingActive_) return S_FLING;
    if (tapActive_) return S_TAP;
    if (now < lingerUntil_) return S_TOUCH;
    return S_IDLE;
}

void Daemon::updateTimers(int64_t now, double sysLoad) {
    bool renderTracking = cfg_.sfEnable && sfPid_ > 0;
    bool renderIdle = renderTracking && now - lastRenderActive_ >= cfg_.renderIdleMs;
    if (tapActive_ && !fingerDown_) {
        if (now >= tapHardUntil_ || (now >= tapUntil_ && (!renderTracking || renderIdle))) {
            tapActive_ = false;
            tapEndedAt_ = now;
            lingerUntil_ = now + cfg_.touchLingerMs;
            LOGD("hint: tap boost end after %lldms%s", (long long)(now - lastTapRelease_), renderIdle ? " (render idle)" : "");
        }
    }
    // lagging UI response: rendering restarts shortly after an early exit -> restore boost once
    if (!tapActive_ && !fingerDown_ && !flingActive_ && !restartUsed_ && renderTracking && tapEndedAt_ > lastTapRelease_ &&
        now - lastTapRelease_ < cfg_.renderRestartMs && renderStreak_ >= 2) {
        restartUsed_ = true;
        tapActive_ = true;
        tapUntil_ = now + cfg_.tapReleaseMs / 2;
        tapHardUntil_ = now + cfg_.tapMaxMs / 2;
        tapFloorUntil_ = now + cfg_.tapBoostMs;
        LOGD("hint: render restarted %lldms after tap, boost restored", (long long)(now - lastTapRelease_));
    }
    if (flingActive_) {
        if (now >= flingUntil_ || (renderTracking && now - flingStart_ >= cfg_.flingMinMs && renderIdle)) {
            flingActive_ = false;
            lingerUntil_ = now + cfg_.touchLingerMs;
            LOGD("hint: fling end after %lldms%s", (long long)(now - flingStart_), renderIdle ? " (render idle)" : "");
        }
    }
    if (launchActive_) {
        bool end = now >= launchUntil_;
        if (!end && now - launchStart_ >= cfg_.launchMinMs) {
            if (sysLoad < cfg_.idleLoad) {
                if (lowLoadSince_ < 0) lowLoadSince_ = now;
                if (now - lowLoadSince_ >= cfg_.launchIdleExitMs) end = true;
            } else {
                lowLoadSince_ = -1;
            }
        }
        if (end) {
            launchActive_ = false;
            lingerUntil_ = std::max(lingerUntil_, now + cfg_.touchLingerMs);
            LOGD("hint: launch boost end after %lldms (load=%.0f)", (long long)(now - launchStart_), sysLoad);
        }
    }
    // heavy load during interaction (uperf HeavyLoad with burst slack)
    State base = resolve(now);
    if (!heavyActive_ && !launchActive_ && (base == S_TAP || base == S_SWIPE || base == S_FLING || (base == S_TOUCH && fingerDown_)) &&
        sysLoad > cfg_.heavyLoad && now >= heavyAllowedAt_) {
        heavyActive_ = true;
        heavyStart_ = now;
        heavyUntil_ = now + cfg_.heavyMaxMs;
        heavyLowCnt_ = 0;
        LOGD("hint: heavy load %.0f > %.0f", sysLoad, cfg_.heavyLoad);
    } else if (heavyActive_) {
        heavyLowCnt_ = sysLoad < cfg_.idleLoad ? heavyLowCnt_ + 1 : 0;
        if (now >= heavyUntil_ || (now - heavyStart_ >= 100 && heavyLowCnt_ >= 2)) {
            heavyActive_ = false;
            heavyAllowedAt_ = now + cfg_.burstSlackMs;
            lingerUntil_ = std::max(lingerUntil_, now + cfg_.touchLingerMs);
            LOGD("hint: heavy end after %lldms", (long long)(now - heavyStart_));
        }
    }
}

void Daemon::control(int64_t now, bool fresh) {
    const Mode& md = cfg_.modes.at(curMode_);
    const StateParams& p = md.st[state_];
    if (fresh) {
        ls_.sample();
    }
    double dt = lastSample_ ? (now - lastSample_) / 1000.0 : 0.05;
    lastSample_ = now;
    const std::vector<LevelSpec>* floor = &p.floor;
    // tap: full floor only right after finger down / release; touch floor otherwise
    if (state_ == S_TAP && now >= tapFloorUntil_) floor = &md.st[S_TOUCH].floor;
    bool staticCaps = p.sampleMs <= 0;
    sysLoad_ = fc_.update(now, p, *floor, ls_, std::min(dt, 1.0), staticCaps);
}

void Daemon::refresh(int64_t now, bool forceSample) {
    if (forceSample || now >= nextSample_) {
        const StateParams& p0 = cfg_.modes.at(curMode_).st[state_];
        bool interactive = state_ != S_IDLE && state_ != S_SCREENOFF;
        if (interactive) sampleRender(now);
        bool doSample = p0.sampleMs > 0;
        if (doSample && now - lastSample_ >= 5) ls_.sample();
        updateTimers(now, fc_.lastSysLoad);
        State ns = resolve(now);
        if (ns != state_) {
            LOGD("state: %s -> %s [%s]", kStateNames[state_], kStateNames[ns], curMode_.c_str());
            bool scr = (ns == S_SCREENOFF) != (state_ == S_SCREENOFF);
            if (lastStateAt_) stMs_[state_] += now - lastStateAt_;
            lastStateAt_ = now;
            if (ns == S_TAP || ns == S_LAUNCH || ns == S_HEAVY) boosts_++;
            state_ = ns;
            if (scr) applyCpusets();
        }
        const StateParams& p = cfg_.modes.at(curMode_).st[state_];
        if (cfg_.schedEnable) placer_.setScene(p.scene);
        control(now, false);
        nextSample_ = p.sampleMs > 0 ? now + p.sampleMs : now + 3600 * 1000;
    }
}

// ---------------------------------------------------------------------------
void Daemon::onTouch(const TouchEvent& e, int64_t now) {
    if (!screenOn_) {
        nextScreenPoll_ = now;  // a touch while "off" -> re-check screen right away
        return;
    }
    switch (e.kind) {
        case TouchEvent::Down:
            fingerDown_ = true;
            moved_ = false;
            downAt_ = now;
            tapFloorUntil_ = now + cfg_.tapBoostMs;
            flingActive_ = false;
            LOGD("touch: down");
            if (now - lastTopScan_ > 5000 && !topPids_.empty()) topRescanAt_[0] = now + 50;
            break;
        case TouchEvent::Move:
            if (moved_) return;  // v0.2.1: only the first move re-evaluates; later moves follow the normal sample clock
            moved_ = true;
            LOGD("touch: swipe");
            break;
        case TouchEvent::Up:
            fingerDown_ = false;
            if (e.moved) {
                int d = flingDurationMs(e.velocity, cfg_.densityDpi);
                d = std::max(cfg_.flingMinMs, std::min(cfg_.flingMaxMs, d));
                flingActive_ = true;
                flingStart_ = now;
                flingUntil_ = now + d;
                tapActive_ = false;
                LOGD("touch: up, fling v=%.0fpx/s est=%dms", e.velocity, d);
            } else {
                tapActive_ = true;
                restartUsed_ = false;
                lastTapRelease_ = now;
                tapUntil_ = now + cfg_.tapReleaseMs;
                tapHardUntil_ = now + cfg_.tapMaxMs;
                tapFloorUntil_ = now + cfg_.tapBoostMs;
                LOGD("touch: up, tap");
            }
            break;
    }
    refresh(now, true);
}

void Daemon::evaluateTopApp(int64_t now, bool second) {
    std::string s;
    std::string procs = DEV("/dev/cpuset/top-app/cgroup.procs");
    if (!readFile(procs, s, 65536)) return;
    std::vector<int> pids;
    for (auto& t : split(s, "\n ")) pids.push_back(atoi(t.c_str()));
    std::unordered_map<int, std::string> nc;
    int best = -1, bestAdj = 100000;
    std::vector<int> apps;
    for (int pid : pids) {
        auto it = cmdCache_.find(pid);
        std::string cmd = it != cmdCache_.end() ? it->second : procCmdline(pid);
        if (cmd.empty()) continue;
        nc[pid] = cmd;
        if (!looksLikePackage(cmd)) continue;
        apps.push_back(pid);
        if (cmd.find(':') != std::string::npos) continue;  // sub-process
        long long adj = readLL(PROC("/proc/" + std::to_string(pid) + "/oom_score_adj"), 1000);
        if (adj < 0) continue;  // persistent/system (systemui = -800)
        if (adj < bestAdj || (adj == bestAdj && pid > best)) {
            best = pid;
            bestAdj = (int)adj;
        }
    }
    cmdCache_.swap(nc);
    topPids_ = apps;
    if (best < 0) return;
    std::string pkg = packageOf(cmdCache_[best]);
    if (best == topPid_ && pkg == topPkg_) return;
    bool pkgChanged = pkg != topPkg_ && !topPkg_.empty();
    topPid_ = best;
    topPkg_ = pkg;
    LOGI("app: top-app -> %s (pid %d, adj %d)%s", pkg.c_str(), best, bestAdj, second ? " [recheck]" : "");
    if (pkgChanged && screenOn_ && now - lastLaunch_ >= cfg_.launchSlackMs) {
        launchActive_ = true;
        launchStart_ = now;
        launchUntil_ = now + cfg_.launchMaxMs;
        lowLoadSince_ = -1;
        lastLaunch_ = now;
        LOGD("hint: app switch -> launch boost");
    }
    applyMode("app switch");
    topRescanAt_[0] = now + 600;
    topRescanAt_[1] = now + 2500;
    if (cfg_.schedEnable) {
        placer_.scanTop(topPids_);
        lastTopScan_ = now;
    }
    refresh(now, true);
}

void Daemon::onTopAppChanged(int64_t now) {
    if (topPendingAt_ < 0) topPendingAt_ = now + 40;  // debounce burst of writes
    if (!screenOn_) nextScreenPoll_ = now;            // keyguard/app activity: maybe waking up
}

void Daemon::setScreen(bool on, int64_t now) {
    if (on == screenOn_) return;
    screenOn_ = on;
    LOGI("screen: %s", on ? "on" : "off");
    if (on) {
        // wake-up / unlock animation: short launch-style burst
        launchActive_ = true;
        launchStart_ = now;
        launchUntil_ = now + cfg_.launchMaxMs;
        lowLoadSince_ = -1;
        lastLaunch_ = now;
        nextPinnedScan_ = now + 3000;
    } else {
        fingerDown_ = tapActive_ = flingActive_ = launchActive_ = heavyActive_ = false;
        lingerUntil_ = 0;
    }
    applyMode(on ? "screen on" : "screen off");
    refresh(now, true);
}

void Daemon::pollScreen(int64_t now) {
    nextScreenPoll_ = now + cfg_.screenPollMs;
    if (blPath_.empty()) return;
    long long b = readLLHot(blPath_, -1);
    if (b < 0) return;
    if (b > 0) {
        screenOffSince_ = -1;
        setScreen(true, now);
    } else if (screenOn_) {
        if (screenOffSince_ < 0) screenOffSince_ = now;
        if (now - screenOffSince_ >= cfg_.screenOffDelayMs) setScreen(false, now);
        else nextScreenPoll_ = std::min(nextScreenPoll_, now + 300);
    }
}

// ---------------------------------------------------------------------------

static std::vector<std::pair<long, long long>> readUidTis(const std::string& dir);
std::vector<std::pair<long, long long>> Daemon::readTis(const std::string& dir) {
    std::vector<std::pair<long, long long>> v;
    std::string t;
    if (!readFile(dir + "/stats/time_in_state", t)) return readUidTis(dir);
    for (auto& ln : split(t, "\n")) {
        auto f = split(ln);
        if (f.size() >= 2) v.push_back({atol(f[0].c_str()), atoll(f[1].c_str())});
    }
    return v;
}

// v0.2.1: kernels without cpufreq stats (pstar) -> sum busy time per freq from
// /proc/uid_time_in_state. Header lists every policy's OPPs in order; a drop in
// frequency starts the next policy. Values are busy ticks, not residency.
static std::vector<std::pair<long, long long>> readUidTis(const std::string& dir) {
    std::vector<std::pair<long, long long>> v;
    std::string t;
    if (!readFile(PROC("/proc/uid_time_in_state"), t, 1 << 20)) return v;
    auto lines = split(t, "\n");
    if (lines.empty()) return v;
    auto hdr = split(lines[0]);
    std::vector<int> seg;
    std::vector<long> fr;
    int sg = 0;
    for (size_t i = 1; i < hdr.size(); i++) {
        long f = atol(hdr[i].c_str());
        if (!fr.empty() && f < fr.back()) sg++;
        fr.push_back(f);
        seg.push_back(sg);
    }
    // which segment is this policy? match its cpuinfo_min_freq/first OPP order
    std::string pn = dir.substr(dir.rfind('/') + 1);
    int want = -1;
    {
        static const char* order[] = {"policy0", "policy4", "policy7"};
        for (int i = 0; i < 3; i++)
            if (pn == order[i]) want = i;
    }
    if (want < 0) return v;
    std::vector<long long> sum(fr.size(), 0);
    for (size_t l = 1; l < lines.size(); l++) {
        auto f = split(lines[l]);
        for (size_t i = 1; i < f.size() && i - 1 < sum.size(); i++) sum[i - 1] += atoll(f[i].c_str());
    }
    for (size_t i = 0; i < fr.size(); i++)
        if (seg[i] == want) v.push_back({fr[i], sum[i]});
    return v;
}

static long long readSelfTicks() {
    std::string st;
    if (!readFile("/proc/self/stat", st)) return 0;
    size_t r = st.rfind(')');
    if (r == std::string::npos) return 0;
    auto f = split(st.substr(r + 2));
    if (f.size() < 13) return 0;
    return atoll(f[11].c_str()) + atoll(f[12].c_str());  // utime + stime
}

void Daemon::statsTick(int64_t now) {
    auto& C = clusters_;
    if (!statsSince_) {
        statsSince_ = now;
        lastStateAt_ = now;
        nextStats_ = now + UO_STATS_MS;
        nextOvCheck_ = now + 5000;
        tis_.clear();
        for (auto& c : C) tis_.push_back(readTis(c.dir));
        selfTicks_ = readSelfTicks();
        return;
    }
    // external writers: perfhal raising min, thermal lowering max (screen on only)
    if (now >= nextOvCheck_) {
        nextOvCheck_ = now + 5000;
        if (screenOn_) {
            for (auto& c : C) {
                long mn = readLL(c.dir + "/scaling_min_freq", -1), mx = readLL(c.dir + "/scaling_max_freq", -1);
                bool om = mn > 0 && c.wMin > 0 && mn != c.wMin, oM = mx > 0 && c.wMax > 0 && mx < c.wMax;
                if (om) ovMin_++;
                if (oM) ovMax_++;
                if ((om || oM) && now - lastOvLog_ > 60000) {
                    lastOvLog_ = now;
                    LOGI("extern: policy%d min %ld(ours %ld) max %ld(ours %ld) — %s", c.id, mn / 1000, c.wMin / 1000, mx / 1000,
                         c.wMax / 1000, om ? "min raised by another writer (perfhal?)" : "max capped (thermal?)");
                }
            }
        }
    }
    if (now < nextStats_) return;
    nextStats_ = now + UO_STATS_MS;
    stMs_[state_] += now - lastStateAt_;
    lastStateAt_ = now;
    int64_t span = now - statsSince_;
    char buf[512];
    int o = 0;
    for (int s = 0; s < S_COUNT; s++)
        if (stMs_[s] > 0) o += snprintf(buf + o, sizeof(buf) - o, " %s=%.0f%%", kStateNames[s], 100.0 * stMs_[s] / std::max<int64_t>(span, 1));
    long long self = readSelfTicks();
    LOGI("stats %llds: states%s | boosts=%d loops=%ld self-cpu=%.2fs extern(min=%d max=%d)", (long long)(span / 1000), buf, boosts_,
         loops_, (self - selfTicks_) / 100.0, ovMin_, ovMax_);
    o = 0;
    for (size_t i = 0; i < C.size() && i < tis_.size(); i++) {
        auto cur = readTis(C[i].dir);
        long long tot = 0;
        double fw = 0, hi = 0;
        long top = C[i].opps.back();
        for (auto& e : cur) {
            long long prev = 0;
            for (auto& q : tis_[i])
                if (q.first == e.first) prev = q.second;
            long long d = std::max(0LL, e.second - prev);
            tot += d;
            fw += (double)d * e.first;
            if (e.first >= top * 0.8) hi += d;
        }
        if (tot > 0) o += snprintf(buf + o, sizeof(buf) - o, " policy%d avg=%.0fMHz hi=%.0f%%", C[i].id, fw / tot / 1000, 100.0 * hi / tot);
        tis_[i] = cur;
    }
    if (o) LOGI("stats freq:%s", buf);
    for (auto& v : stMs_) v = 0;
    boosts_ = 0; loops_ = 0; ovMin_ = ovMax_ = 0;
    statsSince_ = now;
    selfTicks_ = self;
}

int Daemon::run() {
    startedAt_ = nowMs();
    cfgPath_ = args_.config;
    clusters_ = discoverClusters();
    if (clusters_.empty()) {
        LOGE("topology: no cpufreq policy found under %s", SYS("/sys/devices/system/cpu/cpufreq").c_str());
        return 2;
    }
    {
        std::string t;
        for (auto& c : clusters_) {
            char b[160];
            snprintf(b, sizeof(b), " policy%d{cpus=%zu opp=%ld..%ld x%zu}", c.id, c.cpus.size(), c.opps.front() / 1000,
                     c.opps.back() / 1000, c.opps.size());
            t += b;
        }
        LOGI("topology:%s", t.c_str());
    }
    std::string realCfg = realUserPath(cfgPath_);
    if (exists(realCfg)) cfgPath_ = realCfg;
    if (!loadCfg(true)) {
        if (args_.fallbackConfig.empty()) return 3;
        LOGW("config: falling back to %s", args_.fallbackConfig.c_str());
        cfgPath_ = args_.fallbackConfig;
        if (!loadCfg(true)) return 3;
    }
    curMode_ = cfg_.defaultMode;
    if (args_.check) {
        for (auto& md : cfg_.modes) {
            for (int s = 0; s < S_COUNT; s++) {
                std::string line;
                for (size_t i = 0; i < clusters_.size(); i++) {
                    auto& p = md.second.st[s];
                    line += " " + std::to_string(clusters_[i].levelOf(p.floor, i) / 1000) + "-" +
                            std::to_string(clusters_[i].levelOf(p.ceil, i) / 1000);
                }
                printf("%-12s %-10s sample=%3dms margin=%.2f+%.2f%s\n", md.first.c_str(), kStateNames[s], md.second.st[s].sampleMs,
                       md.second.st[s].margin, md.second.st[s].lowLoadMargin, line.c_str());
            }
        }
        printf("config OK: %zu modes, %zu rules\n", cfg_.modes.size(), cfg_.rules.size());
        return 0;
    }

    mkdirs(args_.stateDir);
    fs_.init(args_.stateDir + "/snapshot.txt");
    fc_.cl = &clusters_;
    fc_.fs = &fs_;
    // snapshot everything we may touch
    for (auto& c : clusters_) {
        fs_.remember(c.dir + "/scaling_max_freq");
        fs_.remember(c.dir + "/scaling_min_freq");
    }
    for (auto* l : {&cfg_.cpusetOn, &cfg_.cpusetOff})
        for (auto& kv : *l) fs_.remember(DEV("/dev/cpuset/" + kv.first + "/cpus"));
    for (auto& kv : cfg_.kernelKnobs) {
        std::string p = startsWith(kv.first, "/proc/") ? PROC(kv.first) : SYS(kv.first);
        if (!exists(p)) continue;
        fs_.write(p, kv.second);
    }
    fs_.persist();

    // self placement: little cores, timer slack (batch wakeups)
    if (!cfg_.selfCpus.empty() && !args_.noSched) {
        uint64_t m = parseCpuList(cfg_.selfCpus);
        cpu_set_t cs;
        CPU_ZERO(&cs);
        for (int i = 0; i < 64; i++)
            if (m & (1ULL << i)) CPU_SET(i, &cs);
        sched_setaffinity(0, sizeof(cs), &cs);
    }
    prctl(PR_SET_TIMERSLACK, 1000000UL, 0, 0, 0);

    // screen node
    for (auto& p : cfg_.backlightPaths)
        if (exists(SYS(p))) {
            blPath_ = SYS(p);
            break;
        }
    if (blPath_.empty()) LOGW("screen: no backlight node found, assuming screen always on");
    else LOGI("screen: watching %s", blPath_.c_str());

    placer_.dry = args_.noSched;
    placer_.probe();

    ep_ = epoll_create1(EPOLL_CLOEXEC);
    ino_ = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    sigset_t ss;
    sigemptyset(&ss);
    sigaddset(&ss, SIGTERM);
    sigaddset(&ss, SIGINT);
    sigaddset(&ss, SIGHUP);
    sigprocmask(SIG_BLOCK, &ss, nullptr);
    sfd_ = signalfd(-1, &ss, SFD_NONBLOCK | SFD_CLOEXEC);
    auto add = [&](int fd, uint64_t tag) {
        epoll_event ev{};
        ev.events = EPOLLIN;
        ev.data.u64 = tag;
        epoll_ctl(ep_, EPOLL_CTL_ADD, fd, &ev);
    };
    add(ino_, 1);
    add(sfd_, 2);

    wdTopProcs_ = inotify_add_watch(ino_, DEV("/dev/cpuset/top-app/cgroup.procs").c_str(), IN_MODIFY);
    wdTopTasks_ = inotify_add_watch(ino_, DEV("/dev/cpuset/top-app/tasks").c_str(), IN_MODIFY);
    if (wdTopProcs_ < 0 && wdTopTasks_ < 0) LOGW("app: cannot watch top-app cpuset (%s), app switch detection off", strerror(errno));
    userReal_ = realUserPath(cfg_.userDir);
    mkdirs(userReal_);
    wdUser_ = inotify_add_watch(ino_, userReal_.c_str(), IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE);
    std::string cfgDir = cfgPath_.substr(0, cfgPath_.rfind('/'));
    if (cfgDir != userReal_) wdCfgDir_ = inotify_add_watch(ino_, cfgDir.c_str(), IN_CLOSE_WRITE | IN_MOVED_TO);
    if (args_.inputDevice.empty()) wdInput_ = inotify_add_watch(ino_, DEV("/dev/input").c_str(), IN_CREATE);

    if (cfg_.inputEnable) touch_.open(args_.inputDevice);
    for (size_t i = 0; i < touch_.devs.size(); i++) add(touch_.devs[i].fd, 100 + i);

    findSf();
    reloadModeFiles();
    mtMode_ = mtimeNs(realUserPath(cfg_.modeFile));
    mtPerapp_ = mtimeNs(realUserPath(cfg_.perappFile));
    mtCfg_ = mtimeNs(cfgPath_);
    int64_t now = nowMs();
    pollScreen(now);
    evaluateTopApp(now, false);
    applyMode("startup");
    applyCpusets();
    if (cfg_.schedEnable) {
        placer_.setScene(SC_IDLE);
        placer_.scanPinned();
        placer_.scanTop(topPids_);
    }
    nextPinnedScan_ = now + 120000;
    state_ = resolve(now);
    refresh(now, true);
    LOGI("uperf-open %s started: mode=%s state=%s", kVersion, curMode_.c_str(), kStateNames[state_]);

    epoll_event evs[16];
    while (!g_stop) {
        now = nowMs();
        int64_t next = std::min({nextSample_, nextScreenPoll_, nextFileCheck_, nextPinnedScan_});
        if (screenOn_ && nextOvCheck_ > 0) next = std::min(next, std::max(nextOvCheck_, now + 1000));
        if (topPendingAt_ >= 0) next = std::min(next, topPendingAt_);
        if (topSecondAt_ >= 0) next = std::min(next, topSecondAt_);
        for (auto t : topRescanAt_)
            if (t >= 0) next = std::min(next, t);
        if (args_.runFor > 0) next = std::min<int64_t>(next, startedAt_ + args_.runFor * 1000LL);
        int timeout = (int)std::max<int64_t>(0, std::min<int64_t>(next - now, 60000));
        // v0.2.2: while a finger is dragging, let move frames pile up in the evdev
        // buffer and read them in one go (kernel timestamps keep velocity exact)
        if (fingerDown_ && moved_ && lastTouchWake_ > 0 && timeout > 0) {
            int64_t gap = now - lastTouchWake_;
            if (gap >= 0 && gap < 16) {
                int w = (int)std::min<int64_t>(16 - gap, timeout);
                usleep(w * 1000);
                timeout = std::max(0, timeout - w);
            }
        }
        int n = epoll_wait(ep_, evs, 16, timeout);
        now = nowMs();
        for (int i = 0; i < n; i++) {
            uint64_t tag = evs[i].data.u64;
            if (tag == 2) {
                signalfd_siginfo si;
                while (read(sfd_, &si, sizeof(si)) == sizeof(si)) {
                    if (si.ssi_signo == SIGHUP) {
                        LOGI("signal: SIGHUP -> reload");
                        mtCfg_ = -1;
                        nextFileCheck_ = now;
                    } else {
                        LOGI("signal: %d -> stop", si.ssi_signo);
                        g_stop = 1;
                    }
                }
            } else if (tag == 1) {
                alignas(inotify_event) char buf[4096];
                ssize_t r;
                bool user = false, input = false;
                while ((r = read(ino_, buf, sizeof(buf))) > 0) {
                    for (char* p = buf; p < buf + r;) {
                        auto* ie = (inotify_event*)p;
                        if (ie->wd == wdTopProcs_ || ie->wd == wdTopTasks_) onTopAppChanged(now);
                        else if ((ie->wd == wdUser_ || ie->wd == wdCfgDir_) && ie->len > 0 && isWatchedName(ie->name)) user = true;
                        else if (ie->wd == wdInput_) input = true;
                        p += sizeof(inotify_event) + ie->len;
                    }
                }
                if (user) {
                    nextFileCheck_ = now + 50;  // let the writer finish
                    forceUserReload_ = true;    // FUSE/attr caches can hide mtime changes
                }
                if (input && cfg_.inputEnable) {
                    usleep(200000);
                    touch_.open("");
                    for (size_t k = 0; k < touch_.devs.size(); k++) add(touch_.devs[k].fd, 100 + k);
                }
            } else if (tag >= 100 && tag - 100 < touch_.devs.size()) {
                if (evs[i].events & (EPOLLHUP | EPOLLERR)) {
                    auto& d = touch_.devs[tag - 100];
                    LOGW("input: %s hung up, removed", d.path.c_str());
                    epoll_ctl(ep_, EPOLL_CTL_DEL, d.fd, nullptr);
                    continue;
                }
                std::vector<TouchEvent> out;
                lastTouchWake_ = now;
                touch_.read(touch_.devs[tag - 100], now, out);
                for (auto& e : out) onTouch(e, now);
            }
        }
        now = nowMs();
        if (topPendingAt_ >= 0 && now >= topPendingAt_) {
            topPendingAt_ = -1;
            topSecondAt_ = now + 400;
            evaluateTopApp(now, false);
        }
        if (topSecondAt_ >= 0 && now >= topSecondAt_) {
            topSecondAt_ = -1;
            evaluateTopApp(now, true);
        }
        for (auto& t : topRescanAt_)
            if (t >= 0 && now >= t) {
                t = -1;
                if (cfg_.schedEnable && screenOn_) {
                    placer_.scanTop(topPids_);
                    lastTopScan_ = now;
                }
            }
        if (now >= nextPinnedScan_) {
            nextPinnedScan_ = now + 300000;
            if (cfg_.schedEnable && screenOn_) placer_.scanPinned();
        }
        if (now >= nextScreenPoll_) pollScreen(now);
        if (now >= nextFileCheck_) checkUserFiles(now);
        refresh(now, false);
        loops_++;
        statsTick(now);
        fs_.persist();
        if (args_.runFor > 0 && now - startedAt_ >= args_.runFor * 1000LL) {
            LOGI("run-for elapsed");
            break;
        }
    }

    LOGI("stopping: restoring original values");
    if (cfg_.schedEnable) placer_.resetAll();
    fs_.restore(cfg_.restoreMaxToCpuinfo);
    return 0;
}

// ============================================================================
static void usage() {
    printf(
        "uperf-open %s — open-source userspace perf controller (GPL-3.0)\n"
        "usage: uperf-open [options]\n"
        "  -c, --config PATH       JSON config (default /sdcard/Android/yc/uperf-open/uperf-open.json)\n"
        "  -o, --log PATH          log file (default <userDir>/log.txt)\n"
        "  --state-dir DIR         snapshot dir (default /data/adb/uperf_open)\n"
        "  --fallback-config PATH  config used when the user config fails to parse\n"
        "  --sysfs-root DIR        prefix for /sys  (testing)\n"
        "  --proc-root DIR         prefix for /proc (testing)\n"
        "  --dev-root DIR          prefix for /dev  (testing)\n"
        "  --input-device PATH     use this evdev/fifo instead of auto-detect (testing)\n"
        "  --home-package PKG      launcher package for /HOME_PACKAGE/\n"
        "  --no-sched              do not call sched_setaffinity/setpriority (testing)\n"
        "  --log-level LV          debug|info|warn|error (overrides config)\n"
        "  --stderr                also log to stderr\n"
        "  --utc-offset +HHMM      timezone offset for log timestamps\n"
        "  --run-for SEC           exit (and restore) after SEC seconds\n"
        "  --check                 parse config, print resolved table, exit\n"
        "  --restore               restore values from the snapshot file and exit\n",
        kVersion);
}

int main(int argc, char** argv) {
    Args a;
    std::string sys, proc, dev;
    for (int i = 1; i < argc; i++) {
        std::string k = argv[i];
        auto val = [&]() -> std::string {
            if (i + 1 >= argc) {
                fprintf(stderr, "missing value for %s\n", k.c_str());
                exit(1);
            }
            return argv[++i];
        };
        if (k == "-c" || k == "--config") a.config = val();
        else if (k == "-o" || k == "--log") a.logFile = val();
        else if (k == "--state-dir") a.stateDir = val();
        else if (k == "--fallback-config") a.fallbackConfig = val();
        else if (k == "--sysfs-root") sys = val();
        else if (k == "--proc-root") proc = val();
        else if (k == "--dev-root") dev = val();
        else if (k == "--input-device") a.inputDevice = val();
        else if (k == "--home-package") a.homePackage = val();
        else if (k == "--no-sched") a.noSched = true;
        else if (k == "--log-level") a.logLevelOverride = parseLogLevel(val());
        else if (k == "--stderr") a.logStderr = true;
        else if (k == "--utc-offset") {
            std::string v = val();  // e.g. +0800
            int sign = v[0] == '-' ? -1 : 1;
            std::string d = (v[0] == '+' || v[0] == '-') ? v.substr(1) : v;
            int hh = atoi(d.substr(0, 2).c_str()), mm = d.size() >= 4 ? atoi(d.substr(2, 2).c_str()) : 0;
            g_log.setUtcOffset(sign * (hh * 3600 + mm * 60));
        }
        else if (k == "--run-for") a.runFor = atoi(val().c_str());
        else if (k == "--check") a.check = true;
        else if (k == "--restore") a.restore = true;
        else if (k == "-h" || k == "--help") { usage(); return 0; }
        else if (k == "-v" || k == "--version") { printf("%s\n", kVersion); return 0; }
        else if (!startsWith(k, "-")) a.config = k;  // uperf-style positional config
        else { usage(); return 1; }
    }
    auto strip = [](std::string s) {
        while (s.size() > 1 && s.back() == '/') s.pop_back();
        return s;
    };
    g_roots.sys = strip(sys);
    g_roots.proc = strip(proc);
    g_roots.dev = strip(dev);
    g_log.setStderr(a.logStderr || a.check);
    if (a.logLevelOverride >= 0) g_log.setLevel(a.logLevelOverride);
    if (a.restore) {
        bool ok = Sysfs::restoreFromFile(a.stateDir + "/snapshot.txt", true);
        fprintf(stderr, ok ? "restored\n" : "no snapshot\n");
        return ok ? 0 : 1;
    }
    if (!a.check) {
        std::string lf = a.logFile;
        if (lf.empty()) {
            std::string d = a.config.substr(0, a.config.rfind('/'));
            lf = d + "/log.txt";
        }
        g_log.setFile(lf);
    }
    signal(SIGPIPE, SIG_IGN);
    Daemon d(a);
    return d.run();
}

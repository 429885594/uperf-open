// SPDX-License-Identifier: GPL-3.0-or-later
// uperf-open: configuration model + loader.
// Schema is intentionally close to yc9559/uperf v3 (powerModel, presets with
// "*" + per-hint overrides, sched affinity/prio classes, regex rule table).
#pragma once
#include <array>
#include <map>
#include <regex>
#include <string>
#include <vector>

#include "json.hpp"
#include "util.hpp"

namespace uo {

enum State { S_SCREENOFF = 0, S_IDLE, S_TOUCH, S_TAP, S_SWIPE, S_FLING, S_LAUNCH, S_HEAVY, S_COUNT };
static const char* const kStateNames[S_COUNT] = {"screenoff", "idle", "touch", "tap", "swipe", "fling", "launch", "heavy"};
// a state inherits its parent's preset entry first, then applies its own
static const int kStateParent[S_COUNT] = {-1, -1, -1, -1, -1, S_SWIPE, -1, S_LAUNCH};

enum Scene { SC_IDLE = 0, SC_TOUCH, SC_BOOST, SC_COUNT };
static const char* const kSceneNames[SC_COUNT] = {"idle", "touch", "boost"};

struct ClusterModel {
    double efficiency = 100;   // relative perf per GHz (A53@1GHz = 100)
    double typicalPower = 1;   // W per fully busy core at typicalFreq
    double typicalFreq = 2.0;  // GHz
    double sweetFreq = 1.5;    // GHz, best perf/W knee
    double plainFreq = 1.0;    // GHz
    double freeFreq = 0.5;     // GHz, "almost free" power
};

struct LevelSpec {
    std::string name;  // min free plain sweet typical max ; empty -> ghz
    double ghz = -1;
};

struct StateParams {
    int sampleMs = 40;
    double margin = 0.2;         // headroom at high load
    double lowLoadMargin = 0.2;  // extra headroom added linearly as load -> 0
    int downDelayMs = 100;       // hold the cap this long before lowering (uperf latencyTime)
    std::vector<LevelSpec> floor{{"min", -1}};
    std::vector<LevelSpec> ceil{{"max", -1}};
    std::vector<LevelSpec> capMin{{"free", -1}};  // the cap never drops below this (cheap headroom)
    double slowLimitPower = 3;     // W, sustained CPU power budget (estimated)
    double fastLimitPower = 6;     // W, allowed while burst bucket has energy
    double fastLimitCapacity = 5;  // J, burst bucket size
    double recoverScale = 0.3;     // bucket refill = (slow - P) * scale
    bool limitEfficiency = false;  // cap at sweetFreq unless saturated for sustainMs
    int sustainMs = 1000;
    double burst = 0;  // 0..1: raise floor toward sweetFreq by this fraction
    int scene = SC_IDLE;
};

struct Mode {
    std::string name;
    std::array<StateParams, S_COUNT> st;
};

struct ThreadRule {
    std::string k;
    bool mainThread = false;
    bool matchAll = false;
    std::regex re;
    int ac = -1, pc = -1;  // class indices (-1 = auto/untouched)
};

struct ProcRule {
    std::string name, regexSrc;
    std::regex re;
    bool pinned = false;
    std::vector<ThreadRule> rules;
};

struct AffClass {
    std::string name;
    std::array<std::string, SC_COUNT> mask;  // cpumask name per scene, "" = untouched
};
struct PrioClass {
    std::string name;
    std::array<int, SC_COUNT> prio{{0, 0, 0}};      // 100..139 = nice+120, 0 = untouched
    std::array<int, SC_COUNT> uclampMin{{-1, -1, -1}};  // 0..1024, -1 untouched
};

struct Config {
    std::string name = "unnamed", author;
    int logLevel = LV_INFO;
    // user files
    std::string userDir = "/sdcard/Android/yc/uperf-open";
    std::string modeFile, perappFile;
    // screen
    std::vector<std::string> backlightPaths{"/sys/class/backlight/panel0-backlight/brightness",
                                            "/sys/class/leds/lcd-backlight/brightness",
                                            "/sys/class/backlight/panel1-backlight/brightness"};
    int screenPollMs = 500;
    int screenOffDelayMs = 1500;
    // input
    bool inputEnable = true;
    double swipeThd = 0.03;
    int holdEnterMs = 800;
    int displayW = 1080, displayH = 2520;
    double densityDpi = 440;
    // timings (ms)
    int tapBoostMs = 150, tapReleaseMs = 300, tapMaxMs = 1500, touchLingerMs = 1000;
    int flingMinMs = 300, flingMaxMs = 3000;
    int launchMinMs = 300, launchMaxMs = 1500, launchIdleExitMs = 150, launchSlackMs = 500;
    int heavyMaxMs = 1500, burstSlackMs = 3000;
    double heavyLoad = 1200, idleLoad = 700;
    // render tracking
    bool sfEnable = true;
    int renderIdleMs = 200, renderRestartMs = 700;
    double renderActiveUs = 300;
    // cpu
    std::vector<ClusterModel> model;
    bool restoreMaxToCpuinfo = true;
    bool reassertIdle = true;
    std::string selfCpus = "0-3";
    // sysfs
    std::vector<std::pair<std::string, std::string>> cpusetOn, cpusetOff;  // group, cpus
    std::vector<std::pair<std::string, std::string>> kernelKnobs;         // path, value (written once)
    // sched
    bool schedEnable = true;
    std::map<std::string, uint64_t> cpumask;
    std::vector<AffClass> aff;
    std::vector<PrioClass> prio;
    std::vector<ProcRule> rules;
    std::string homePackage;
    // modes
    std::map<std::string, Mode> modes;
    std::string defaultMode = "balance";
    std::string screenOffMode = "powersave";

    int affIndex(const std::string& n) const {
        for (size_t i = 0; i < aff.size(); i++)
            if (aff[i].name == n) return (int)i;
        return -1;
    }
    int prioIndex(const std::string& n) const {
        for (size_t i = 0; i < prio.size(); i++)
            if (prio[i].name == n) return (int)i;
        return -1;
    }
};

// ---------------------------------------------------------------------------
inline std::vector<LevelSpec> parseLevels(const json::Value& v) {
    std::vector<LevelSpec> r;
    auto one = [](const json::Value& x) {
        LevelSpec l;
        if (x.isString()) l.name = x.s;
        else l.ghz = x.num(-1);
        return l;
    };
    if (v.isArray())
        for (auto& x : v.a) r.push_back(one(x));
    else if (!v.isNull())
        r.push_back(one(v));
    return r;
}

inline void applyParams(StateParams& p, const json::Value& obj) {
    if (!obj.isObject()) return;
    for (auto& kv : obj.o) {
        std::string k = kv.first;
        if (startsWith(k, "cpu.")) k = k.substr(4);
        if (startsWith(k, "sched.")) k = k.substr(6);
        const json::Value& v = kv.second;
        if (k == "sampleMs") p.sampleMs = (int)v.num(p.sampleMs);
        else if (k == "margin") p.margin = v.num(p.margin);
        else if (k == "lowLoadMargin") p.lowLoadMargin = v.num(p.lowLoadMargin);
        else if (k == "downDelayMs") p.downDelayMs = (int)v.num(p.downDelayMs);
        else if (k == "floor") p.floor = parseLevels(v);
        else if (k == "ceil") p.ceil = parseLevels(v);
        else if (k == "capMin") p.capMin = parseLevels(v);
        else if (k == "slowLimitPower") p.slowLimitPower = v.num(p.slowLimitPower);
        else if (k == "fastLimitPower") p.fastLimitPower = v.num(p.fastLimitPower);
        else if (k == "fastLimitCapacity") p.fastLimitCapacity = v.num(p.fastLimitCapacity);
        else if (k == "fastLimitRecoverScale" || k == "recoverScale") p.recoverScale = v.num(p.recoverScale);
        else if (k == "limitEfficiency") p.limitEfficiency = v.boolean(p.limitEfficiency);
        else if (k == "sustainMs") p.sustainMs = (int)v.num(p.sustainMs);
        else if (k == "burst") p.burst = v.num(p.burst);
        else if (k == "scene") {
            for (int i = 0; i < SC_COUNT; i++)
                if (v.str() == kSceneNames[i]) p.scene = i;
        } else {
            LOGW("config: unknown preset key '%s' ignored", kv.first.c_str());
        }
    }
}

inline int parseLogLevel(const std::string& s) {
    if (s == "debug" || s == "DEBUG" || s == "verbose") return LV_DEBUG;
    if (s == "warn" || s == "WARN" || s == "warning") return LV_WARN;
    if (s == "error" || s == "ERROR") return LV_ERROR;
    return LV_INFO;
}

inline std::string escapeRegex(const std::string& s) {
    std::string r;
    for (char c : s) {
        if (strchr(".^$|()[]{}*+?\\", c)) r += '\\';
        r += c;
    }
    return r;
}

// throws std::exception on error
inline Config loadConfig(const std::string& text, const std::string& homePackage) {
    json::Value root = json::parse(text);
    Config c;
    c.homePackage = homePackage;
    const auto& meta = root["meta"];
    c.name = meta["name"].str(c.name);
    c.author = meta["author"].str("");

    const auto& m = root["modules"];
    // --- switcher / files
    const auto& sw = m["switcher"];
    c.userDir = sw["userDir"].str(c.userDir);
    c.modeFile = sw["switchInode"].str(c.userDir + "/cur_powermode.txt");
    c.perappFile = sw["perapp"].str(c.userDir + "/perapp_powermode.txt");
    c.defaultMode = sw["defaultMode"].str(c.defaultMode);
    c.screenOffMode = sw["screenOffMode"].str(c.screenOffMode);
    const auto& hd = sw["timing"];
    auto ms = [&](const char* k, int& dst) {
        if (hd.get(k)) dst = (int)hd[k].num(dst);
    };
    ms("tapBoostMs", c.tapBoostMs);
    ms("tapReleaseMs", c.tapReleaseMs);
    ms("tapMaxMs", c.tapMaxMs);
    ms("touchLingerMs", c.touchLingerMs);
    ms("flingMinMs", c.flingMinMs);
    ms("flingMaxMs", c.flingMaxMs);
    ms("launchMinMs", c.launchMinMs);
    ms("launchMaxMs", c.launchMaxMs);
    ms("launchIdleExitMs", c.launchIdleExitMs);
    ms("launchSlackMs", c.launchSlackMs);
    ms("heavyMaxMs", c.heavyMaxMs);
    ms("burstSlackMs", c.burstSlackMs);
    if (hd.get("heavyLoad")) c.heavyLoad = hd["heavyLoad"].num(c.heavyLoad);
    if (hd.get("idleLoad")) c.idleLoad = hd["idleLoad"].num(c.idleLoad);

    c.logLevel = parseLogLevel(m["log"]["level"].str("info"));

    const auto& sc = m["screen"];
    if (sc["backlight"].isArray()) {
        c.backlightPaths.clear();
        for (auto& x : sc["backlight"].a) c.backlightPaths.push_back(x.str());
    }
    c.screenPollMs = (int)sc["pollMs"].num(c.screenPollMs);
    c.screenOffDelayMs = (int)sc["offDelayMs"].num(c.screenOffDelayMs);

    const auto& in = m["input"];
    c.inputEnable = in["enable"].boolean(true);
    c.swipeThd = in["swipeThd"].num(c.swipeThd);
    c.holdEnterMs = (int)in["holdEnterMs"].num(c.holdEnterMs);
    c.displayW = (int)in["displayWidth"].num(c.displayW);
    c.displayH = (int)in["displayHeight"].num(c.displayH);
    c.densityDpi = in["densityDpi"].num(c.densityDpi);

    const auto& sf = m["render"];
    c.sfEnable = sf["enable"].boolean(true);
    c.renderIdleMs = (int)sf["renderIdleMs"].num(c.renderIdleMs);
    c.renderRestartMs = (int)sf["renderRestartMs"].num(c.renderRestartMs);
    c.renderActiveUs = sf["renderActiveUs"].num(c.renderActiveUs);

    const auto& cpu = m["cpu"];
    for (auto& x : cpu["powerModel"].a) {
        ClusterModel cm;
        cm.efficiency = x["efficiency"].num(cm.efficiency);
        cm.typicalPower = x["typicalPower"].num(cm.typicalPower);
        cm.typicalFreq = x["typicalFreq"].num(cm.typicalFreq);
        cm.sweetFreq = x["sweetFreq"].num(cm.sweetFreq);
        cm.plainFreq = x["plainFreq"].num(cm.plainFreq);
        cm.freeFreq = x["freeFreq"].num(cm.freeFreq);
        c.model.push_back(cm);
    }
    c.restoreMaxToCpuinfo = cpu["restoreMaxToCpuinfo"].boolean(true);
    c.reassertIdle = cpu["reassertIdle"].boolean(true);
    c.selfCpus = cpu["selfCpus"].str(c.selfCpus);

    const auto& sy = m["sysfs"];
    for (auto& kv : sy["cpusetOn"].o) c.cpusetOn.emplace_back(kv.first, kv.second.str());
    for (auto& kv : sy["cpusetOff"].o) c.cpusetOff.emplace_back(kv.first, kv.second.str());
    for (auto& kv : sy["kernelKnobs"].o) c.kernelKnobs.emplace_back(kv.first, kv.second.str());

    // --- sched
    const auto& sd = m["sched"];
    c.schedEnable = sd["enable"].boolean(true);
    for (auto& kv : sd["cpumask"].o) {
        uint64_t mask = 0;
        if (kv.second.isArray())
            for (auto& x : kv.second.a) mask |= 1ULL << (int)x.num();
        else
            mask = parseCpuList(kv.second.str());
        c.cpumask[kv.first] = mask;
    }
    for (auto& kv : sd["affinity"].o) {
        AffClass a;
        a.name = kv.first;
        for (int s = 0; s < SC_COUNT; s++) a.mask[s] = kv.second[kSceneNames[s]].str("");
        for (int s = 0; s < SC_COUNT; s++)
            if (!a.mask[s].empty() && !c.cpumask.count(a.mask[s]))
                throw std::runtime_error("affinity class " + a.name + " uses unknown cpumask " + a.mask[s]);
        c.aff.push_back(a);
    }
    for (auto& kv : sd["prio"].o) {
        PrioClass p;
        p.name = kv.first;
        for (int s = 0; s < SC_COUNT; s++) p.prio[s] = (int)kv.second[kSceneNames[s]].num(0);
        c.prio.push_back(p);
    }
    for (auto& kv : sd["uclampMin"].o) {
        int idx = c.prioIndex(kv.first);
        if (idx < 0) {
            PrioClass p;
            p.name = kv.first;
            c.prio.push_back(p);
            idx = (int)c.prio.size() - 1;
        }
        for (int s = 0; s < SC_COUNT; s++) c.prio[idx].uclampMin[s] = (int)kv.second[kSceneNames[s]].num(-1);
    }
    std::string home = homePackage.empty() ? "com.motorola.launcher3|com.android.launcher3" : escapeRegex(homePackage);
    for (auto& pr : sd["rules"].a) {
        ProcRule r;
        r.name = pr["name"].str("?");
        r.regexSrc = pr["regex"].str(".");
        std::string src = r.regexSrc;
        auto pos = src.find("/HOME_PACKAGE/");
        if (pos != std::string::npos) src.replace(pos, 14, "^(" + home + ")$");
        r.re = std::regex(src, std::regex::ECMAScript | std::regex::optimize);
        r.pinned = pr["pinned"].boolean(false);
        for (auto& tr : pr["rules"].a) {
            ThreadRule t;
            t.k = tr["k"].str(".");
            if (t.k == "/MAIN_THREAD/") t.mainThread = true;
            else if (t.k == ".") t.matchAll = true;
            else t.re = std::regex(t.k, std::regex::ECMAScript | std::regex::optimize);
            std::string ac = tr["ac"].str("auto"), pc = tr["pc"].str("auto");
            t.ac = c.affIndex(ac);
            t.pc = c.prioIndex(pc);
            if (t.ac < 0 && ac != "auto") throw std::runtime_error("rule " + r.name + ": unknown affinity class " + ac);
            if (t.pc < 0 && pc != "auto") throw std::runtime_error("rule " + r.name + ": unknown prio class " + pc);
            r.rules.push_back(std::move(t));
        }
        c.rules.push_back(std::move(r));
    }

    // --- presets
    StateParams base;
    applyParams(base, root["initials"]["cpu"]);
    const auto& presets = root["presets"];
    if (!presets.isObject() || presets.o.empty()) throw std::runtime_error("no presets");
    for (auto& mk : presets.o) {
        Mode md;
        md.name = mk.first;
        for (int s = 0; s < S_COUNT; s++) {
            StateParams p = base;
            applyParams(p, mk.second["*"]);
            if (kStateParent[s] >= 0) applyParams(p, mk.second[kStateNames[kStateParent[s]]]);  // fling<-swipe, heavy<-launch
            applyParams(p, mk.second[kStateNames[s]]);
            md.st[s] = p;
        }
        c.modes[md.name] = md;
    }
    if (!c.modes.count(c.defaultMode)) c.defaultMode = c.modes.begin()->first;
    if (!c.modes.count(c.screenOffMode)) c.screenOffMode = c.defaultMode;
    if (c.model.empty()) throw std::runtime_error("cpu.powerModel is empty");
    return c;
}

}  // namespace uo

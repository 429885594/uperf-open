// SPDX-License-Identifier: GPL-3.0-or-later
// uperf-open: paths (with test roots), file io, logging, time.
#pragma once
#include <unordered_map>
#include <dirent.h>
#include <fcntl.h>
#include <stdarg.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace uo {

// ---------- roots for testing against a fake tree ----------
struct Roots {
    std::string sys, proc, dev;
};
extern Roots g_roots;
inline std::string SYS(const std::string& p) { return g_roots.sys + p; }
inline std::string PROC(const std::string& p) { return g_roots.proc + p; }
inline std::string DEV(const std::string& p) { return g_roots.dev + p; }

// ---------- time ----------
inline int64_t nowMs() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

// ---------- string helpers ----------
inline std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (unsigned char)s[a] <= ' ') a++;
    while (b > a && (unsigned char)s[b - 1] <= ' ') b--;
    return s.substr(a, b - a);
}
inline std::vector<std::string> split(const std::string& s, const char* seps = " \t\n") {
    std::vector<std::string> r;
    std::string cur;
    for (char c : s) {
        if (strchr(seps, c)) {
            if (!cur.empty()) r.push_back(cur);
            cur.clear();
        } else {
            cur += c;
        }
    }
    if (!cur.empty()) r.push_back(cur);
    return r;
}
inline bool startsWith(const std::string& s, const std::string& p) { return s.compare(0, p.size(), p) == 0; }

// ---------- file io ----------
inline bool readFile(const std::string& path, std::string& out, size_t maxLen = 1 << 20) {
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    out.clear();
    char buf[4096];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return false;
        }
        if (n == 0) break;
        out.append(buf, n);
        if (out.size() >= maxLen) break;
    }
    close(fd);
    return true;
}
// Hot-path read: keeps the fd open and re-reads from offset 0 with pread
// (sysfs/procfs regenerate on every read at offset 0). Saves open/close,
// path lookup, SELinux checks and the trailing EOF read on every sample.
// Falls back to readFile on any error; a stale fd (dead task) is dropped.
inline bool readFileHot(const std::string& path, std::string& out, size_t maxLen = 16384) {
    static std::unordered_map<std::string, int> fds;
    auto it = fds.find(path);
    int fd;
    if (it == fds.end()) {
        fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) return false;
        if (fds.size() < 64) fds.emplace(path, fd);
    } else fd = it->second;
    out.clear();
    char buf[8192];
    off_t off = 0;
    bool ok = true;
    for (;;) {
        ssize_t n = pread(fd, buf, sizeof(buf), off);
        if (n < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        out.append(buf, n);
        off += n;
        if (n < (ssize_t)sizeof(buf) || out.size() >= maxLen) break;
    }
    if (!ok || fds.find(path) == fds.end()) {
        auto f = fds.find(path);
        if (f != fds.end()) fds.erase(f);
        close(fd);
        if (!ok) return readFile(path, out, maxLen);
    }
    return true;
}
inline long long readLLHot(const std::string& path, long long def = -1) {
    std::string s;
    if (!readFileHot(path, s, 256)) return def;
    s = trim(s);
    if (s.empty()) return def;
    char* e = nullptr;
    long long v = strtoll(s.c_str(), &e, 10);
    if (e == s.c_str()) return def;
    return v;
}
inline std::string readStr(const std::string& path, const std::string& def = "") {
    std::string s;
    if (!readFile(path, s, 65536)) return def;
    return trim(s);
}
inline long long readLL(const std::string& path, long long def = -1) {
    std::string s = readStr(path);
    if (s.empty()) return def;
    char* e = nullptr;
    long long v = strtoll(s.c_str(), &e, 10);
    if (e == s.c_str()) return def;
    return v;
}
// write like `echo val > path` (single write syscall; sysfs needs that)
inline bool writeFile(const std::string& path, const std::string& val) {
    int fd = open(path.c_str(), O_WRONLY | O_CLOEXEC | O_TRUNC);
    if (fd < 0) {
        // sysfs nodes are fine with O_TRUNC failing on some kernels; retry without
        fd = open(path.c_str(), O_WRONLY | O_CLOEXEC);
        if (fd < 0) return false;
    }
    ssize_t n = write(fd, val.data(), val.size());
    int e = errno;
    close(fd);
    errno = e;
    return n == (ssize_t)val.size();
}
inline bool writeFileCreate(const std::string& path, const std::string& val) {
    int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    ssize_t n = write(fd, val.data(), val.size());
    close(fd);
    return n == (ssize_t)val.size();
}
inline bool exists(const std::string& p) { return access(p.c_str(), F_OK) == 0; }
inline bool isDir(const std::string& p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}
inline long long mtimeNs(const std::string& p) {
    struct stat st;
    if (stat(p.c_str(), &st) != 0) return -1;
    return (long long)st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec + st.st_size;
}
inline std::vector<std::string> listDir(const std::string& p) {
    std::vector<std::string> r;
    DIR* d = opendir(p.c_str());
    if (!d) return r;
    while (dirent* e = readdir(d)) {
        if (e->d_name[0] == '.') continue;
        r.push_back(e->d_name);
    }
    closedir(d);
    return r;
}
inline bool isNumeric(const char* s) {
    if (!*s) return false;
    for (; *s; s++)
        if (*s < '0' || *s > '9') return false;
    return true;
}
inline void mkdirs(const std::string& p) {
    std::string cur;
    for (size_t i = 0; i < p.size(); i++) {
        cur += p[i];
        if (p[i] == '/' && cur.size() > 1) mkdir(cur.c_str(), 0755);
    }
    mkdir(p.c_str(), 0755);
}

// cpu list "0-2,4-7" <-> bitmask
inline uint64_t parseCpuList(const std::string& s) {
    uint64_t m = 0;
    for (auto& part : split(s, ", \n")) {
        auto dash = part.find('-');
        int a, b;
        if (dash == std::string::npos) {
            a = b = atoi(part.c_str());
        } else {
            a = atoi(part.substr(0, dash).c_str());
            b = atoi(part.substr(dash + 1).c_str());
        }
        for (int i = a; i <= b && i < 64; i++)
            if (i >= 0) m |= 1ULL << i;
    }
    return m;
}

// ---------- logging ----------
enum LogLevel { LV_DEBUG = 0, LV_INFO = 1, LV_WARN = 2, LV_ERROR = 3 };
class Logger {
public:
    void setFile(const std::string& p) {
        path_ = p;
        if (fd_ >= 0) close(fd_);
        fd_ = -1;
    }
    void setLevel(int lv) { level_ = lv; }
    void setStderr(bool b) { toStderr_ = b; }
    void setMaxSize(long sz) { maxSize_ = sz; }
    void setUtcOffset(int sec) { utcOffset_ = sec; }
    int level() const { return level_; }
    void log(int lv, const char* fmt, ...) __attribute__((format(printf, 3, 4))) {
        if (lv < level_) return;
        char msg[1024];
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(msg, sizeof(msg), fmt, ap);
        va_end(ap);
        timespec rt;
        clock_gettime(CLOCK_REALTIME, &rt);
        time_t t = rt.tv_sec;
        struct tm tmv;
        if (utcOffset_ != INT32_MIN) {
            time_t lt = t + utcOffset_;
            gmtime_r(&lt, &tmv);
        } else {
            localtime_r(&t, &tmv);
        }
        static const char L[] = "DIWE";
        char line[1200];
        int n = snprintf(line, sizeof(line), "[%02d-%02d %02d:%02d:%02d.%03d][%c] %s\n", tmv.tm_mon + 1, tmv.tm_mday,
                         tmv.tm_hour, tmv.tm_min, tmv.tm_sec, (int)(rt.tv_nsec / 1000000), L[lv & 3], msg);
        if (n < 0) return;
        if (n > (int)sizeof(line)) n = sizeof(line);
        if (toStderr_) fwrite(line, 1, n, stderr);
        if (path_.empty()) return;
        rotateIfNeeded();
        if (fd_ < 0) fd_ = open(path_.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (fd_ < 0) return;
        ssize_t w = write(fd_, line, n);
        (void)w;
    }

private:
    void rotateIfNeeded() {
        if (++writes_ % 64 != 1) return;
        struct stat st;
        if (stat(path_.c_str(), &st) == 0 && st.st_size > maxSize_) {
            std::string bak = path_ + ".bak";
            rename(path_.c_str(), bak.c_str());
            if (fd_ >= 0) close(fd_);
            fd_ = -1;
        }
    }
    std::string path_;
    int level_ = LV_INFO;
    bool toStderr_ = false;
    long maxSize_ = 512 * 1024;
    unsigned writes_ = 0;
    int utcOffset_ = INT32_MIN;
    int fd_ = -1;
};
extern Logger g_log;

#define LOGD(...) ::uo::g_log.log(::uo::LV_DEBUG, __VA_ARGS__)
#define LOGI(...) ::uo::g_log.log(::uo::LV_INFO, __VA_ARGS__)
#define LOGW(...) ::uo::g_log.log(::uo::LV_WARN, __VA_ARGS__)
#define LOGE(...) ::uo::g_log.log(::uo::LV_ERROR, __VA_ARGS__)

}  // namespace uo

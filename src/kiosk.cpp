// rpi-kiosk: fullscreen touchscreen system-stats kiosk for a Raspberry Pi 5.
//
// Native GTK4 + libadwaita, written against the C API from C++17. Sized for an
// 800x480 panel under a Wayland desktop (labwc). The "Desktop" button leaves
// fullscreen and minimises the window; relaunching re-raises the instance.
//
// Data sources (no helper processes except vcgencmd for the throttle bitmap):
//   CPU        /proc/stat, cpufreq sysfs, getloadavg
//   Temp/fan   thermal_zone0, hwmon "pwmfan", vcgencmd get_throttled (every 5 s)
//   Memory     /proc/meminfo
//   Storage    statvfs on / and /boot/firmware
//   Network    /proc/net/route, getifaddrs, /proc/net/dev
//   GPU        v3d gpu_stats sysfs, debugfs bo_stats + clk_summary, CMA
//   NPU        libhailort Device::query_performance_stats on a worker thread

#include <adwaita.h>
#include <gtk/gtk.h>

#include <sys/statvfs.h>
#include <sys/types.h>
#include <arpa/inet.h>
#include <dirent.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifdef HAVE_HAILO
#include "hailo/hailort.hpp"
#endif

namespace {

constexpr const char *APP_ID = "io.github.ai_pipestream.rpi_touch_kiosk";
constexpr int HISTORY = 90;
constexpr int REFRESH_MS = 1000;
constexpr int THROTTLE_EVERY = 5;   // refreshes between vcgencmd calls
constexpr int HAILO_POLL_MS = 2000;

const char *CSS = R"css(
window { background-color: #101418; }
.kiosk-header { background-color: #161b22; padding: 2px 8px; }
.kiosk-title { font-size: 17px; font-weight: 700; color: #e6edf3; }
.kiosk-sub { font-size: 13px; color: #8b949e; }
.kiosk-clock { font-size: 20px; font-weight: 600; color: #e6edf3; font-feature-settings: "tnum"; }
.stat-card { background-color: #161b22; border-radius: 12px; padding: 8px 10px; border: 1px solid #262c36; }
.card-title { font-size: 12px; font-weight: 700; color: #8b949e; letter-spacing: 1px; }
.big-value { font-size: 30px; font-weight: 700; color: #e6edf3; font-feature-settings: "tnum"; }
.big-unit { font-size: 16px; font-weight: 500; color: #8b949e; margin-bottom: 5px; }
.mid-value { font-size: 21px; font-weight: 700; color: #e6edf3; font-feature-settings: "tnum"; }
.small-value { font-size: 13px; color: #c9d1d9; font-feature-settings: "tnum"; }
.dim { color: #8b949e; }
.warn { color: #f0b429; }
.bad { color: #ff5c5c; }
.good { color: #3fb950; }
.desktop-button { font-size: 15px; font-weight: 700; padding: 6px 16px; border-radius: 10px; }
levelbar block { min-height: 10px; border-radius: 4px; }
levelbar block.filled { background-color: #4493f8; border-color: #4493f8; }
levelbar.hot block.filled { background-color: #f0b429; border-color: #f0b429; }
levelbar.crit block.filled { background-color: #ff5c5c; border-color: #ff5c5c; }
levelbar trough { background-color: #21262d; border-color: #21262d; border-radius: 4px; }
)css";

// ---------------------------------------------------------------------------
// Small file helpers
// ---------------------------------------------------------------------------
bool read_file(const std::string &path, std::string &out) {
    std::ifstream in(path);
    if (!in) return false;
    std::stringstream ss;
    ss << in.rdbuf();
    out = ss.str();
    return true;
}

bool read_long(const std::string &path, long long &v) {
    std::string s;
    if (!read_file(path, s)) return false;
    char *end = nullptr;
    v = std::strtoll(s.c_str(), &end, 10);
    return end != s.c_str();
}

std::string trim(const std::string &s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    size_t b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

std::string find_hwmon(const std::string &name) {
    DIR *d = opendir("/sys/class/hwmon");
    if (!d) return "";
    std::string found;
    while (dirent *e = readdir(d)) {
        if (e->d_name[0] == '.') continue;
        std::string base = std::string("/sys/class/hwmon/") + e->d_name;
        std::string n;
        if (read_file(base + "/name", n) && trim(n) == name) {
            found = base;
            break;
        }
    }
    closedir(d);
    return found;
}

std::string human_bytes(double n, const char *suffix = "B") {
    static const char *units[] = {"", "K", "M", "G", "T"};
    int u = 0;
    while (std::fabs(n) >= 1024.0 && u < 4) {
        n /= 1024.0;
        ++u;
    }
    char buf[48];
    if (u == 0)
        std::snprintf(buf, sizeof buf, "%.0f %s", n, suffix);
    else
        std::snprintf(buf, sizeof buf, "%.1f %s%s", n, units[u], suffix);
    return buf;
}

std::string human_duration(double seconds) {
    long long s = (long long)seconds;
    long long days = s / 86400, hours = (s % 86400) / 3600, mins = (s % 3600) / 60;
    char buf[48];
    if (days) std::snprintf(buf, sizeof buf, "%lldd %lldh %lldm", days, hours, mins);
    else if (hours) std::snprintf(buf, sizeof buf, "%lldh %lldm", hours, mins);
    else std::snprintf(buf, sizeof buf, "%lldm", mins);
    return buf;
}

std::string fmt(const char *f, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    return buf;
}

// ---------------------------------------------------------------------------
// Rolling history for sparklines
// ---------------------------------------------------------------------------
struct History {
    std::deque<double> data;
    double fixed_max = 0;      // 0 = autoscale
    double r = 0.27, g = 0.58, b = 0.97;
    void push(double v) {
        data.push_back(v);
        while ((int)data.size() > HISTORY) data.pop_front();
    }
};

// ---------------------------------------------------------------------------
// Hailo NPU poller (worker thread, device opened once, reopened on failure)
// ---------------------------------------------------------------------------
struct HailoState {
    bool present = false;
    bool ok = false;
    std::string error;
    std::string arch, fw;
    double temp = -1;
    double nnc = -1, cpu = -1;
    long long ram_total = -1, ram_used = -1;   // KiB, as the on-module OS reports them
};

class HailoPoller {
  public:
    HailoPoller() {
        state_.present = access("/dev/hailo0", F_OK) == 0;
#ifdef HAVE_HAILO
        if (state_.present) thread_ = std::thread([this] { run(); });
#else
        if (state_.present) state_.error = "built without HailoRT";
#endif
    }
    ~HailoPoller() {
        stop_ = true;
        if (thread_.joinable()) thread_.join();
    }
    HailoState snapshot() {
        std::lock_guard<std::mutex> lk(mu_);
        return state_;
    }
    History hist;   // only touched from the main thread (via snapshot pushes)

  private:
#ifdef HAVE_HAILO
    static const char *arch_name(hailo_device_architecture_t a) {
        switch (a) {
        case HAILO_ARCH_HAILO8: return "HAILO8";
        case HAILO_ARCH_HAILO8L: return "HAILO8L";
        case HAILO_ARCH_HAILO15H: return "HAILO15H";
        case HAILO_ARCH_HAILO15L: return "HAILO15L";
        case HAILO_ARCH_HAILO15M: return "HAILO15M";
        case HAILO_ARCH_HAILO10H: return "HAILO10H";
        default: return "HAILO";
        }
    }

    void run() {
        std::unique_ptr<hailort::Device> dev;
        std::string arch, fw;
        while (!stop_) {
            HailoState s;
            s.present = true;
            if (!dev) {
                auto created = hailort::Device::create();
                if (!created) {
                    s.error = fmt("device open failed (%d)", (int)created.status());
                    publish(s);
                    sleep_interval();
                    continue;
                }
                dev = std::move(created.value());
                auto ident = dev->identify();
                if (ident) {
                    arch = arch_name(ident->device_architecture);
                    fw = fmt("%u.%u.%u", ident->fw_version.major, ident->fw_version.minor,
                             ident->fw_version.revision);
                } else {
                    arch = "HAILO";
                    fw.clear();
                }
            }
            s.arch = arch;
            s.fw = fw;
            auto temp = dev->get_chip_temperature();
            if (temp) s.temp = std::fmax(temp->ts0_temperature, temp->ts1_temperature);
            auto perf = dev->query_performance_stats();
            if (perf) {
                const auto &p = perf.value();
                if (p.nnc_utilization >= 0) s.nnc = p.nnc_utilization;
                if (p.cpu_utilization >= 0) s.cpu = p.cpu_utilization;
                if (p.ram_size_total > 0) {
                    s.ram_total = p.ram_size_total;
                    s.ram_used = std::max<long long>(p.ram_size_used, 0);
                }
            }
            if (!temp && !perf) {
                dev.reset();
                s.error = "device query failed; reopening";
            } else {
                s.ok = true;
            }
            publish(s);
            sleep_interval();
        }
    }

    void sleep_interval() {
        for (int w = 0; w < HAILO_POLL_MS && !stop_; w += 100)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
#endif
    void publish(const HailoState &s) {
        std::lock_guard<std::mutex> lk(mu_);
        state_ = s;
    }

    std::mutex mu_;
    HailoState state_;
    std::thread thread_;
    std::atomic<bool> stop_{false};
};

// ---------------------------------------------------------------------------
// System stats collector
// ---------------------------------------------------------------------------
struct Sample {
    double cpu = 0;
    std::vector<double> cores;
    double cpu_mhz = 0;
    double load[3] = {0, 0, 0};
    double temp = -1;
    long long fan_rpm = -1;
    bool throttle_known = false;
    std::vector<std::string> throttle_now, throttle_past;
    double mem_total = 0, mem_used = 0, mem_pct = 0, swap_total = 0, swap_used = 0;
    double disk_total = 0, disk_free = 0, disk_pct = 0, boot_free = -1;
    std::string iface, ip;
    double rx = 0, tx = 0;
    double uptime = 0;
    int procs = 0;
    bool gpu_known = false;
    double gpu_util = 0, gpu_render = 0, gpu_bin = 0;
    double gpu_mhz = 0;
    long long gpu_bo_kb = -1;
    double cma_total = 0, cma_free = 0;
};

class Collector {
  public:
    Collector() {
        fan_path_ = find_hwmon("pwmfan");
        if (!fan_path_.empty()) fan_path_ += "/fan1_input";
        find_gpu();
        char host[256] = {0};
        gethostname(host, sizeof host - 1);
        hostname = host;
        std::string rel;
        if (read_file("/proc/sys/kernel/osrelease", rel)) kernel = trim(rel);
        read_cpu(prev_cpu_);
        read_gpu(prev_gpu_);
        last_time_ = now();
    }

    std::string hostname, kernel;
    History cpu_hist, temp_hist, rx_hist, tx_hist, gpu_hist;

    Sample sample() {
        Sample s;
        double t = now();
        double dt = std::max(t - last_time_, 1e-3);
        last_time_ = t;

        // CPU ---------------------------------------------------------------
        std::vector<std::pair<long long, long long>> cur;
        read_cpu(cur);
        for (size_t i = 0; i < cur.size() && i < prev_cpu_.size(); ++i) {
            long long dtot = cur[i].first - prev_cpu_[i].first;
            long long didle = cur[i].second - prev_cpu_[i].second;
            double pct = dtot > 0 ? 100.0 * (dtot - didle) / dtot : 0.0;
            if (i == 0) s.cpu = pct; else s.cores.push_back(pct);
        }
        prev_cpu_ = cur;
        long long khz = 0;
        if (read_long("/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq", khz)) s.cpu_mhz = khz / 1000.0;
        getloadavg(s.load, 3);
        cpu_hist.push(s.cpu);

        // Thermal -----------------------------------------------------------
        long long mt = 0;
        if (read_long("/sys/class/thermal/thermal_zone0/temp", mt)) s.temp = mt / 1000.0;
        temp_hist.push(s.temp > 0 ? s.temp : 0);
        if (!fan_path_.empty()) read_long(fan_path_, s.fan_rpm);
        if (tick_++ % THROTTLE_EVERY == 0) read_throttle();
        s.throttle_known = throttle_known_;
        s.throttle_now = throttle_now_;
        s.throttle_past = throttle_past_;

        // Memory ------------------------------------------------------------
        auto mi = meminfo();
        s.mem_total = mi["MemTotal"] * 1024.0;
        s.mem_used = (mi["MemTotal"] - mi["MemAvailable"]) * 1024.0;
        s.mem_pct = s.mem_total > 0 ? 100.0 * s.mem_used / s.mem_total : 0;
        s.swap_total = mi["SwapTotal"] * 1024.0;
        s.swap_used = (mi["SwapTotal"] - mi["SwapFree"]) * 1024.0;
        s.cma_total = mi["CmaTotal"] * 1024.0;
        s.cma_free = mi["CmaFree"] * 1024.0;

        // Storage -----------------------------------------------------------
        struct statvfs vfs;
        if (statvfs("/", &vfs) == 0) {
            s.disk_total = (double)vfs.f_blocks * vfs.f_frsize;
            s.disk_free = (double)vfs.f_bavail * vfs.f_frsize;
            double used = s.disk_total - (double)vfs.f_bfree * vfs.f_frsize;
            double avail_total = used + s.disk_free;
            s.disk_pct = avail_total > 0 ? 100.0 * used / avail_total : 0;
        }
        if (statvfs("/boot/firmware", &vfs) == 0) s.boot_free = (double)vfs.f_bavail * vfs.f_frsize;

        // Network -----------------------------------------------------------
        s.iface = default_interface();
        s.ip = interface_ip(s.iface);
        long long rxb = 0, txb = 0;
        if (!s.iface.empty() && net_counters(s.iface, rxb, txb)) {
            if (have_net_) {
                s.rx = std::max(rxb - prev_rx_, 0LL) / dt;
                s.tx = std::max(txb - prev_tx_, 0LL) / dt;
            }
            prev_rx_ = rxb;
            prev_tx_ = txb;
            have_net_ = true;
        }
        rx_hist.push(s.rx);
        tx_hist.push(s.tx);

        // System ------------------------------------------------------------
        std::string up;
        if (read_file("/proc/uptime", up)) s.uptime = std::atof(up.c_str());
        s.procs = count_procs();

        // GPU ---------------------------------------------------------------
        if (!gpu_stats_.empty()) {
            std::map<std::string, std::pair<long long, long long>> cur_gpu;
            read_gpu(cur_gpu);
            double best = 0;
            for (auto &kv : cur_gpu) {
                auto it = prev_gpu_.find(kv.first);
                if (it == prev_gpu_.end()) continue;
                long long dts = kv.second.first - it->second.first;
                long long drt = kv.second.second - it->second.second;
                double pct = dts > 0 ? 100.0 * drt / dts : 0;
                if (kv.first == "render") s.gpu_render = pct;
                if (kv.first == "bin") s.gpu_bin = pct;
                if (kv.first == "render" || kv.first == "bin" || kv.first == "csd") best = std::max(best, pct);
            }
            prev_gpu_ = cur_gpu;
            s.gpu_known = true;
            s.gpu_util = best;
            std::string txt;
            if (read_file(gpu_bo_, txt)) {
                size_t p = txt.find("size (kb):");
                if (p != std::string::npos) s.gpu_bo_kb = std::atoll(txt.c_str() + p + 10);
            }
            s.gpu_mhz = read_v3d_clock_mhz();
        }
        gpu_hist.push(s.gpu_util);
        return s;
    }

  private:
    static double now() {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return ts.tv_sec + ts.tv_nsec / 1e9;
    }

    // /proc/stat: (total, idle) for "cpu" then each "cpuN"
    static void read_cpu(std::vector<std::pair<long long, long long>> &out) {
        out.clear();
        std::ifstream in("/proc/stat");
        std::string line;
        while (std::getline(in, line)) {
            if (line.compare(0, 3, "cpu") != 0) continue;
            std::istringstream ss(line);
            std::string name;
            ss >> name;
            long long v, total = 0, idle = 0;
            int i = 0;
            while (ss >> v) {
                total += v;
                if (i == 3 || i == 4) idle += v;   // idle + iowait
                ++i;
            }
            out.emplace_back(total, idle);
        }
    }

    void read_throttle() {
        FILE *p = popen("vcgencmd get_throttled 2>/dev/null", "r");
        if (!p) return;
        char buf[128] = {0};
        if (fgets(buf, sizeof buf, p)) {
            const char *eq = std::strchr(buf, '=');
            if (eq) {
                unsigned long v = std::strtoul(eq + 1, nullptr, 16);
                static const char *names[] = {"under-voltage", "freq capped", "throttled", "soft temp limit"};
                throttle_now_.clear();
                throttle_past_.clear();
                for (int b = 0; b < 4; ++b) {
                    if (v & (1UL << b)) throttle_now_.push_back(names[b]);
                    if (v & (1UL << (b + 16))) throttle_past_.push_back(names[b]);
                }
                throttle_known_ = true;
            }
        }
        pclose(p);
    }

    static std::map<std::string, double> meminfo() {
        std::map<std::string, double> m;
        std::ifstream in("/proc/meminfo");
        std::string key;
        double val;
        std::string unit;
        while (in >> key >> val) {
            std::getline(in, unit);
            if (!key.empty() && key.back() == ':') key.pop_back();
            m[key] = val;   // kB
        }
        return m;
    }

    static std::string default_interface() {
        std::ifstream in("/proc/net/route");
        std::string line;
        std::getline(in, line);
        while (std::getline(in, line)) {
            std::istringstream ss(line);
            std::string iface, dest, gw, flags;
            ss >> iface >> dest >> gw >> flags;
            if (dest == "00000000" && (std::strtoul(flags.c_str(), nullptr, 16) & 2)) return iface;
        }
        return "";
    }

    static std::string interface_ip(const std::string &iface) {
        if (iface.empty()) return "";
        ifaddrs *list = nullptr;
        if (getifaddrs(&list) != 0) return "";
        std::string ip;
        for (ifaddrs *a = list; a; a = a->ifa_next) {
            if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET || iface != a->ifa_name) continue;
            char buf[INET_ADDRSTRLEN];
            auto *sin = reinterpret_cast<sockaddr_in *>(a->ifa_addr);
            if (inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof buf)) ip = buf;
            break;
        }
        freeifaddrs(list);
        return ip;
    }

    static bool net_counters(const std::string &iface, long long &rx, long long &tx) {
        std::ifstream in("/proc/net/dev");
        std::string line;
        while (std::getline(in, line)) {
            size_t colon = line.find(':');
            if (colon == std::string::npos) continue;
            if (trim(line.substr(0, colon)) != iface) continue;
            std::istringstream ss(line.substr(colon + 1));
            long long f[16] = {0};
            for (int i = 0; i < 16 && ss >> f[i]; ++i) {}
            rx = f[0];
            tx = f[8];
            return true;
        }
        return false;
    }

    static int count_procs() {
        DIR *d = opendir("/proc");
        if (!d) return 0;
        int n = 0;
        while (dirent *e = readdir(d))
            if (e->d_name[0] >= '0' && e->d_name[0] <= '9') ++n;
        closedir(d);
        return n;
    }

    void find_gpu() {
        DIR *d = opendir("/sys/class/drm");
        if (!d) return;
        while (dirent *e = readdir(d)) {
            std::string name = e->d_name;
            if (name.compare(0, 4, "card") != 0 || name.find('-') != std::string::npos) continue;
            std::string uevent;
            if (read_file("/sys/class/drm/" + name + "/device/uevent", uevent) &&
                uevent.find("DRIVER=v3d") != std::string::npos) {
                gpu_stats_ = "/sys/class/drm/" + name + "/device/gpu_stats";
                std::string minor = name.substr(4);
                gpu_bo_ = "/sys/kernel/debug/dri/" + minor + "/bo_stats";
                // Note: dri/<n>/measure_clock also exists but blocks ~1 s in the
                // kernel while it counts cycles, so the clock framework is used.
                gpu_clock_ = "/sys/kernel/debug/clk/clk_summary";
                break;
            }
        }
        closedir(d);
    }

    // clk_summary line "fw-clk-v3d  en prep prot ... rate ..." -> rate in MHz (first field >= 1 MHz)
    double read_v3d_clock_mhz() {
        std::ifstream in(gpu_clock_);
        std::string line;
        while (std::getline(in, line)) {
            if (line.find("fw-clk-v3d") == std::string::npos) continue;
            std::istringstream ss(line);
            std::string name;
            ss >> name;
            double v;
            while (ss >> v)
                if (v >= 1e6) return v / 1e6;
            break;
        }
        return 0;
    }

    // gpu_stats: queue timestamp jobs runtime  ->  {queue: (timestamp, runtime)}
    void read_gpu(std::map<std::string, std::pair<long long, long long>> &out) {
        out.clear();
        if (gpu_stats_.empty()) return;
        std::ifstream in(gpu_stats_);
        std::string line;
        std::getline(in, line);
        while (std::getline(in, line)) {
            std::istringstream ss(line);
            std::string q;
            long long ts, jobs, rt;
            if (ss >> q >> ts >> jobs >> rt) out[q] = {ts, rt};
        }
    }

    std::string fan_path_, gpu_stats_, gpu_bo_, gpu_clock_;
    std::vector<std::pair<long long, long long>> prev_cpu_;
    std::map<std::string, std::pair<long long, long long>> prev_gpu_;
    long long prev_rx_ = 0, prev_tx_ = 0;
    bool have_net_ = false;
    double last_time_ = 0;
    int tick_ = 0;
    bool throttle_known_ = false;
    std::vector<std::string> throttle_now_, throttle_past_;
};

// ---------------------------------------------------------------------------
// UI
// ---------------------------------------------------------------------------
void sparkline_draw(GtkDrawingArea *, cairo_t *cr, int width, int height, gpointer data) {
    auto *h = static_cast<History *>(data);
    if (h->data.empty()) return;
    double top = h->fixed_max > 0 ? h->fixed_max : std::max(*std::max_element(h->data.begin(), h->data.end()), 1e-9);
    top *= 1.05;
    int n = (int)h->data.size();
    double step = (double)width / std::max(HISTORY - 1, 1);
    double x0 = width - (n - 1) * step;

    cairo_set_source_rgba(cr, 1, 1, 1, 0.05);
    for (double frac : {0.25, 0.5, 0.75}) {
        cairo_move_to(cr, 0, height - frac * height);
        cairo_line_to(cr, width, height - frac * height);
    }
    cairo_set_line_width(cr, 1);
    cairo_stroke(cr);

    auto y_of = [&](double v) { return height - std::min(v / top, 1.0) * (height - 2) - 1; };
    cairo_move_to(cr, x0, height);
    for (int i = 0; i < n; ++i) cairo_line_to(cr, x0 + i * step, y_of(h->data[i]));
    cairo_line_to(cr, width, height);
    cairo_close_path(cr);
    cairo_set_source_rgba(cr, h->r, h->g, h->b, 0.25);
    cairo_fill(cr);

    for (int i = 0; i < n; ++i) {
        double x = x0 + i * step, y = y_of(h->data[i]);
        if (i == 0) cairo_move_to(cr, x, y); else cairo_line_to(cr, x, y);
    }
    cairo_set_source_rgba(cr, h->r, h->g, h->b, 1.0);
    cairo_set_line_width(cr, 2);
    cairo_stroke(cr);
}

GtkWidget *make_sparkline(History &h, int height = 46) {
    GtkWidget *area = gtk_drawing_area_new();
    gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(area), height);
    gtk_widget_set_hexpand(area, TRUE);
    gtk_widget_set_vexpand(area, TRUE);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(area), sparkline_draw, &h, nullptr);
    return area;
}

GtkWidget *make_label(const char *text, std::initializer_list<const char *> classes, bool ellipsize = true) {
    GtkWidget *l = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(l), 0);
    if (ellipsize) gtk_label_set_ellipsize(GTK_LABEL(l), PANGO_ELLIPSIZE_END);
    for (const char *c : classes) gtk_widget_add_css_class(l, c);
    return l;
}

GtkWidget *make_card(const char *title) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_widget_add_css_class(box, "stat-card");
    gtk_widget_set_hexpand(box, TRUE);
    gtk_widget_set_vexpand(box, TRUE);
    gtk_box_append(GTK_BOX(box), make_label(title, {"card-title"}));
    return box;
}

GtkWidget *make_big(GtkWidget *card, const char *unit, GtkWidget **value_out) {
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    GtkWidget *value = make_label("--", {"big-value"}, false);
    GtkWidget *u = make_label(unit, {"big-unit"}, false);
    gtk_widget_set_valign(u, GTK_ALIGN_END);
    gtk_box_append(GTK_BOX(row), value);
    gtk_box_append(GTK_BOX(row), u);
    gtk_box_append(GTK_BOX(card), row);
    *value_out = value;
    return row;
}

GtkWidget *make_bar() {
    GtkWidget *bar = gtk_level_bar_new_for_interval(0, 100);
    gtk_widget_set_hexpand(bar, TRUE);
    return bar;
}

GtkWidget *spacer() {
    GtkWidget *b = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_vexpand(b, TRUE);
    return b;
}

void set_heat(GtkWidget *w, double v, double warn, double crit) {
    bool bar = GTK_IS_LEVEL_BAR(w);
    for (const char *c : {"hot", "crit", "warn", "bad", "good"}) gtk_widget_remove_css_class(w, c);
    if (v >= crit) gtk_widget_add_css_class(w, bar ? "crit" : "bad");
    else if (v >= warn) gtk_widget_add_css_class(w, bar ? "hot" : "warn");
}

void set_text(GtkWidget *label, const std::string &s) { gtk_label_set_text(GTK_LABEL(label), s.c_str()); }

std::string join(const std::vector<std::string> &v) {
    std::string out;
    for (size_t i = 0; i < v.size(); ++i) out += (i ? ", " : "") + v[i];
    return out;
}

struct Kiosk {
    GtkApplication *app = nullptr;
    GtkWidget *window = nullptr;
    Collector collector;
    HailoPoller hailo;
    std::string preferred_output = "DPI-1";

    // header
    GtkWidget *header_sub, *clock, *mode_button;
    // cpu
    GtkWidget *cpu_value, *cpu_detail;
    std::vector<GtkWidget *> core_bars;
    // gpu
    GtkWidget *gpu_value, *gpu_detail, *gpu_mem, *gpu_cma;
    // thermal
    GtkWidget *temp_value, *fan_label, *throttle_label;
    // memory
    GtkWidget *mem_value, *mem_bar, *mem_detail, *swap_detail;
    // storage
    GtkWidget *disk_value, *disk_bar, *disk_detail, *boot_detail;
    // network
    GtkWidget *net_ip, *net_rates;
    // npu
    GtkWidget *npu_value, *npu_detail, *npu_temp, *npu_note;
    // system
    GtkWidget *uptime_value, *load_detail, *proc_detail, *kernel_detail;
    std::vector<GtkWidget *> sparklines;

    GtkWidget *build_cpu() {
        GtkWidget *card = make_card("CPU");
        make_big(card, "%", &cpu_value);
        GtkWidget *cores = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
        long n = sysconf(_SC_NPROCESSORS_ONLN);
        for (long i = 0; i < std::max(n, 1L); ++i) {
            GtkWidget *bar = make_bar();
            core_bars.push_back(bar);
            gtk_box_append(GTK_BOX(cores), bar);
        }
        gtk_box_append(GTK_BOX(card), cores);
        gtk_box_append(GTK_BOX(card), cpu_detail = make_label("", {"small-value"}));
        collector.cpu_hist.fixed_max = 100;
        gtk_box_append(GTK_BOX(card), add_spark(collector.cpu_hist));
        return card;
    }

    GtkWidget *build_gpu() {
        GtkWidget *card = make_card("GPU");
        make_big(card, "%", &gpu_value);
        gtk_box_append(GTK_BOX(card), gpu_detail = make_label("", {"small-value"}));
        gtk_box_append(GTK_BOX(card), gpu_mem = make_label("", {"small-value"}));
        gtk_box_append(GTK_BOX(card), gpu_cma = make_label("", {"small-value", "dim"}));
        collector.gpu_hist.fixed_max = 100;
        collector.gpu_hist.r = 0.98; collector.gpu_hist.g = 0.65; collector.gpu_hist.b = 0.25;
        gtk_box_append(GTK_BOX(card), add_spark(collector.gpu_hist));
        return card;
    }

    GtkWidget *build_thermal() {
        GtkWidget *card = make_card("TEMPERATURE");
        make_big(card, "°C", &temp_value);
        gtk_box_append(GTK_BOX(card), fan_label = make_label("", {"small-value"}));
        gtk_box_append(GTK_BOX(card), throttle_label = make_label("", {"small-value"}));
        collector.temp_hist.fixed_max = 90;
        collector.temp_hist.r = 0.94; collector.temp_hist.g = 0.45; collector.temp_hist.b = 0.33;
        gtk_box_append(GTK_BOX(card), add_spark(collector.temp_hist));
        return card;
    }

    GtkWidget *build_memory() {
        GtkWidget *card = make_card("MEMORY");
        make_big(card, "%", &mem_value);
        gtk_box_append(GTK_BOX(card), mem_bar = make_bar());
        gtk_box_append(GTK_BOX(card), mem_detail = make_label("", {"small-value"}));
        gtk_box_append(GTK_BOX(card), swap_detail = make_label("", {"small-value", "dim"}));
        gtk_box_append(GTK_BOX(card), spacer());
        return card;
    }

    GtkWidget *build_disk() {
        GtkWidget *card = make_card("STORAGE");
        make_big(card, "%", &disk_value);
        gtk_box_append(GTK_BOX(card), disk_bar = make_bar());
        gtk_box_append(GTK_BOX(card), disk_detail = make_label("", {"small-value"}));
        gtk_box_append(GTK_BOX(card), boot_detail = make_label("", {"small-value", "dim"}));
        gtk_box_append(GTK_BOX(card), spacer());
        return card;
    }

    GtkWidget *build_network() {
        GtkWidget *card = make_card("NETWORK");
        gtk_box_append(GTK_BOX(card), net_ip = make_label("", {"mid-value"}));
        gtk_box_append(GTK_BOX(card), net_rates = make_label("", {"small-value"}));
        GtkWidget *graphs = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        collector.rx_hist.r = 0.25; collector.rx_hist.g = 0.73; collector.rx_hist.b = 0.31;
        collector.tx_hist.r = 0.69; collector.tx_hist.g = 0.50; collector.tx_hist.b = 0.97;
        gtk_box_append(GTK_BOX(graphs), add_spark(collector.rx_hist));
        gtk_box_append(GTK_BOX(graphs), add_spark(collector.tx_hist));
        gtk_box_append(GTK_BOX(card), graphs);
        return card;
    }

    GtkWidget *build_npu() {
        GtkWidget *card = make_card("NPU (HAILO)");
        make_big(card, "%", &npu_value);
        gtk_box_append(GTK_BOX(card), npu_detail = make_label("", {"small-value"}));
        gtk_box_append(GTK_BOX(card), npu_temp = make_label("", {"small-value"}));
        gtk_box_append(GTK_BOX(card), npu_note = make_label("", {"small-value", "dim"}));
        hailo.hist.fixed_max = 100;
        hailo.hist.r = 0.36; hailo.hist.g = 0.78; hailo.hist.b = 0.86;
        gtk_box_append(GTK_BOX(card), add_spark(hailo.hist));
        return card;
    }

    GtkWidget *build_system() {
        GtkWidget *card = make_card("SYSTEM");
        make_big(card, "", &uptime_value);
        gtk_box_append(GTK_BOX(card), load_detail = make_label("", {"small-value"}));
        gtk_box_append(GTK_BOX(card), proc_detail = make_label("", {"small-value"}));
        gtk_box_append(GTK_BOX(card), kernel_detail = make_label("", {"small-value", "dim"}));
        gtk_box_append(GTK_BOX(card), spacer());
        return card;
    }

    GtkWidget *add_spark(History &h) {
        GtkWidget *w = make_sparkline(h);
        sparklines.push_back(w);
        return w;
    }

    void build_window() {
        window = adw_application_window_new(app);
        gtk_window_set_title(GTK_WINDOW(window), "Pi Stats");
        gtk_window_set_default_size(GTK_WINDOW(window), 800, 480);

        GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
        adw_application_window_set_content(ADW_APPLICATION_WINDOW(window), root);

        GtkWidget *header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
        gtk_widget_add_css_class(header, "kiosk-header");
        gtk_box_append(GTK_BOX(root), header);

        GtkWidget *title_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
        gtk_box_append(GTK_BOX(title_box), make_label(collector.hostname.c_str(), {"kiosk-title"}, false));
        gtk_box_append(GTK_BOX(title_box), header_sub = make_label("", {"kiosk-sub"}, false));
        gtk_box_append(GTK_BOX(header), title_box);

        clock = gtk_label_new("");
        gtk_widget_set_hexpand(clock, TRUE);
        gtk_widget_add_css_class(clock, "kiosk-clock");
        gtk_box_append(GTK_BOX(header), clock);

        mode_button = gtk_button_new_with_label("Desktop");
        gtk_widget_add_css_class(mode_button, "suggested-action");
        gtk_widget_add_css_class(mode_button, "desktop-button");
        g_signal_connect(mode_button, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
            static_cast<Kiosk *>(d)->toggle_mode();
        }), this);
        gtk_box_append(GTK_BOX(header), mode_button);

        GtkWidget *menu = gtk_menu_button_new();
        gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(menu), "open-menu-symbolic");
        gtk_widget_set_valign(menu, GTK_ALIGN_CENTER);
        GtkWidget *pop = gtk_popover_new();
        GtkWidget *menu_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
        gtk_widget_set_margin_top(menu_box, 6);
        gtk_widget_set_margin_bottom(menu_box, 6);
        gtk_widget_set_margin_start(menu_box, 6);
        gtk_widget_set_margin_end(menu_box, 6);
        GtkWidget *quit = gtk_button_new_with_label("Quit kiosk");
        gtk_widget_add_css_class(quit, "destructive-action");
        g_signal_connect(quit, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
            g_application_quit(G_APPLICATION(static_cast<Kiosk *>(d)->app));
        }), this);
        gtk_box_append(GTK_BOX(menu_box), quit);
        gtk_popover_set_child(GTK_POPOVER(pop), menu_box);
        gtk_menu_button_set_popover(GTK_MENU_BUTTON(menu), pop);
        gtk_box_append(GTK_BOX(header), menu);

        GtkWidget *grid = gtk_grid_new();
        gtk_grid_set_column_spacing(GTK_GRID(grid), 8);
        gtk_grid_set_row_spacing(GTK_GRID(grid), 8);
        gtk_grid_set_column_homogeneous(GTK_GRID(grid), TRUE);
        gtk_grid_set_row_homogeneous(GTK_GRID(grid), TRUE);
        gtk_widget_set_margin_top(grid, 8);
        gtk_widget_set_margin_bottom(grid, 8);
        gtk_widget_set_margin_start(grid, 8);
        gtk_widget_set_margin_end(grid, 8);
        gtk_widget_set_vexpand(grid, TRUE);
        gtk_box_append(GTK_BOX(root), grid);

        gtk_grid_attach(GTK_GRID(grid), build_cpu(), 0, 0, 1, 1);
        gtk_grid_attach(GTK_GRID(grid), build_gpu(), 1, 0, 1, 1);
        gtk_grid_attach(GTK_GRID(grid), build_thermal(), 2, 0, 1, 1);
        gtk_grid_attach(GTK_GRID(grid), build_memory(), 3, 0, 1, 1);
        gtk_grid_attach(GTK_GRID(grid), build_disk(), 0, 1, 1, 1);
        gtk_grid_attach(GTK_GRID(grid), build_network(), 1, 1, 1, 1);
        gtk_grid_attach(GTK_GRID(grid), build_npu(), 2, 1, 1, 1);
        gtk_grid_attach(GTK_GRID(grid), build_system(), 3, 1, 1, 1);

        g_signal_connect(window, "notify::fullscreened", G_CALLBACK(+[](GObject *, GParamSpec *, gpointer d) {
            auto *k = static_cast<Kiosk *>(d);
            gtk_button_set_label(GTK_BUTTON(k->mode_button),
                                 gtk_window_is_fullscreen(GTK_WINDOW(k->window)) ? "Desktop" : "Kiosk");
        }), this);
        g_signal_connect(window, "close-request", G_CALLBACK(+[](GtkWindow *w, gpointer) -> gboolean {
            gtk_window_unfullscreen(w);
            gtk_window_minimize(w);
            return TRUE;   // hide, never quit, from the window-manager close button
        }), this);

        refresh();
        g_timeout_add(REFRESH_MS, +[](gpointer d) -> gboolean {
            static_cast<Kiosk *>(d)->refresh();
            return G_SOURCE_CONTINUE;
        }, this);
    }

    void toggle_mode() {
        if (gtk_window_is_fullscreen(GTK_WINDOW(window))) {
            gtk_window_unfullscreen(GTK_WINDOW(window));
            gtk_window_minimize(GTK_WINDOW(window));
        } else {
            go_fullscreen();
        }
    }

    void go_fullscreen() {
        GdkDisplay *display = gdk_display_get_default();
        GdkMonitor *chosen = nullptr;
        if (display) {
            GListModel *monitors = gdk_display_get_monitors(display);
            guint n = g_list_model_get_n_items(monitors);
            for (guint i = 0; i < n; ++i) {
                auto *m = GDK_MONITOR(g_list_model_get_item(monitors, i));
                const char *conn = gdk_monitor_get_connector(m);
                if (conn && preferred_output == conn) {
                    if (chosen) g_object_unref(chosen);
                    chosen = m;
                    break;
                }
                if (!chosen) chosen = m; else g_object_unref(m);
            }
        }
        if (chosen) {
            gtk_window_fullscreen_on_monitor(GTK_WINDOW(window), chosen);
            g_object_unref(chosen);
        } else {
            gtk_window_fullscreen(GTK_WINDOW(window));
        }
    }

    void refresh() {
        Sample s = collector.sample();

        char tbuf[64];
        time_t t = time(nullptr);
        std::strftime(tbuf, sizeof tbuf, "%a %d %b  %H:%M:%S", std::localtime(&t));
        set_text(clock, tbuf);
        set_text(header_sub, (s.ip.empty() ? "no network" : s.ip) + (s.iface.empty() ? "" : "  ·  " + s.iface));

        // CPU
        set_text(cpu_value, fmt("%.0f", s.cpu));
        for (size_t i = 0; i < core_bars.size() && i < s.cores.size(); ++i) {
            gtk_level_bar_set_value(GTK_LEVEL_BAR(core_bars[i]), s.cores[i]);
            set_heat(core_bars[i], s.cores[i], 70, 90);
        }
        set_text(cpu_detail, (s.cpu_mhz > 0 ? fmt("%.0f MHz   ", s.cpu_mhz) : "") + fmt("load %.2f", s.load[0]));

        // GPU
        if (s.gpu_known) {
            set_text(gpu_value, fmt("%.0f", s.gpu_util));
            set_heat(gpu_value, s.gpu_util, 70, 90);
            set_text(gpu_detail, (s.gpu_mhz > 0 ? fmt("%.0f MHz   ", s.gpu_mhz) : "") + fmt("render %.0f%%", s.gpu_render));
        } else {
            set_text(gpu_value, "n/a");
            set_text(gpu_detail, "no v3d stats");
        }
        set_text(gpu_mem, s.gpu_bo_kb >= 0 ? "GPU buffers " + human_bytes(s.gpu_bo_kb * 1024.0) : "GPU buffers n/a");
        if (s.cma_total > 0) set_text(gpu_cma, "CMA free " + human_bytes(s.cma_free));

        // Thermal
        if (s.temp >= 0) {
            set_text(temp_value, fmt("%.1f", s.temp));
            set_heat(temp_value, s.temp, 70, 80);
        }
        set_text(fan_label, s.fan_rpm >= 0 ? fmt("Fan %lld rpm", s.fan_rpm) : "Fan n/a");
        for (const char *c : {"good", "warn", "bad"}) gtk_widget_remove_css_class(throttle_label, c);
        if (!s.throttle_known) {
            set_text(throttle_label, "");
        } else if (!s.throttle_now.empty()) {
            set_text(throttle_label, "NOW: " + join(s.throttle_now));
            gtk_widget_add_css_class(throttle_label, "bad");
        } else if (!s.throttle_past.empty()) {
            set_text(throttle_label, "Earlier: " + join(s.throttle_past));
            gtk_widget_add_css_class(throttle_label, "warn");
        } else {
            set_text(throttle_label, "No throttling");
            gtk_widget_add_css_class(throttle_label, "good");
        }

        // Memory
        set_text(mem_value, fmt("%.0f", s.mem_pct));
        gtk_level_bar_set_value(GTK_LEVEL_BAR(mem_bar), s.mem_pct);
        set_heat(mem_bar, s.mem_pct, 75, 90);
        set_text(mem_detail, human_bytes(s.mem_used) + " / " + human_bytes(s.mem_total));
        set_text(swap_detail, s.swap_total > 0 ? "Swap " + human_bytes(s.swap_used) + " / " + human_bytes(s.swap_total) : "No swap");

        // Storage
        set_text(disk_value, fmt("%.0f", s.disk_pct));
        gtk_level_bar_set_value(GTK_LEVEL_BAR(disk_bar), s.disk_pct);
        set_heat(disk_bar, s.disk_pct, 80, 92);
        set_text(disk_detail, "/  " + human_bytes(s.disk_free) + " free / " + human_bytes(s.disk_total));
        set_text(boot_detail, s.boot_free >= 0 ? "boot  " + human_bytes(s.boot_free) + " free" : "");

        // Network
        set_text(net_ip, s.ip.empty() ? "offline" : s.ip);
        set_text(net_rates, "↓ " + human_bytes(s.rx, "B/s") + "    ↑ " + human_bytes(s.tx, "B/s"));

        // NPU
        HailoState h = hailo.snapshot();
        hailo.hist.push(h.nnc >= 0 ? h.nnc : 0);
        if (!h.present) {
            set_text(npu_value, "n/a");
            set_text(npu_detail, "no Hailo device");
            set_text(npu_temp, "");
            set_text(npu_note, "");
        } else if (!h.ok) {
            set_text(npu_value, "--");
            set_text(npu_detail, h.error.empty() ? "starting" : h.error);
        } else {
            if (h.nnc >= 0) {
                set_text(npu_value, fmt("%.0f", h.nnc));
                set_heat(npu_value, h.nnc, 70, 90);
            } else {
                set_text(npu_value, "--");
            }
            set_text(npu_detail, h.arch + (h.temp >= 0 ? fmt("   %.1f °C", h.temp) : ""));
            set_text(npu_temp, (h.fw.empty() ? std::string("") : "fw " + h.fw) +
                                   (h.cpu >= 0 ? fmt("   cpu %.0f%%", h.cpu) : ""));
            if (h.ram_total > 0)
                set_text(npu_note, "RAM " + human_bytes((h.ram_total - h.ram_used) * 1024.0) + " free / " +
                                       human_bytes(h.ram_total * 1024.0));
            else
                set_text(npu_note, "");
        }

        // System
        set_text(uptime_value, human_duration(s.uptime));
        set_text(load_detail, fmt("Load %.2f  %.2f  %.2f", s.load[0], s.load[1], s.load[2]));
        set_text(proc_detail, fmt("%d processes", s.procs));
        set_text(kernel_detail, collector.kernel);

        for (GtkWidget *w : sparklines) gtk_widget_queue_draw(w);
    }
};

void on_startup(GApplication *, gpointer) {
    adw_style_manager_set_color_scheme(adw_style_manager_get_default(), ADW_COLOR_SCHEME_FORCE_DARK);
    GtkCssProvider *provider = gtk_css_provider_new();
    gtk_css_provider_load_from_string(provider, CSS);
    gtk_style_context_add_provider_for_display(gdk_display_get_default(), GTK_STYLE_PROVIDER(provider),
                                               GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(provider);
}

void on_activate(GApplication *, gpointer data) {
    auto *k = static_cast<Kiosk *>(data);
    if (!k->window) k->build_window();   // a second launch just re-raises the first instance
    gtk_window_present(GTK_WINDOW(k->window));
    k->go_fullscreen();
}

} // namespace

int main(int argc, char **argv) {
    g_setenv("GTK_A11Y", "none", FALSE);   // no accessibility bus on this desktop
    Kiosk kiosk;
    if (const char *out = g_getenv("KIOSK_OUTPUT")) kiosk.preferred_output = out;
    AdwApplication *app = adw_application_new(APP_ID, G_APPLICATION_DEFAULT_FLAGS);
    kiosk.app = GTK_APPLICATION(app);
    g_signal_connect(app, "startup", G_CALLBACK(on_startup), nullptr);
    g_signal_connect(app, "activate", G_CALLBACK(on_activate), &kiosk);
    int status = g_application_run(G_APPLICATION(app), argc, argv);
    g_object_unref(app);
    return status;
}

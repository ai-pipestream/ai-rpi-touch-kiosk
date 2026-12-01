// hailo_stats: long-running helper that prints Hailo device stats as JSON lines.
//
// Opens the first Hailo device once, then every <interval_ms> (default 2000)
// prints one line like:
//   {"ok":true,"arch":"HAILO10H","fw":"5.1.1","temp":39.2,
//    "nnc_util":12.5,"cpu_util":3.0,"dsp_util":0,"ram_used":123456,"ram_total":654321}
// Fields that the firmware could not provide are omitted (HailoRT reports -1).
// On a device error the line is {"ok":false,"error":"..."} and the helper
// retries on the next interval, reopening the device if needed.
//
// Build: see CMakeLists.txt in this directory (links against libhailort).

#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <thread>

#include "hailo/hailort.hpp"

using namespace hailort;

namespace {

volatile std::sig_atomic_t g_stop = 0;

void on_signal(int) { g_stop = 1; }

std::string json_escape(const std::string &in) {
    std::string out;
    for (char c : in) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += ' '; break;
        default: out += c;
        }
    }
    return out;
}

const char *arch_name(hailo_device_architecture_t a) {
    switch (a) {
    case HAILO_ARCH_HAILO8_A0: return "HAILO8_A0";
    case HAILO_ARCH_HAILO8: return "HAILO8";
    case HAILO_ARCH_HAILO8L: return "HAILO8L";
    case HAILO_ARCH_HAILO15H: return "HAILO15H";
    case HAILO_ARCH_HAILO15L: return "HAILO15L";
    case HAILO_ARCH_HAILO15M: return "HAILO15M";
    case HAILO_ARCH_HAILO10H: return "HAILO10H";
    default: return "HAILO";
    }
}

struct Identity {
    std::string arch;
    std::string fw;
};

bool identify(Device &dev, Identity &id) {
    auto info = dev.identify();
    if (!info) return false;
    id.arch = arch_name(info->device_architecture);
    id.fw = std::to_string(info->fw_version.major) + "." +
            std::to_string(info->fw_version.minor) + "." +
            std::to_string(info->fw_version.revision);
    return true;
}

void print_error(const std::string &msg) {
    std::printf("{\"ok\":false,\"error\":\"%s\"}\n", json_escape(msg).c_str());
    std::fflush(stdout);
}

} // namespace

int main(int argc, char **argv) {
    int interval_ms = 2000;
    if (argc > 1) interval_ms = std::max(200, std::atoi(argv[1]));
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);

    std::unique_ptr<Device> dev;
    Identity id;

    while (!g_stop) {
        if (!dev) {
            auto created = Device::create();
            if (!created) {
                print_error("device open failed: status " + std::to_string(created.status()));
                std::this_thread::sleep_for(std::chrono::milliseconds(interval_ms));
                continue;
            }
            dev = std::move(created.value());
            if (!identify(*dev, id)) {
                id.arch = "HAILO";
                id.fw.clear();
            }
        }

        std::string line = "{\"ok\":true,\"arch\":\"" + id.arch + "\"";
        if (!id.fw.empty()) line += ",\"fw\":\"" + id.fw + "\"";

        auto temp = dev->get_chip_temperature();
        if (temp) {
            float t = std::fmax(temp->ts0_temperature, temp->ts1_temperature);
            char buf[32];
            std::snprintf(buf, sizeof buf, ",\"temp\":%.1f", t);
            line += buf;
        }

        auto perf = dev->query_performance_stats();
        if (perf) {
            char buf[160];
            const auto &p = perf.value();
            if (p.nnc_utilization >= 0) {
                std::snprintf(buf, sizeof buf, ",\"nnc_util\":%.1f", p.nnc_utilization);
                line += buf;
            }
            if (p.cpu_utilization >= 0) {
                std::snprintf(buf, sizeof buf, ",\"cpu_util\":%.1f", p.cpu_utilization);
                line += buf;
            }
            if (p.dsp_utilization >= 0) {
                std::snprintf(buf, sizeof buf, ",\"dsp_util\":%d", p.dsp_utilization);
                line += buf;
            }
            if (p.ram_size_total > 0) {
                std::snprintf(buf, sizeof buf, ",\"ram_total\":%lld,\"ram_used\":%lld",
                              (long long)p.ram_size_total, (long long)std::max<int64_t>(p.ram_size_used, 0));
                line += buf;
            }
        } else {
            line += ",\"perf_status\":" + std::to_string(perf.status());
        }

        if (!temp && !perf) {
            // Both calls failed: assume the device went away and reopen next time.
            dev.reset();
            print_error("device query failed; reopening");
        } else {
            line += "}";
            std::puts(line.c_str());
            std::fflush(stdout);
        }

        for (int waited = 0; waited < interval_ms && !g_stop; waited += 100)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return 0;
}

#pragma once
/**
 * @file perfetto_tracer.hpp
 * @brief Zero-dependency Chrome Trace / Perfetto JSON exporter for 5-lane pipeline visualization.
 *
 * Drag the generated JSON file into https://ui.perfetto.dev to inspect nanosecond-accurate
 * overlaps among USB_RNDIS, N22_CORE2, DMA1_NAT, DMA2_SGDMA, and CELL_DTD.
 */

#include <cstdint>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <string>
#include <vector>

namespace u380 {

enum class TraceLane : uint32_t {
    USB_RNDIS  = 1,
    N22_CORE2  = 2,
    DMA1_NAT   = 3,
    DMA2_SGDMA = 4,
    CELL_DTD   = 5,
    SDIO_WIFI  = 6,
    HYPERRAM   = 7,
    N45_CORE0  = 8,
};

struct TraceEvent {
    std::string name;
    std::string cat;
    TraceLane   lane;
    double      ts_us;   /* Start timestamp in microseconds (Perfetto expects us) */
    double      dur_us;  /* Duration in microseconds (0 for instant/IRQ events) */
    bool        instant;
    std::string args_json;
};

class PerfettoTracer {
public:
    static PerfettoTracer& instance() {
        static PerfettoTracer tracer;
        return tracer;
    }

    void add_span(TraceLane lane, const std::string& name, const std::string& cat,
                  double start_ns, double dur_ns, const std::string& args_json = "") {
        std::lock_guard<std::mutex> lk(mu_);
        events_.push_back(TraceEvent{
            name, cat, lane, start_ns / 1000.0, dur_ns / 1000.0, false, args_json
        });
    }

    void add_instant(TraceLane lane, const std::string& name, const std::string& cat,
                     double ts_ns, const std::string& args_json = "") {
        std::lock_guard<std::mutex> lk(mu_);
        events_.push_back(TraceEvent{
            name, cat, lane, ts_ns / 1000.0, 0.0, true, args_json
        });
    }

    const std::vector<TraceEvent>& events() const { return events_; }

    bool dump_json(const std::string& filepath) const {
        std::ofstream ofs(filepath);
        if (!ofs.is_open()) {
            return false;
        }
        ofs << std::fixed << std::setprecision(6);
        ofs << "{\n  \"traceEvents\": [\n";

        /* Thread/Lane metadata names so Perfetto renders clean 5-lane labels */
        const struct { TraceLane lane; const char* title; } lanes[] = {
            { TraceLane::USB_RNDIS,  "1. USB_RNDIS (16KB Ping-Pong)" },
            { TraceLane::N22_CORE2,  "2. Core2 N22 (S1/S2/S3)" },
            { TraceLane::DMA1_NAT,   "3. DMA1 (NATDMA 32B Prefetch, Out>=4)" },
            { TraceLane::DMA2_SGDMA, "4. DMA2 (SG-DMA 16KB HyperRAM)" },
            { TraceLane::CELL_DTD,   "5. Cellular DTD (5G NR RedCap)" },
            { TraceLane::SDIO_WIFI,  "6. SDIO Wi-Fi (Local Bridge / NAT)" },
            { TraceLane::HYPERRAM,   "7. HyperRAM x16" },
            { TraceLane::N45_CORE0,  "8. Core0 N45" },
        };

        bool first = true;
        for (const auto& l : lanes) {
            if (!first) ofs << ",\n";
            first = false;
            ofs << "    {\"name\":\"thread_name\",\"ph\":\"M\",\"pid\":1,\"tid\":"
                << static_cast<uint32_t>(l.lane)
                << ",\"args\":{\"name\":\"" << l.title << "\"}}";
        }

        for (const auto& e : events_) {
            ofs << ",\n    {\"name\":\"" << e.name << "\",\"cat\":\"" << e.cat << "\",\"ph\":\""
                << (e.instant ? "i" : "X") << "\",\"pid\":1,\"tid\":"
                << static_cast<uint32_t>(e.lane) << ",\"ts\":" << e.ts_us;
            if (!e.instant) {
                ofs << ",\"dur\":" << e.dur_us;
            } else {
                ofs << ",\"s\":\"t\"";
            }
            if (!e.args_json.empty()) {
                ofs << ",\"args\":" << e.args_json;
            }
            ofs << "}";
        }

        ofs << "\n  ]\n}\n";
        return true;
    }

    size_t size() const { return events_.size(); }

private:
    PerfettoTracer() = default;
    mutable std::mutex mu_;
    std::vector<TraceEvent> events_;
};

}  // namespace u380

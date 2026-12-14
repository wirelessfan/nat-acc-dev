#pragma once
/**
 * @file hyperram_tlm.hpp
 * @brief On-chip memory and a serialized x16 HyperRAM TLM target.
 */

#include <systemc>
#include <tlm>
#include <tlm_utils/simple_target_socket.h>
#include <algorithm>
#include <cstring>
#include <optional>
#include <vector>
#include "perfetto_tracer.hpp"

namespace u380 {

class SimpleMemTlm : public sc_core::sc_module {
public:
    tlm_utils::simple_target_socket<SimpleMemTlm> target_sock;

    SimpleMemTlm(sc_core::sc_module_name name,
                 uint32_t size_bytes,
                 double base_latency_ns,
                 double bandwidth_mb_s)
        : sc_core::sc_module(name),
          target_sock("target_sock"),
          base_latency_ns_(base_latency_ns),
          bandwidth_mb_s_(bandwidth_mb_s),
          mem_(size_bytes, 0) {
        target_sock.register_b_transport(this, &SimpleMemTlm::b_transport);
    }

    uint8_t* raw_ptr() { return mem_.data(); }
    size_t   size() const { return mem_.size(); }

    void set_base_latency_ns(double ns) { base_latency_ns_ = ns; }
    void set_bandwidth_mb_s(double mb_s) { bandwidth_mb_s_ = mb_s; }

protected:
    virtual void access_delay(const tlm::tlm_generic_payload& trans, sc_core::sc_time& delay) {
        const double transfer_ns = trans.get_data_length() * 1000.0 / bandwidth_mb_s_;
        delay += sc_core::sc_time(base_latency_ns_ + transfer_ns, sc_core::SC_NS);
    }

    double base_latency_ns_;
    double bandwidth_mb_s_;

private:
    void b_transport(tlm::tlm_generic_payload& trans, sc_core::sc_time& delay) {
        const uint32_t addr = static_cast<uint32_t>(trans.get_address());
        const uint32_t len  = trans.get_data_length();
        uint8_t* ptr        = trans.get_data_ptr();

        if (trans.get_address() > mem_.size() || len > mem_.size() - addr || ptr == nullptr) {
            trans.set_response_status(tlm::TLM_ADDRESS_ERROR_RESPONSE);
            return;
        }

        if (trans.is_read()) {
            std::memcpy(ptr, mem_.data() + addr, len);
        } else if (trans.is_write()) {
            std::memcpy(mem_.data() + addr, ptr, len);
        }

        access_delay(trans, delay);
        trans.set_response_status(tlm::TLM_OK_RESPONSE);
    }

    std::vector<uint8_t> mem_;
};

// D45 config B, docs/MEMCPY_COMPARE.md §2.1. 32 B is a complete transfer.
// The second calibration point is the amortized cost of a merged 512 CK window.
struct HyperRamTiming {
    static constexpr unsigned window_bytes = 512 * 4;  // x16, both edges
    static constexpr double wire_ns_per_byte = 1000.0 / (384 * 4);
    double read32_ns = 150.0;
    double write32_ns = 164.0;
    double stream_mb_s = 1387.0;
    std::optional<double> legacy_setup_ns;

    double duration_ns(bool read, unsigned bytes) const {
        if (legacy_setup_ns) return *legacy_setup_ns + bytes * 1000.0 / stream_mb_s;
        const double t32 = read ? read32_ns : write32_ns;
        const double window_ns = window_bytes * 1000.0 / stream_mb_s;
        // Shorter transfers save only the unused wire beats. For longer
        // transfers interpolate toward the DMA rate, limited by DQ speed.
        const double slope = bytes <= 32 ? wire_ns_per_byte :
            std::max(wire_ns_per_byte, (window_ns - t32) / (window_bytes - 32));
        return t32 + (double(bytes) - 32.0) * slope;
    }
};

class HyperRamTlm : public SimpleMemTlm {
public:
    HyperRamTlm(sc_core::sc_module_name name, uint32_t size_bytes, HyperRamTiming timing)
        : SimpleMemTlm(name, size_bytes, 0, timing.stream_mb_s), timing_(timing) {}

    struct Span {
        double start_ns;
        double end_ns;
        bool   is_if_dma;
    };

    double   total_busy_ns() const { return total_busy_ns_; }
    uint64_t total_bytes()   const { return total_bytes_; }
    double   if_dma_busy_ns() const { return if_dma_busy_ns_; }
    uint64_t if_dma_bytes()   const { return if_dma_bytes_; }
    double   busy_ns_in_window(double win_start_ns, double win_end_ns, bool if_dma_only = false) const {
        double sum = 0.0;
        for (const auto& sp : spans_) {
            if (if_dma_only && !sp.is_if_dma) continue;
            const double a = std::max(sp.start_ns, win_start_ns);
            const double b = std::min(sp.end_ns, win_end_ns);
            if (b > a) sum += (b - a);
        }
        return sum;
    }
    void     reset_stats()         {
        total_busy_ns_ = 0.0;
        total_bytes_ = 0;
        if_dma_busy_ns_ = 0.0;
        if_dma_bytes_ = 0;
        spans_.clear();
    }

    /**
     * @brief Serialized interface-side DMA access (USB/SDIO/Cellular) through HyperRamTlm arbiter.
     * Contends on the exact same next_free_ timeline as DMA1, DMA2, and DTD.
     */
    sc_core::sc_time access_dma(bool is_read, uint32_t offset_addr, uint32_t length_bytes,
                                const char* master_tag = "if_dma") {
        if (length_bytes == 0U) return sc_core::SC_ZERO_TIME;
        constexpr unsigned bytes_per_beat = 2;
        const unsigned offset = offset_addr % bytes_per_beat;
        const unsigned beats = (offset + length_bytes + bytes_per_beat - 1) / bytes_per_beat;
        const unsigned bytes = beats * bytes_per_beat;
        const unsigned window = timing_.legacy_setup_ns ? bytes : HyperRamTiming::window_bytes;
        double service_ns = 0.0;
        for (unsigned pos = 0; pos < bytes; pos += window) {
            service_ns += timing_.duration_ns(is_read, std::min(bytes - pos, window));
        }
        const auto arrival = sc_core::sc_time_stamp();
        const auto start = std::max(arrival, next_free_);
        const sc_core::sc_time duration(service_ns, sc_core::SC_NS);
        next_free_ = start + duration;
        total_busy_ns_ += service_ns;
        total_bytes_ += bytes;
        if_dma_busy_ns_ += service_ns;
        if_dma_bytes_ += bytes;
        spans_.push_back(Span{start.to_seconds() * 1e9, next_free_.to_seconds() * 1e9, true});
        PerfettoTracer::instance().add_span(
            TraceLane::HYPERRAM,
            is_read ? "HyperRAM_IF_Read" : "HyperRAM_IF_Write",
            master_tag ? master_tag : "if_dma",
            start.to_seconds() * 1e9, duration.to_seconds() * 1e9,
            "{\"bytes\":" + std::to_string(length_bytes) +
            ",\"beats\":" + std::to_string(beats) +
            ",\"offset\":" + std::to_string(offset) + "}");
        return next_free_ - arrival;
    }

private:
    void access_delay(const tlm::tlm_generic_payload& trans, sc_core::sc_time& delay) override {
        // One reservation per contiguous request. Queueing is external to
        // the calibrated service time. Count both partial words if unaligned.
        constexpr unsigned bytes_per_beat = 2;
        const auto offset = trans.get_address() % bytes_per_beat;
        const auto beats = (offset + trans.get_data_length() + bytes_per_beat - 1) / bytes_per_beat;
        const unsigned bytes = beats * bytes_per_beat;
        const unsigned window = timing_.legacy_setup_ns ? bytes : HyperRamTiming::window_bytes;
        double service_ns = 0;
        for (unsigned pos = 0; pos < bytes; pos += window)
            service_ns += timing_.duration_ns(trans.is_read(), std::min(bytes - pos, window));
        const auto arrival = sc_core::sc_time_stamp() + delay;
        const auto start = std::max(arrival, next_free_);
        const sc_core::sc_time duration(service_ns, sc_core::SC_NS);
        next_free_ = start + duration;
        delay += next_free_ - arrival;
        total_busy_ns_ += service_ns;
        total_bytes_ += bytes;
        spans_.push_back(Span{start.to_seconds() * 1e9, next_free_.to_seconds() * 1e9, false});
        PerfettoTracer::instance().add_span(
            TraceLane::HYPERRAM, trans.is_read() ? "HyperRAM_Read" : "HyperRAM_Write",
            "hyperram", start.to_seconds() * 1e9, duration.to_seconds() * 1e9,
            "{\"bytes\":" + std::to_string(trans.get_data_length()) +
            ",\"beats\":" + std::to_string(beats) +
            ",\"offset\":" + std::to_string(offset) + "}");
    }

    const HyperRamTiming timing_;
    sc_core::sc_time next_free_{sc_core::SC_ZERO_TIME};
    double total_busy_ns_ = 0.0;
    uint64_t total_bytes_ = 0;
    double if_dma_busy_ns_ = 0.0;
    uint64_t if_dma_bytes_ = 0;
    std::vector<Span> spans_;
};

}  // namespace u380

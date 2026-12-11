#pragma once
/**
 * @file hyperram_tlm.hpp
 * @brief Configurable Memory / HyperRAM TLM-2.0 Target with latency L & bandwidth contention.
 *
 * Used for:
 *   - On-Chip DLM (L = 1 cyc = 5 ns, high BW)
 *   - On-Chip Shared SRAM (L = 4 cyc = 20 ns)
 *   - Off-Chip HyperRAM/DDR (L = 100..300 cyc, BW = 200..250 MB/s with shared bus queueing)
 */

#include <systemc>
#include <tlm>
#include <tlm_utils/simple_target_socket.h>
#include <algorithm>
#include <cstring>
#include <vector>

namespace u380 {

class SimpleMemTlm : public sc_core::sc_module {
public:
    tlm_utils::simple_target_socket<SimpleMemTlm> target_sock;

    SimpleMemTlm(sc_core::sc_module_name name,
                 uint32_t size_bytes,
                 double base_latency_ns,
                 double bandwidth_mb_s,
                 bool model_contention = true)
        : sc_core::sc_module(name),
          target_sock("target_sock"),
          mem_(size_bytes, 0),
          base_latency_ns_(base_latency_ns),
          bandwidth_mb_s_(bandwidth_mb_s),
          model_contention_(model_contention),
          next_free_time_(sc_core::SC_ZERO_TIME) {
        target_sock.register_b_transport(this, &SimpleMemTlm::b_transport);
    }

    uint8_t* raw_ptr() { return mem_.data(); }
    size_t   size() const { return mem_.size(); }

    void set_base_latency_ns(double ns) { base_latency_ns_ = ns; }
    void set_bandwidth_mb_s(double mb_s) { bandwidth_mb_s_ = mb_s; }

private:
    void b_transport(tlm::tlm_generic_payload& trans, sc_core::sc_time& delay) {
        const uint32_t addr = static_cast<uint32_t>(trans.get_address());
        const uint32_t len  = trans.get_data_length();
        uint8_t* ptr        = trans.get_data_ptr();

        if (addr + len > mem_.size() || ptr == nullptr) {
            trans.set_response_status(tlm::TLM_ADDRESS_ERROR_RESPONSE);
            return;
        }

        if (trans.is_read()) {
            std::memcpy(ptr, mem_.data() + addr, len);
        } else if (trans.is_write()) {
            std::memcpy(mem_.data() + addr, ptr, len);
        }

        /* Transfer serialization time = len / (BW in bytes/ns) */
        const double bytes_per_ns = (bandwidth_mb_s_ * 1e6) / 1e9;
        const double xfer_ns      = (bytes_per_ns > 0.0) ? (static_cast<double>(len) / bytes_per_ns) : 0.0;

        sc_core::sc_time now = sc_core::sc_time_stamp() + delay;
        sc_core::sc_time queue_wait = sc_core::SC_ZERO_TIME;

        if (model_contention_) {
            if (next_free_time_ > now) {
                queue_wait = next_free_time_ - now;
            }
            const sc_core::sc_time start_t = (next_free_time_ > now) ? next_free_time_ : now;
            next_free_time_ = start_t + sc_core::sc_time(xfer_ns, sc_core::SC_NS);
        }

        delay += queue_wait + sc_core::sc_time(base_latency_ns_ + xfer_ns, sc_core::SC_NS);
        trans.set_response_status(tlm::TLM_OK_RESPONSE);
    }

    std::vector<uint8_t> mem_;
    double               base_latency_ns_;
    double               bandwidth_mb_s_;
    bool                 model_contention_;
    sc_core::sc_time     next_free_time_;
};

}  // namespace u380

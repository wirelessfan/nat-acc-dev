#pragma once
/**
 * @file axi_xbar_tlm.hpp
 * @brief TLM-2.0 AXI Crossbar with unified address decoding and QoS contention hooks.
 */

#include <systemc>
#include <tlm>
#include <tlm_utils/multi_passthrough_initiator_socket.h>
#include <tlm_utils/multi_passthrough_target_socket.h>
#include <cstdint>
#include <vector>

#include "u380_mem_map.hpp"

namespace u380 {

struct AddrRoute {
    uint32_t base;
    uint32_t size;
    size_t   out_port;
};

class AxiXbarTlm : public sc_core::sc_module {
public:
    tlm_utils::multi_passthrough_target_socket<AxiXbarTlm>    in_sock;
    tlm_utils::multi_passthrough_initiator_socket<AxiXbarTlm> out_sock;

    SC_HAS_PROCESS(AxiXbarTlm);

    explicit AxiXbarTlm(sc_core::sc_module_name name)
        : sc_core::sc_module(name), in_sock("in_sock"), out_sock("out_sock") {
        in_sock.register_b_transport(this, &AxiXbarTlm::b_transport);
    }

    void add_route(uint32_t base, uint32_t size, size_t out_port) {
        routes_.push_back(AddrRoute{base, size, out_port});
    }

private:
    void b_transport(int /*in_id*/, tlm::tlm_generic_payload& trans, sc_core::sc_time& delay) {
        const uint32_t addr = static_cast<uint32_t>(trans.get_address());
        for (const auto& r : routes_) {
            if (addr >= r.base && addr < (r.base + r.size)) {
                trans.set_address(addr - r.base);
                /* Interconnect base traversal overhead (1 cycle @ 200 MHz = 5 ns) */
                delay += sc_core::sc_time(5.0, sc_core::SC_NS);
                out_sock[r.out_port]->b_transport(trans, delay);
                trans.set_address(addr);
                return;
            }
        }
        trans.set_response_status(tlm::TLM_ADDRESS_ERROR_RESPONSE);
    }

    std::vector<AddrRoute> routes_;
};

}  // namespace u380

#pragma once
/**
 * @file sdio_wifi_tlm.hpp
 * @brief SDIO Wi-Fi Host Controller TLM-2.0 Extension Skeleton.
 *
 * Ready for future expansion:
 *   - WiFi <-> USB RNDIS local bridge traffic (PKT_META_FLAG_LOCAL_BRIDGE, zero NAT)
 *   - WiFi <-> Cellular NAT traffic
 *   - 620 Kpps burst flood injection to verify 200 Kpps LAN Rx Ring Policer
 */

#include <systemc>
#include <tlm>
#include <tlm_utils/simple_initiator_socket.h>
#include <tlm_utils/simple_target_socket.h>
#include <cstdint>

#include "perfetto_tracer.hpp"
#include "u380_mem_map.hpp"

namespace u380 {

class SdioWifiTlm : public sc_core::sc_module {
public:
    tlm_utils::simple_target_socket<SdioWifiTlm>    cfg_sock;
    tlm_utils::simple_initiator_socket<SdioWifiTlm> axi_sock;
    sc_core::sc_out<bool>                           irq_rx;

    SC_HAS_PROCESS(SdioWifiTlm);

    explicit SdioWifiTlm(sc_core::sc_module_name name)
        : sc_core::sc_module(name),
          cfg_sock("cfg_sock"),
          axi_sock("axi_sock"),
          irq_rx("irq_rx") {
        cfg_sock.register_b_transport(this, &SdioWifiTlm::cfg_b_transport);
    }

private:
    void cfg_b_transport(tlm::tlm_generic_payload& trans, sc_core::sc_time& delay) {
        /* TODO: Add SDMA/ADMA descriptor & 512B block transfer regs when enabling Wi-Fi */
        delay += sc_core::sc_time(5.0, sc_core::SC_NS);
        trans.set_response_status(tlm::TLM_OK_RESPONSE);
    }
};

}  // namespace u380

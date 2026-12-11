#pragma once
/**
 * @file cellular_dtd_tlm.hpp
 * @brief Cellular DPU / DTD Engine TLM-2.0 Skeleton (5G NR RedCap + Multi-PDN/IMS ready).
 *
 * Receives UL DTD doorbells from N22 (CID/PDN_ID tagged) and records DTD TX spans.
 * Extension point: add DL 220 Mbps DTD RX generator + high-priority IMS voice queue (CID != 0).
 */

#include <systemc>
#include <tlm>
#include <tlm_utils/simple_initiator_socket.h>
#include <tlm_utils/simple_target_socket.h>
#include <cstdint>
#include <sstream>

#include "perfetto_tracer.hpp"
#include "u380_mem_map.hpp"

namespace u380 {

struct CellDtdDoorbell {
    uint32_t ddr_addr;  /* 0x00: HyperRAM uni-netbuf address */
    uint32_t pkt_bytes; /* 0x04: Total bytes in DTD chain */
    uint32_t cid_pdn;   /* 0x08: 0 = Internet Data PDN, 1 = IMS Voice (Bypass NAT) */
    uint32_t kick;      /* 0x0C: W1P doorbell */
};

class CellularDtdTlm : public sc_core::sc_module {
public:
    tlm_utils::simple_target_socket<CellularDtdTlm>    cfg_sock;
    tlm_utils::simple_initiator_socket<CellularDtdTlm> axi_sock;
    sc_core::sc_out<bool>                              irq_dl_rx;

    SC_HAS_PROCESS(CellularDtdTlm);

    explicit CellularDtdTlm(sc_core::sc_module_name name)
        : sc_core::sc_module(name),
          cfg_sock("cfg_sock"),
          axi_sock("axi_sock"),
          irq_dl_rx("irq_dl_rx") {
        cfg_sock.register_b_transport(this, &CellularDtdTlm::cfg_b_transport);
        SC_THREAD(tx_consume_thread);
    }

private:
    void cfg_b_transport(tlm::tlm_generic_payload& trans, sc_core::sc_time& delay) {
        const uint32_t off = static_cast<uint32_t>(trans.get_address());
        uint32_t* ptr      = reinterpret_cast<uint32_t*>(trans.get_data_ptr());
        if (off >= sizeof(CellDtdDoorbell) || (off & 3U) != 0U || trans.get_data_length() != 4U) {
            trans.set_response_status(tlm::TLM_ADDRESS_ERROR_RESPONSE);
            return;
        }
        if (trans.is_write()) {
            const uint32_t val = *ptr;
            if (off == 0x00U) db_.ddr_addr  = val;
            if (off == 0x04U) db_.pkt_bytes = val;
            if (off == 0x08U) db_.cid_pdn   = val;
            if (off == 0x0CU && (val & 1U)) tx_ev_.notify(delay);
        } else if (trans.is_read()) {
            *ptr = 0U;
        }
        delay += sc_core::sc_time(5.0, sc_core::SC_NS);
        trans.set_response_status(tlm::TLM_OK_RESPONSE);
    }

    void tx_consume_thread() {
        irq_dl_rx.write(false);
        while (true) {
            wait(tx_ev_);
            const double t0_ns = sc_core::sc_time_stamp().to_seconds() * 1e9;
            /* Simulate Modem DPU descriptor fetch + air-interface enqueue (~15 us) */
            wait(sc_core::sc_time(15.0, sc_core::SC_US));
            const double t1_ns = sc_core::sc_time_stamp().to_seconds() * 1e9;

            std::ostringstream args;
            args << "{\"bytes\":" << db_.pkt_bytes << ",\"cid\":" << db_.cid_pdn << "}";
            PerfettoTracer::instance().add_span(
                TraceLane::CELL_DTD, "DTD_OUT_Enqueue", "dtd",
                t0_ns, t1_ns - t0_ns, args.str());
        }
    }

    CellDtdDoorbell   db_{};
    sc_core::sc_event tx_ev_;
};

}  // namespace u380

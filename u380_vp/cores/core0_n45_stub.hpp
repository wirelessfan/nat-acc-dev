#pragma once
/**
 * @file core0_n45_stub.hpp
 * @brief Core0 (Andes N45: PS + AP Control Plane) Stub / ISS Mount Point.
 *
 * Day-1 behavior: populates 256 KB NAT Hot Table in HyperRAM and 256 B Client Table in SRAM
 * as the Single-Writer (Core0), then idles without disturbing Core2 (N22).
 *
 * TODO (Phase 2): Replace this stub with RISC-V VP++ RV64GC/RV32GC ISS running real FreeRTOS ELF.
 */

#include <systemc>
#include <tlm>
#include <tlm_utils/simple_initiator_socket.h>
#include <cstdint>
#include <cstring>

#include "nat_dataplane_spec_v06_3.h"
#include "u380_mem_map.hpp"

namespace u380 {

class Core0N45Stub : public sc_core::sc_module {
public:
    tlm_utils::simple_initiator_socket<Core0N45Stub> axi_sock;

    SC_HAS_PROCESS(Core0N45Stub);

    explicit Core0N45Stub(sc_core::sc_module_name name)
        : sc_core::sc_module(name), axi_sock("axi_sock") {
        SC_THREAD(boot_init_thread);
    }

private:
    void axi_write(uint32_t addr, const void* data, uint32_t len) {
        tlm::tlm_generic_payload tr;
        tr.set_command(tlm::TLM_WRITE_COMMAND);
        tr.set_address(addr);
        tr.set_data_ptr(const_cast<uint8_t*>(reinterpret_cast<const uint8_t*>(data)));
        tr.set_data_length(len);
        tr.set_streaming_width(len);
        sc_core::sc_time d = sc_core::SC_ZERO_TIME;
        axi_sock->b_transport(tr, d);
    }

    void boot_init_thread() {
        /* 1. Seed sample Client 0 (USB RNDIS host) in On-Chip 256 B Client Table */
        nat_client_entry_t cli{};
        cli.lan_ip     = 0xC0A8010CU; /* 192.168.1.12 */
        cli.client_gen = 1U;
        cli.flags      = 1U;          /* Valid */
        cli.dst_port   = DP_PORT_USB_RNDIS;
        axi_write(ONCHIP_SRAM_BASE + SRAM_CLIENT_OFFSET, &cli, sizeof(cli));

        /* 2. Seed sample valid 32B NAT Hot Entries in 256 KB HyperRAM table */
        for (uint16_t idx = 0; idx < 64U; ++idx) {
            nat_hot_entry_t e{};
            e.flags       = NAT_FLAG_VALID | NAT_FLAG_ESTABLISHED | (NAT_PROTO_TCP << NAT_FLAG_PROTO_SHIFT);
            e.client_idx  = 0U;
            e.client_gen  = 1U;
            e.port_gen    = static_cast<uint8_t>(idx & 3U);
            e.lan_port    = static_cast<uint16_t>(50000U + idx);
            e.remote_port = 443U;
            e.remote_ip   = 0x08080808U;
            e.next_idx    = 0xFFFFU;
            axi_write(DDR_NAT_HOT_BASE + (static_cast<uint32_t>(idx) << 5), &e, sizeof(e));
        }
    }
};

}  // namespace u380

#pragma once
/**
 * @file core0_n45_stub.hpp
 * @brief Core0 (Andes N45: PS + AP Control Plane) Stub / ISS Mount Point.
 *
 * Day-1 behavior: populates 256 KB NAT Hot Table in HyperRAM and 256 B Client Table in SRAM
 * as the Single-Writer (Core0), then handles completed UL buffers during replay & bidi replay.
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
#include "ul_replay.hpp"
#include "bidi_replay.hpp"
#include "perfetto_tracer.hpp"

namespace u380 {

class Core0N45Stub : public sc_core::sc_module {
public:
    UlReplay* replay = nullptr;
    BidiReplay* bidi = nullptr;
    sc_core::sc_event bidi_ready_;
    tlm_utils::simple_initiator_socket<Core0N45Stub> axi_sock;

    SC_HAS_PROCESS(Core0N45Stub);

    explicit Core0N45Stub(sc_core::sc_module_name name, double freq_mhz = 614.0)
        : sc_core::sc_module(name), axi_sock("axi_sock"), cycle_(1000.0 / freq_mhz, sc_core::SC_NS) {
        SC_THREAD(boot_init_thread);
    }

private:
    const sc_core::sc_time cycle_;

    void axi_write(uint32_t addr, const void* data, uint32_t len) {
        tlm::tlm_generic_payload tr;
        tr.set_command(tlm::TLM_WRITE_COMMAND);
        tr.set_address(addr);
        tr.set_data_ptr(const_cast<uint8_t*>(reinterpret_cast<const uint8_t*>(data)));
        tr.set_data_length(len);
        tr.set_streaming_width(len);
        sc_core::sc_time d = sc_core::SC_ZERO_TIME;
        axi_sock->b_transport(tr, d);
        if (tr.is_response_error()) SC_REPORT_FATAL("Core0", "Initialization write failed");
        if (replay || bidi) {
            // One issue cycle per blocking boot write, completion sampled on a core edge.
            const auto cycles = (d.value() + cycle_.value() - 1) / cycle_.value();
            wait(sc_core::sc_time::from_value((cycles + 1) * cycle_.value()));
        }
    }

    void seed_replay();
    void seed_bidi();

    void boot_init_thread() {
        if (bidi) {
            seed_bidi();
            PerfettoTracer::instance().add_span(TraceLane::N45_CORE0, "N45_Seed_Bidi", "n45",
                0.0, sc_core::sc_time_stamp().to_seconds() * 1e9);
            bidi_ready_.notify(sc_core::SC_ZERO_TIME);
            while (true) {
                wait(bidi->chain_ready);
                const auto index = bidi->chain_index;
                auto& packet = bidi->packets.at(index);
                wait(sc_core::sc_time(bidi->timing.dtd_us, sc_core::SC_US));
                packet.end = sc_core::sc_time_stamp();
                packet.dtd_wait = packet.end - packet.submitted;
                ++bidi->n45_events;
                PerfettoTracer::instance().add_span(
                    TraceLane::N45_CORE0, "N45_UL_Chain", "n45_chain",
                    packet.buffer_ready.to_seconds() * 1e9,
                    (packet.end - packet.buffer_ready).to_seconds() * 1e9,
                    "{\"packet\":" + std::to_string(index) + "}");
                bidi->chain_done.notify(sc_core::SC_ZERO_TIME);
            }
        }
        if (replay) {
            seed_replay();
            PerfettoTracer::instance().add_span(TraceLane::N45_CORE0, "N45_Seed", "n45",
                0.0, sc_core::sc_time_stamp().to_seconds() * 1e9);
            replay->ready.notify(sc_core::SC_ZERO_TIME);
            while (true) {
                wait(replay->chain_ready);
                const auto index = replay->chain_index;
                auto& packet = replay->packets.at(index);
                wait(sc_core::sc_time(replay->timing.dtd_us, sc_core::SC_US));
                packet.end = sc_core::sc_time_stamp();
                PerfettoTracer::instance().add_span(
                    TraceLane::N45_CORE0, "N45_UL_Chain", "n45_chain",
                    packet.buffer_ready.to_seconds() * 1e9,
                    (packet.end - packet.buffer_ready).to_seconds() * 1e9,
                    "{\"packet\":" + std::to_string(index) + "}");
                replay->chain_done.notify(sc_core::SC_ZERO_TIME);
            }
        }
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

#pragma once
/**
 * @file cellular_dtd_tlm.hpp
 * @brief Cellular DPU / DTD Engine TLM-2.0 Skeleton (5G NR RedCap + Multi-PDN/IMS ready).
 *
 * Receives UL DTD doorbells from N22 (CID/PDN_ID tagged) and records DTD TX spans.
 * Supports both UlReplay (UL-only) and BidiReplay (concurrent UL+DL with DTD/N45 backpressure).
 */

#include <systemc>
#include <tlm>
#include <tlm_utils/simple_initiator_socket.h>
#include <tlm_utils/simple_target_socket.h>
#include <cstdint>
#include <deque>
#include <functional>
#include <vector>
#include <sstream>

#include "perfetto_tracer.hpp"
#include "u380_mem_map.hpp"
#include "ul_replay.hpp"
#include "bidi_replay.hpp"

namespace u380 {

struct CellDtdDoorbell {
    uint32_t ddr_addr;  /* 0x00: HyperRAM uni-netbuf address */
    uint32_t pkt_bytes; /* 0x04: Total bytes in DTD chain */
    uint32_t cid_pdn;   /* 0x08: 0 = Internet Data PDN, 1 = IMS Voice (Bypass NAT) */
    uint32_t kick;      /* 0x0C: W1P doorbell */
};

struct RndisDtdHook {
    double chain_us = 3.0;
    uint32_t depth = 2U;
    volatile uint32_t* pkt_idx_ptr = nullptr;
    volatile uint32_t* retired_ptr = nullptr;
    uint32_t submitted = 0U;
    uint32_t retired = 0U;
    std::function<void(uint32_t pkt_idx, const std::vector<uint8_t>& l3)> on_retired;
};

class CellularDtdTlm : public sc_core::sc_module {
public:
    UlReplay*     replay    = nullptr;
    BidiReplay*   bidi      = nullptr;
    RndisDtdHook* rndis_dtd = nullptr;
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
    struct Descriptor {
        CellDtdDoorbell db;
        size_t index;
        sc_core::sc_time ready;
    };
    std::deque<Descriptor> pending_;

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
            if (off == 0x0CU && (val & 1U)) {
                const auto ready = sc_core::sc_time_stamp() + delay;
                size_t pkt_idx = 0;
                if (replay) {
                    if (replay->submitted - replay->retired >= replay->timing.depth)
                        SC_REPORT_FATAL("DTD", "Descriptor FIFO overflow");
                    ++replay->submitted;
                    pkt_idx = replay->current;
                    replay->packets.at(pkt_idx).submitted = ready;
                } else if (bidi) {
                    if (bidi->ul_submitted - bidi->ul_retired >= bidi->timing.depth)
                        SC_REPORT_FATAL("DTD", "Bidi descriptor FIFO overflow");
                    ++bidi->ul_submitted;
                    pkt_idx = bidi->dtd_pkt_idx_ptr ? size_t(*bidi->dtd_pkt_idx_ptr) : bidi->current_ul_idx;
                    bidi->packets.at(pkt_idx).submitted = ready;
                } else if (rndis_dtd) {
                    if (rndis_dtd->submitted - rndis_dtd->retired >= rndis_dtd->depth)
                        SC_REPORT_FATAL("DTD", "RNDIS descriptor FIFO overflow");
                    ++rndis_dtd->submitted;
                    pkt_idx = rndis_dtd->pkt_idx_ptr ? size_t(*rndis_dtd->pkt_idx_ptr) : size_t(rndis_dtd->submitted - 1U);
                }
                pending_.push_back({db_, pkt_idx, ready});
                tx_ev_.notify(sc_core::SC_ZERO_TIME);
            }
        } else if (trans.is_read()) {
            *ptr = 0U;
        }
        delay += sc_core::sc_time(5.0, sc_core::SC_NS);
        trans.set_response_status(tlm::TLM_OK_RESPONSE);
    }

    void tx_consume_thread() {
        irq_dl_rx.write(false);
        while (true) {
            while (pending_.empty()) wait(tx_ev_);
            const auto descriptor = pending_.front();
            pending_.pop_front();
            if (descriptor.ready > sc_core::sc_time_stamp())
                wait(descriptor.ready - sc_core::sc_time_stamp());
            const auto& db = descriptor.db;
            const double t0_ns = sc_core::sc_time_stamp().to_seconds() * 1e9;
            if (replay) {
                if (db.pkt_bytes == 0 || db.pkt_bytes > 1500)
                    SC_REPORT_FATAL("DTD", "Invalid IPv4 packet length");
                auto& packet = replay->packets.at(descriptor.index);
                packet.dtd_start = sc_core::sc_time_stamp();
                packet.payload.resize(db.pkt_bytes);
                tlm::tlm_generic_payload read;
                read.set_command(tlm::TLM_READ_COMMAND);
                read.set_address(db.ddr_addr);
                read.set_data_ptr(packet.payload.data());
                read.set_data_length(db.pkt_bytes);
                read.set_streaming_width(db.pkt_bytes);
                sc_core::sc_time delay = sc_core::SC_ZERO_TIME;
                axi_sock->b_transport(read, delay);
                if (read.is_response_error()) SC_REPORT_FATAL("DTD", "HyperRAM read failed");
                wait(delay);
                packet.buffer_ready = sc_core::sc_time_stamp();
                replay->chain_index = descriptor.index;
                replay->chain_ready.notify(sc_core::SC_ZERO_TIME);
                wait(replay->chain_done);
            } else if (bidi) {
                if (db.pkt_bytes == 0 || db.pkt_bytes > 1500)
                    SC_REPORT_FATAL("DTD", "Invalid IPv4 packet length in bidi");
                auto& packet = bidi->packets.at(descriptor.index);
                packet.out_l3.resize(db.pkt_bytes);
                tlm::tlm_generic_payload read;
                read.set_command(tlm::TLM_READ_COMMAND);
                read.set_address(db.ddr_addr);
                read.set_data_ptr(packet.out_l3.data());
                read.set_data_length(db.pkt_bytes);
                read.set_streaming_width(db.pkt_bytes);
                sc_core::sc_time delay = sc_core::SC_ZERO_TIME;
                axi_sock->b_transport(read, delay);
                if (read.is_response_error()) SC_REPORT_FATAL("DTD", "HyperRAM read failed in bidi");
                wait(delay);
                packet.buffer_ready = sc_core::sc_time_stamp();
                ++bidi->dtd_events;
                bidi->chain_index = descriptor.index;
                bidi->chain_ready.notify(sc_core::SC_ZERO_TIME);
                wait(bidi->chain_done);
            } else if (rndis_dtd) {
                if (db.pkt_bytes == 0 || db.pkt_bytes > 1500)
                    SC_REPORT_FATAL("DTD", "Invalid IPv4 packet length in RNDIS replay");
                std::vector<uint8_t> buf(db.pkt_bytes);
                tlm::tlm_generic_payload read;
                read.set_command(tlm::TLM_READ_COMMAND);
                read.set_address(db.ddr_addr);
                read.set_data_ptr(buf.data());
                read.set_data_length(db.pkt_bytes);
                read.set_streaming_width(db.pkt_bytes);
                sc_core::sc_time delay = sc_core::SC_ZERO_TIME;
                axi_sock->b_transport(read, delay);
                if (read.is_response_error()) SC_REPORT_FATAL("DTD", "HyperRAM read failed in RNDIS replay");
                wait(delay);
                if (rndis_dtd->chain_us > 0.0) {
                    wait(sc_core::sc_time(rndis_dtd->chain_us, sc_core::SC_US));
                }
                ++rndis_dtd->retired;
                if (rndis_dtd->retired_ptr) *rndis_dtd->retired_ptr = rndis_dtd->retired;
                if (rndis_dtd->on_retired) rndis_dtd->on_retired(uint32_t(descriptor.index), buf);
            } else {
                // Synthetic USB mode models an entire 16 KiB batch per kick.
                wait(sc_core::sc_time(15.0, sc_core::SC_US));
            }
            const double t1_ns = sc_core::sc_time_stamp().to_seconds() * 1e9;

            std::ostringstream args;
            args << "{\"bytes\":" << db.pkt_bytes << ",\"cid\":" << db.cid_pdn
                 << ",\"packet\":" << descriptor.index << ",\"addr\":" << db.ddr_addr << "}";
            PerfettoTracer::instance().add_span(
                TraceLane::CELL_DTD, "DTD_OUT_Enqueue", "dtd",
                t0_ns, t1_ns - t0_ns, args.str());
            if (replay) {
                ++replay->retired;
                replay->dtd_done.notify(sc_core::SC_ZERO_TIME);
            } else if (bidi) {
                ++bidi->ul_retired;
                if (bidi->dtd_retired_ptr) *bidi->dtd_retired_ptr = uint32_t(bidi->ul_retired);
                bidi->dtd_done.notify(sc_core::SC_ZERO_TIME);
            }
        }
    }

    CellDtdDoorbell   db_{};
    sc_core::sc_event tx_ev_;
};

}  // namespace u380

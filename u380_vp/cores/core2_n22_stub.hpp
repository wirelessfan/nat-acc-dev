#pragma once
/**
 * @file core2_n22_stub.hpp
 * @brief Core2 (Andes N22) V0.6.3 Behavioral Pipeline Model / ISS Mount Point.
 *
 * V0.6.3 Upgrade: Parameterized N-Set x M-Way SoA Software Elephant-Flow Cache (default 16x4=64)
 *   - S1: Batch deduplication + local SoA lookup
 *   - M == 0 (warm iperf/Speedtest/FTP/Netdisk): 0 DMA1 kicks, 0 IRQ1, 0 HyperRAM NAT reads!
 *   - M >= 1 (cold / mixed / P4): Snapshot set_inv_gen BEFORE kicking DMA1, overlap S2 + Hit S3
 *     with DMA1 prefetch, promote via dual admission (batch freq>=2 OR FLT<=20ms), evict via
 *     Dead-Slot-First + 1-bit Clock, then kick DMA2 in-order for the whole 16KB batch.
 */

#include <systemc>
#include <tlm>
#include <tlm_utils/simple_initiator_socket.h>
#include <cstdint>
#include <cmath>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include "nat_dataplane_spec_v06_3.h"
#include "perfetto_tracer.hpp"
#include "u380_mem_map.hpp"
#include "ul_replay.hpp"
#include "bidi_replay.hpp"

namespace u380 {

class Core2N22Stub : public sc_core::sc_module {
public:
    UlReplay* replay = nullptr;
    BidiReplay* bidi = nullptr;
    sc_core::sc_event* bidi_ready = nullptr;
    std::vector<uint32_t> dma_program;
    tlm_utils::simple_initiator_socket<Core2N22Stub> axi_sock;
    sc_core::sc_in<bool>                             irq_usb_rx;
    sc_core::sc_in<uint32_t>                         usb_rx_bank;
    sc_core::sc_in<bool>                             irq1_dma1_done;
    sc_core::sc_in<bool>                             irq2_dma2_done;

    SC_HAS_PROCESS(Core2N22Stub);

    explicit Core2N22Stub(sc_core::sc_module_name name, double freq_mhz = 200.0)
        : sc_core::sc_module(name),
          axi_sock("axi_sock"),
          irq_usb_rx("irq_usb_rx"),
          usb_rx_bank("usb_rx_bank"),
          irq1_dma1_done("irq1_dma1_done"),
          irq2_dma2_done("irq2_dma2_done"),
          cyc_ns_(1000.0 / freq_mhz) {
        std::memset(&sw_cache_, 0, sizeof(sw_cache_));
        std::memset(&inv_ctrl_shadow_, 0, sizeof(inv_ctrl_shadow_));
        SC_THREAD(dataplane_loop);
    }

private:
    UlPacket* active_ = nullptr;

    // The VP resolves time to ps. Round a response to the next core sampling
    // edge, treating an already rounded edge as exact (notably at 225 MHz).
    sc_core::sc_time sample_delay(sc_core::sc_time delay, unsigned stride = 1) const {
        const double period = cyc_ns_ * stride;
        const auto ticks = std::floor(delay.to_seconds() * 1e9 / period);
        const sc_core::sc_time edge(ticks * period, sc_core::SC_NS);
        return edge >= delay ? edge : sc_core::sc_time((ticks + 1) * period, sc_core::SC_NS);
    }

    void mmio_write32(uint32_t addr, uint32_t val) {
        axi_transfer(tlm::TLM_WRITE_COMMAND, addr, &val, sizeof(val));
    }

    void axi_read_bytes(uint32_t addr, void* dst, uint32_t len) {
        axi_transfer(tlm::TLM_READ_COMMAND, addr, dst, len);
    }

    void axi_transfer(tlm::tlm_command command, uint32_t addr, void* data, uint32_t len) {
        tlm::tlm_generic_payload tr;
        tr.set_command(command);
        tr.set_address(addr);
        tr.set_data_ptr(static_cast<uint8_t*>(data));
        tr.set_data_length(len);
        tr.set_streaming_width(len);
        sc_core::sc_time d = sc_core::SC_ZERO_TIME;
        const auto issue = sc_core::sc_time_stamp();
        axi_sock->b_transport(tr, d);
        if (tr.is_response_error()) SC_REPORT_FATAL("Core2", "AXI transfer failed");
        if (active_) {
            const auto spent = sc_core::sc_time_stamp() - issue;
            const auto response = sample_delay(spent + d);
            if (addr >= DMA1_NAT_MMIO_BASE) active_->mmio += response;
            else active_->memory += response;
            d = response - spent;
        }
        wait(d);
    }

    void kick_dma1_subbatch(uint32_t dst_addr, const uint16_t* indices, uint32_t count) {
        mmio_write32(DMA1_NAT_MMIO_BASE + offsetof(nat_prefetch_dma_regs_t, tcm_dst_base), dst_addr);
        mmio_write32(DMA1_NAT_MMIO_BASE + offsetof(nat_prefetch_dma_regs_t, batch_count), count & 0xFU);
        for (uint32_t k = 0; k < 4U; ++k) {
            const uint32_t lo = ((2U * k) < count) ? (indices[2U * k] & NAT_CH1_IDX_MASK) : 0U;
            const uint32_t hi = ((2U * k + 1U) < count) ? (indices[2U * k + 1U] & NAT_CH1_IDX_MASK) : 0U;
            mmio_write32(DMA1_NAT_MMIO_BASE + offsetof(nat_prefetch_dma_regs_t, idx_pack) + (k * 4U),
                         lo | (hi << 16));
        }
        mmio_write32(DMA1_NAT_MMIO_BASE + offsetof(nat_prefetch_dma_regs_t, ctrl),
                     NAT_CH1_CTRL_IRQ_EN | NAT_CH1_CTRL_START);
    }

    void run_cpu_stage(const std::string& name, uint32_t cycles) {
        const double t0 = sc_core::sc_time_stamp().to_seconds() * 1e9;
        wait(sc_core::sc_time(static_cast<double>(cycles) * cyc_ns_, sc_core::SC_NS));
        const double t1 = sc_core::sc_time_stamp().to_seconds() * 1e9;
        PerfettoTracer::instance().add_span(TraceLane::N22_CORE2, name, "n22", t0, t1 - t0);
    }

    void replay_loop(uint32_t pp_base);
    void bidi_replay_loop(uint32_t pp_base);
    void execute_dma(uint32_t base, uint32_t first, uint32_t second,
                     uint32_t length, uint32_t client);
    void wait_dma(sc_core::sc_in<bool>& irq, bool first);
    sc_core::sc_time wait_completion(const sc_core::sc_event& done, bool spin, const char* name);
    void wake_task();
    uint32_t acquire_slot();
    nat_hot_entry_t prefetch_entry(uint16_t idx, uint32_t pp_base);
    const char* forward_frame(uint32_t frame_len, uint32_t pp_base);

    void send_to_dtd(uint32_t src, uint32_t dst, uint32_t length, uint32_t client) {
        if (!dma_program.empty()) {
            execute_dma(DMA2_SG_MMIO_BASE, src, dst, length, client);
            return;
        }
        mmio_write32(DMA2_SG_MMIO_BASE + 0x08U, src);
        mmio_write32(DMA2_SG_MMIO_BASE + 0x0CU, dst);
        mmio_write32(DMA2_SG_MMIO_BASE + 0x10U, length);
        mmio_write32(DMA2_SG_MMIO_BASE + 0x14U, client);
        mmio_write32(DMA2_SG_MMIO_BASE + 0x00U, 0x3U);
        wait_dma(irq2_dma2_done, false);
        mmio_write32(DMA2_SG_MMIO_BASE + 0x04U, 0x2U);
        mmio_write32(CELL_DTD_MMIO_BASE + 0x00U, dst);
        mmio_write32(CELL_DTD_MMIO_BASE + 0x04U, length);
        mmio_write32(CELL_DTD_MMIO_BASE + 0x08U, 0U);
        mmio_write32(CELL_DTD_MMIO_BASE + 0x0CU, 1U);
    }

    void dataplane_loop() {
        if (replay) wait(replay->ready);
        else if (bidi && bidi_ready) wait(*bidi_ready);
        else wait(sc_core::sc_time(2.0, sc_core::SC_US));
        mmio_write32(DMA1_NAT_MMIO_BASE + offsetof(nat_prefetch_dma_regs_t, hot_table_base),
                     DDR_NAT_HOT_BASE);
        mmio_write32(DMA1_NAT_MMIO_BASE + offsetof(nat_prefetch_dma_regs_t, ctrl),
                     NAT_CH1_CTRL_IRQ_EN);

        /* Simulate realistic 16KB batch: 11 x 1500B packets across 2 elephant flows (idx 0, 1) */
        const uint16_t batch_idx[11] = {0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1};
        const uint16_t pkt_len       = 1500U;
        const uint32_t pp_base =
            (NAT_CH1_DST_IS_DLM_SLV != 0U) ? (N22_DLM_BASE + N22_NAT_PP_OFFSET)
                                           : (ONCHIP_SRAM_BASE + SRAM_PP_FALLBACK_OFF);
        if (bidi) {
            bidi_replay_loop(pp_base);
            return;
        }
        if (replay) {
            replay_loop(pp_base);
            return;
        }

        while (true) {
            if (!irq_usb_rx.read()) {
                wait(irq_usb_rx.posedge_event());
            }
            const uint32_t bank = usb_rx_bank.read();
            const uint32_t usb_src =
                N22_DLM_BASE + ((bank == 0U) ? N22_USB_PING_OFFSET : N22_USB_PONG_OFFSET);
            const uint16_t cur_tick_10ms =
                static_cast<uint16_t>(sc_core::sc_time_stamp().to_seconds() * 100.0) + 1U;

            /* Snapshot shared SRAM set_inv_gen[] BEFORE kicking DMA1 */
            axi_read_bytes(ONCHIP_SRAM_BASE + SRAM_SW_INV_GEN_OFF,
                           &inv_ctrl_shadow_, sizeof(inv_ctrl_shadow_));

            /* S1: Scan headers + SoA SW cache lookup + deduplicate Misses */
            std::vector<uint16_t> miss_uniq;
            std::vector<uint32_t> miss_gen_snap;
            std::unordered_map<uint16_t, uint32_t> freq;
            uint32_t hit_cnt = 0;

            for (uint16_t idx : batch_idx) {
                freq[idx]++;
                if (nat_sw_cache_lookup(&sw_cache_, &inv_ctrl_shadow_, idx) != nullptr) {
                    hit_cnt++;
                } else if (freq[idx] == 1U) {
                    miss_uniq.push_back(idx);
                    const uint32_t generation = inv_ctrl_shadow_.set_inv_gen[idx & (NAT_SW_ELEPHANT_SETS - 1U)];
                    miss_gen_snap.push_back(generation);
                }
            }

            if (miss_uniq.empty()) {
                /* All Hit: ZERO DMA1, ZERO IRQ1, ZERO HyperRAM NAT reads! */
                run_cpu_stage("S1_SoACache_Hit_11pkts", 275U + 12U * 11U);
                run_cpu_stage("S2_S3_LocalNAT_ZeroDMA1", 1375U);
            } else {
                run_cpu_stage("S1_HdrScan_MissUniq" + std::to_string(miss_uniq.size()), 275U + 12U * 11U);

                const uint32_t cnt = std::min<uint32_t>(
                    static_cast<uint32_t>(miss_uniq.size()), NAT_CH1_BATCH_MAX);
                kick_dma1_subbatch(pp_base, miss_uniq.data(), cnt);

                /* Overlap S2 + any already-Hit packets' S3 while DMA1 is in flight */
                run_cpu_stage("S2_SplitNetbuf_PlusHitS3", 720U + hit_cnt * 110U);

                if (!irq1_dma1_done.read()) {
                    wait(irq1_dma1_done.posedge_event());
                }
                mmio_write32(DMA1_NAT_MMIO_BASE + offsetof(nat_prefetch_dma_regs_t, status),
                             NAT_CH1_STAT_DONE);

                /* Re-read inv_ctrl before inserting to guard against concurrent Core0 delete */
                axi_read_bytes(ONCHIP_SRAM_BASE + SRAM_SW_INV_GEN_OFF,
                               &inv_ctrl_shadow_, sizeof(inv_ctrl_shadow_));

                for (uint32_t i = 0; i < cnt; ++i) {
                    const uint16_t idx = miss_uniq[i];
                    if (nat_sw_cache_should_promote(freq[idx], 0U, cur_tick_10ms, pkt_len)) {
                        nat_hot_entry_t fetched{};
                        axi_read_bytes(pp_base + (i << 5), &fetched, sizeof(fetched));
                        nat_sw_cache_insert(&sw_cache_, &inv_ctrl_shadow_,
                                            idx, miss_gen_snap[i], &fetched);
                    }
                }

                run_cpu_stage("S3_MissNAT_Rewrite_Promote", (11U - hit_cnt) * 110U);
            }

            /* Kick DMA2 in-order once all 11 packets in batch are rewritten */
            const uint32_t ddr_dst = DDR_PKT_POOL_BASE + (bank * 16384U);
            send_to_dtd(usb_src, ddr_dst, 16384U, 0U);
        }
    }

    double                  cyc_ns_;
    nat_sw_elephant_cache_t sw_cache_;
    nat_sw_cache_inv_ctrl_t inv_ctrl_shadow_;
};

}  // namespace u380

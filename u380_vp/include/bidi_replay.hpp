#pragma once

#include <systemc>
#include <cstdint>
#include <iosfwd>
#include <string>
#include <vector>

#include "nat_dataplane_spec_v06_3.h"
#include "u380_mem_map.hpp"
#include "ul_replay.hpp"

namespace u380 {

struct StaticRuleSeed {
    uint16_t wan_port;
    uint16_t lan_port;
    uint8_t  client_idx;
    uint8_t  protocol;
};

struct BidiPacket {
    char dir = 'U'; /* 'U' = UL (LAN->WAN), 'D' = DL (WAN->LAN) */
    uint64_t arrival_us = 0;
    std::vector<uint8_t> frame;
    const char* action = nullptr;
    std::vector<uint8_t> out_l3;
    sc_core::sc_time start, end;
    sc_core::sc_time submitted, buffer_ready;
    sc_core::sc_time queue_wait, dma1_wait, dma2_wait, dtd_wait;
    bool overflow_hit = false;
};

struct BidiReplay {
    static constexpr unsigned slot_bytes = 2048;
    static constexpr unsigned dl_slots   = 8;
    ReplayTiming timing;
    uint32_t wan_ip = 0;
    std::vector<UlFlow> flows;
    std::vector<StaticRuleSeed> static_rules;
    std::vector<BidiPacket> packets;
    std::ostream& results;
    size_t completed = 0;
    uint32_t overflow_seeded = 0;

    /* Independent UL DTD + N45 chain synchronization & contention counters */
    size_t current_ul_idx = 0;
    volatile uint32_t* dtd_pkt_idx_ptr = nullptr;
    volatile uint32_t* dtd_retired_ptr = nullptr;
    size_t ul_submitted = 0;
    size_t ul_retired = 0;
    size_t chain_index = 0;
    uint64_t dtd_events = 0;
    uint64_t n45_events = 0;
    uint64_t preemptions = 0;
    sc_core::sc_event chain_ready;
    sc_core::sc_event chain_done;
    sc_core::sc_event dtd_done;

    /* Non-overlapping HyperRAM packet pool partitioning for UL and DL */
    uint32_t ul_pool_base()  const { return DDR_PKT_POOL_BASE; }
    uint32_t ul_pool_bytes() const { return uint32_t(timing.depth) * slot_bytes; }
    uint32_t dl_pool_base()  const { return DDR_PKT_POOL_BASE + ul_pool_bytes(); }
    uint32_t dl_pool_bytes() const { return dl_slots * slot_bytes; }

    uint32_t ul_slot_addr(size_t seq) const {
        const uint32_t addr = DDR_PKT_POOL_BASE + uint32_t(seq % timing.depth) * slot_bytes;
        if (addr + slot_bytes > dl_pool_base()) {
            SC_REPORT_FATAL("BidiReplay", "UL slot address overlaps DL pool");
        }
        return addr;
    }

    uint32_t dl_slot_addr(size_t seq) const {
        const uint32_t base = dl_pool_base();
        const uint32_t addr = base + uint32_t(seq % dl_slots) * slot_bytes;
        if (addr < base || addr + slot_bytes > HYPERRAM_BASE + HYPERRAM_SIZE) {
            SC_REPORT_FATAL("BidiReplay", "DL slot address out of HyperRAM bounds");
        }
        return addr;
    }

    BidiReplay(std::istream& input, std::ostream& output);
};

}  // namespace u380

#pragma once

#include <systemc>
#include <cstdint>
#include <iosfwd>
#include <string>
#include <vector>

#include "nat_dataplane_spec_v06_3.h"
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
    size_t ul_submitted = 0;
    size_t ul_retired = 0;
    size_t chain_index = 0;
    uint64_t dtd_events = 0;
    uint64_t n45_events = 0;
    uint64_t preemptions = 0;
    sc_core::sc_event chain_ready;
    sc_core::sc_event chain_done;
    sc_core::sc_event dtd_done;

    BidiReplay(std::istream& input, std::ostream& output);
};

}  // namespace u380

#pragma once

#include <systemc>
#include <cstdint>
#include <iosfwd>
#include <string>
#include <vector>

#include "nat_dataplane_spec_v06_3.h"

namespace u380 {

// Host order inside the VP. Ethernet/IP bytes cross the testbench in wire order.
struct UlFlow {
    uint32_t lan_ip, remote_ip;
    uint16_t lan_port, remote_port, protocol;
    uint16_t index, generation;
};

struct UlPacket {
    uint64_t arrival_us;
    std::vector<uint8_t> frame;
    const char* action = nullptr;
    std::vector<uint8_t> payload;
    sc_core::sc_time start, ingress, released, submitted, dtd_start, buffer_ready, end;
    sc_core::sc_time memory, mmio, dma1_wait, dma2_wait, credit_wait, serial_wait;
    unsigned wakes = 0;
    unsigned instructions = 0;
    unsigned polls = 0;
    sc_core::sc_time instruction_time;
};

struct ReplayTiming {
    std::string schedule = "event";
    unsigned depth = 2;
    unsigned wake_cycles = 60;
    unsigned s2_cycles = 40;
    double dtd_us = 3;
};

// Single producer and FIFO retirement. A slot stays owned through DTD completion.
struct UlReplay {
    static constexpr unsigned slot_bytes = 2048;
    ReplayTiming timing;
    uint32_t wan_ip = 0;
    std::vector<UlFlow> flows;
    std::vector<UlPacket> packets;
    size_t current = 0;
    size_t submitted = 0;
    size_t retired = 0;
    sc_core::sc_event ready;
    // The DTD hands one complete buffer at a time to the N45 chain handler.
    size_t chain_index = 0;
    sc_core::sc_event chain_ready, chain_done;
    sc_core::sc_event dtd_done;
    std::ostream& results;
    size_t completed = 0;

    UlReplay(std::istream& input, std::ostream& output);
};

} // namespace u380

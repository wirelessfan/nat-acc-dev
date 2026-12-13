#include "core0_n45_stub.hpp"
#include "core2_n22_stub.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <iomanip>
#include <set>
#include <stdexcept>

namespace u380 {
namespace {

constexpr uint32_t RX = N22_DLM_BASE + N22_USB_PING_OFFSET;
constexpr uint32_t ETH = 14;
constexpr uint32_t CLIENTS = ONCHIP_SRAM_BASE + SRAM_CLIENT_OFFSET;
constexpr uint32_t INDEX = ONCHIP_SRAM_BASE + SRAM_UL_IDX_OFFSET;
constexpr uint16_t TCP = 6;
constexpr uint16_t UDP = 17;

uint16_t be16(const uint8_t* p) {
    return (uint16_t(p[0]) << 8) | p[1];
}

uint32_t be32(const uint8_t* p) {
    return (uint32_t(be16(p)) << 16) | be16(p + 2);
}

void store16(uint8_t* p, uint16_t value) {
    p[0] = uint8_t(value >> 8);
    p[1] = uint8_t(value);
}

// Experimental two-choice hash. The SSOT specifies the slot format only.
uint32_t hash_tuple(const UlFlow& flow, uint32_t seed) {
    auto feed = [&](uint32_t value, int bytes) {
        for (int i = bytes - 1; i >= 0; --i) {
            seed = (seed ^ uint8_t(value >> (8 * i))) * 16777619U;
        }
    };
    feed(flow.lan_ip, 4);
    feed(flow.remote_ip, 4);
    feed(flow.lan_port, 2);
    feed(flow.remote_port, 2);
    feed(flow.protocol, 1);
    return seed ^ (seed >> 16);
}

struct Candidates {
    uint32_t key;
    uint16_t tag;
    std::array<uint32_t, 2> buckets;

    explicit Candidates(const UlFlow& flow)
        : key(hash_tuple(flow, 2166136261U)), tag(key >> 16),
          buckets{key & NAT_UL_BUCKET_MASK, hash_tuple(flow, 0x9e3779b9U) & NAT_UL_BUCKET_MASK} {}
};

uint8_t entry_flags(uint16_t protocol) {
    const auto proto = protocol == TCP ? NAT_PROTO_TCP : NAT_PROTO_UDP;
    return NAT_FLAG_VALID | NAT_FLAG_ESTABLISHED | (proto << NAT_FLAG_PROTO_SHIFT);
}

// RFC 1624 over network-order words. The payload stays in DLM.
void replace_word(uint8_t* checksum, uint16_t old_word, uint16_t new_word) {
    uint32_t sum = uint16_t(~be16(checksum)) + uint16_t(~old_word) + new_word;
    while (sum >> 16) sum = (sum & 0xffffU) + (sum >> 16);
    store16(checksum, uint16_t(~sum));
}

void translate(uint8_t* ip, uint32_t wan, uint16_t port) {
    auto* transport = ip + 20;
    const bool udp = ip[9] == UDP;
    auto* checksum = transport + (udp ? 6 : 16);
    const bool update = !udp || be16(checksum) != 0;
    replace_word(ip + 10, be16(ip + 8), be16(ip + 8) - 256);
    --ip[8];
    for (int i = 0; i < 2; ++i) {
        auto* field = ip + 12 + i * 2;
        const auto word = uint16_t(wan >> (16 - 16 * i));
        replace_word(ip + 10, be16(field), word);
        if (update) replace_word(checksum, be16(field), word);
        store16(field, word);
    }
    if (update) {
        replace_word(checksum, be16(transport), port);
        if (udp && be16(checksum) == 0) store16(checksum, 0xffff);
    }
    store16(transport, port);
}

} // namespace

// replay.py owns PCAP conversion. The VP receives only provisioned flows,
// arrival offsets and raw Ethernet bytes, never the expected output.
UlReplay::UlReplay(std::istream& input, std::ostream& output) : results(output) {
    size_t count;
    if (!(input >> wan_ip >> count) || count > NAT_MAX_FLOWS)
        throw std::runtime_error("bad WAN IP or flow count");
    std::set<uint16_t> indices;
    flows.resize(count);
    for (auto& f : flows) {
        if (!(input >> f.index >> f.generation >> f.lan_ip >> f.lan_port
                    >> f.remote_ip >> f.remote_port >> f.protocol) ||
            f.index >= NAT_MAX_FLOWS || !indices.insert(f.index).second ||
            f.generation > 3 || (f.protocol != TCP && f.protocol != UDP))
            throw std::runtime_error("bad flow entry");
    }

    std::string hex;
    while (input >> std::ws && !input.eof()) {
        UlPacket packet{};
        if (!(input >> packet.arrival_us >> hex) || hex.size() % 2 || hex.size() > 3028 ||
            packet.arrival_us >= sc_core::sc_max_time().to_seconds() * 1e6 ||
            (!packets.empty() && packet.arrival_us < packets.back().arrival_us))
            throw std::runtime_error("bad frame or timestamp");
        for (size_t i = 0; i < hex.size(); i += 2) {
            uint8_t byte;
            const char* p = hex.data() + i;
            const auto parsed = std::from_chars(p, p + 2, byte, 16);
            if (parsed.ec != std::errc{} || parsed.ptr != p + 2)
                throw std::runtime_error("invalid hex");
            packet.frame.push_back(byte);
        }
        packets.push_back(std::move(packet));
    }
    if (packets.empty()) throw std::runtime_error("no frames");
}

void Core0N45Stub::seed_replay() {
    std::unordered_map<uint32_t, uint8_t> clients;
    std::vector<ul_hash_bucket_t> buckets(NAT_UL_BUCKETS);
    std::vector<unsigned> used(NAT_UL_BUCKETS);
    std::vector<unsigned> chain_len(NAT_UL_BUCKETS, 0);
    std::vector<uint16_t> chain_tail(NAT_UL_BUCKETS, 0xffffU);
    std::unordered_map<uint16_t, nat_hot_entry_t> staged_entries;

    for (const auto& f : replay->flows) {
        auto [client, inserted] = clients.emplace(f.lan_ip, clients.size());
        if (clients.size() > NAT_MAX_CLIENTS) SC_REPORT_FATAL("Core0", "Too many LAN clients");
        if (inserted) {
            nat_client_entry_t cli{};
            cli.lan_ip = f.lan_ip;
            cli.client_gen = 1;
            cli.flags = 1;
            cli.dst_port = DP_PORT_ETHERNET;
            cli.lan_mac[0] = 0x02U;
            cli.lan_mac[5] = static_cast<uint8_t>(0x10U + client->second);
            axi_write(CLIENTS + client->second * sizeof(cli), &cli, sizeof(cli));
        }

        nat_hot_entry_t entry{};
        entry.flags = entry_flags(f.protocol);
        entry.client_idx = client->second;
        entry.client_gen = 1;
        entry.port_gen = f.generation;
        entry.lan_port = f.lan_port;
        entry.remote_port = f.remote_port;
        entry.remote_ip = f.remote_ip;
        const Candidates candidates(f);
        entry.ul_hash_key = candidates.key;
        entry.next_idx = 0xffffU;

        const auto [first, second] = candidates.buckets;
        auto bucket = used[first] <= used[second] ? first : second;
        if (used[bucket] < NAT_UL_BUCKET_WAYS) {
            const unsigned way = used[bucket]++;
            buckets[bucket].way[way] =
                nat_ul_slot_pack(candidates.tag, f.index, UL_SLOT_FLAG_VALID);
            if (way == 0U) chain_tail[bucket] = f.index;
        } else {
            /* V0.6.3 [MAJOR-3]: Both candidate buckets full -> attach to first.way[0] overflow chain */
            if (chain_len[first] >= NAT_UL_MAX_CHAIN_LEN)
                SC_REPORT_FATAL("Core0", "UL overflow chain exceeded NAT_UL_MAX_CHAIN_LEN (4)");
            const uint16_t prev_idx = chain_tail[first];
            auto it = staged_entries.find(prev_idx);
            if (it == staged_entries.end())
                SC_REPORT_FATAL("Core0", "Corrupt UL overflow chain tail");
            it->second.next_idx = f.index;
            axi_write(DDR_NAT_HOT_BASE + prev_idx * sizeof(nat_hot_entry_t),
                      &it->second, sizeof(nat_hot_entry_t));
            buckets[first].way[0] |= UL_SLOT_FLAG_OVERFLOW;
            chain_tail[first] = f.index;
            ++chain_len[first];
        }

        staged_entries[f.index] = entry;
        axi_write(DDR_NAT_HOT_BASE + f.index * sizeof(entry), &entry, sizeof(entry));
    }
    axi_write(INDEX, buckets.data(), buckets.size() * sizeof(ul_hash_bucket_t));
}

void Core2N22Stub::replay_loop(uint32_t pp_base) {
    const auto epoch = sc_core::sc_time_stamp();
    PerfettoTracer::instance().add_instant(TraceLane::N22_CORE2, "UL_Start", "replay",
                                          epoch.to_seconds() * 1e9);
    for (auto& packet : replay->packets) {
        const auto arrival = epoch + sc_core::sc_time(double(packet.arrival_us), sc_core::SC_US);
        const bool idle = arrival > sc_core::sc_time_stamp();
        if (idle) wait(arrival - sc_core::sc_time_stamp());
        packet.start = sc_core::sc_time_stamp();
        axi_transfer(tlm::TLM_WRITE_COMMAND, RX, packet.frame.data(), packet.frame.size());
        packet.ingress = sc_core::sc_time_stamp() - packet.start;
        active_ = &packet;
        if (idle) wake_task();
        packet.action = forward_frame(packet.frame.size(), pp_base);
        packet.released = sc_core::sc_time_stamp();
        if (packet.submitted == sc_core::SC_ZERO_TIME) packet.end = packet.released;
        active_ = nullptr;
        ++replay->current;
    }

    // Testbench drain is outside the N22 task. Punts can finish ahead of earlier TX.
    while (replay->retired < replay->submitted) wait(replay->dtd_done);
    auto& out = replay->results;
    out << "arrival_us\tstart_us\tend_us\taction\tl3_hex\trelease_us\tsubmit_us\tdtd_start_us"
           "\tingress_us\tmemory_us\tmmio_us\tdma1_us\tdma2_us\tcredit_us\tserial_us\twakes"
           "\tbuffer_ready_us\tinstructions\tpolls\tinstruction_us\n"
        << std::fixed << std::setprecision(6);
    const auto us = [](sc_core::sc_time t) { return t.to_seconds() * 1e6; };
    for (const auto& packet : replay->packets) {
        out << packet.arrival_us << '\t' << us(packet.start - epoch) << '\t'
            << us(packet.end - epoch) << '\t' << packet.action << '\t';
        constexpr char digits[] = "0123456789abcdef";
        for (uint8_t byte : packet.payload) out << digits[byte >> 4] << digits[byte & 15];
        out << '\t' << us(packet.released - epoch);
        if (packet.payload.empty()) out << "\t\t";
        else out << '\t' << us(packet.submitted - epoch) << '\t' << us(packet.dtd_start - epoch);
        out << '\t' << us(packet.ingress) << '\t' << us(packet.memory) << '\t' << us(packet.mmio)
            << '\t' << us(packet.dma1_wait) << '\t' << us(packet.dma2_wait)
            << '\t' << us(packet.credit_wait) << '\t' << us(packet.serial_wait)
            << '\t' << packet.wakes << '\t';
        if (!packet.payload.empty()) out << us(packet.buffer_ready - epoch);
        out << '\t' << packet.instructions << '\t' << packet.polls
            << '\t' << us(packet.instruction_time) << '\n';
        ++replay->completed;
    }
}

void Core2N22Stub::wake_task() {
    ++active_->wakes;
    if (replay->timing.wake_cycles)
        run_cpu_stage("Task_Wake", replay->timing.wake_cycles);
}

sc_core::sc_time Core2N22Stub::wait_completion(const sc_core::sc_event& done,
                                             bool spin, const char* name) {
    const auto start = sc_core::sc_time_stamp();
    wait(done);
    const auto elapsed = sc_core::sc_time_stamp() - start;
    const auto duration = sample_delay(elapsed, spin ? 4 : 1);
    if (duration > elapsed) wait(duration - elapsed);
    PerfettoTracer::instance().add_span(TraceLane::N22_CORE2,
        std::string(name) + (spin ? "_Spin" : "_Sleep"), "wait",
        start.to_seconds() * 1e9, duration.to_seconds() * 1e9);
    if (!spin) wake_task();
    return duration;
}

void Core2N22Stub::wait_dma(sc_core::sc_in<bool>& irq, bool first) {
    if (irq.read()) return;
    if (!active_) {
        wait(irq.posedge_event());
        return;
    }
    const bool spin = replay->timing.schedule == "hybrid" || replay->timing.schedule == "spin";
    const auto duration = wait_completion(irq.posedge_event(), spin, first ? "DMA1" : "DMA2");
    if (first) active_->dma1_wait += duration;
    else active_->dma2_wait += duration;
}

uint32_t Core2N22Stub::acquire_slot() {
    const auto depth = replay->timing.depth;
    if (replay->submitted - replay->retired >= depth) {
        active_->credit_wait = wait_completion(replay->dtd_done,
                                              replay->timing.schedule == "spin", "DTD_Full");
    }
    return DDR_PKT_POOL_BASE + (replay->submitted % depth) * UlReplay::slot_bytes;
}

nat_hot_entry_t Core2N22Stub::prefetch_entry(uint16_t idx, uint32_t pp_base) {
    if (!dma_program.empty()) {
        execute_dma(DMA1_NAT_MMIO_BASE, pp_base, idx, 0, 0);
    } else {
        kick_dma1_subbatch(pp_base, &idx, 1);
        wait_dma(irq1_dma1_done, true);
        uint32_t status;
        axi_read_bytes(DMA1_NAT_MMIO_BASE + offsetof(nat_prefetch_dma_regs_t, status),
                       &status, sizeof(status));
        if (status & NAT_CH1_STAT_AXI_ERR) SC_REPORT_FATAL("DMA1", "Prefetch failed");
        mmio_write32(DMA1_NAT_MMIO_BASE + offsetof(nat_prefetch_dma_regs_t, status),
                     NAT_CH1_STAT_DONE);
    }
    nat_hot_entry_t entry{};
    axi_read_bytes(pp_base, &entry, sizeof(entry));
    return entry;
}

const char* Core2N22Stub::forward_frame(uint32_t frame_len, uint32_t pp_base) {
    uint8_t header[ETH + 40]{};
    axi_read_bytes(RX, header, std::min<uint32_t>(frame_len, sizeof(header)));
    auto* ip = header + ETH;
    auto* l4 = ip + 20;
    const auto length = be16(ip + 2);
    const auto proto = ip[9];
    run_cpu_stage("S1_Ethernet_IPv4", 35);
    if (frame_len < ETH + 28 || be16(header + 12) != 0x0800 || ip[0] != 0x45 ||
        length < 28 || length > frame_len - ETH || (be16(ip + 6) & 0xbfff) ||
        (proto != TCP && proto != UDP)) return "PUNT_HEADER";
    if (ip[8] <= 1) return "PUNT_TTL";
    if (proto == TCP) {
        const int tcp_len = (l4[12] >> 4) * 4;
        if (tcp_len < 20 || 20 + tcp_len > length) return "PUNT_HEADER";
        if ((l4[13] & 0x17) != 0x10) return "PUNT_TCP_CONTROL";
    } else if (be16(l4 + 4) != length - 20) {
        return "PUNT_HEADER";
    }

    const UlFlow flow{be32(ip + 12), be32(ip + 16), be16(l4), be16(l4 + 2), proto, 0, 0};
    const Candidates candidates(flow);

    auto try_entry = [&](uint16_t idx, nat_hot_entry_t& out_entry) -> const char* {
        const auto set = idx & (NAT_SW_ELEPHANT_SETS - 1);
        axi_read_bytes(ONCHIP_SRAM_BASE + SRAM_SW_INV_GEN_OFF,
                       &inv_ctrl_shadow_, sizeof(inv_ctrl_shadow_));
        const uint32_t generation = inv_ctrl_shadow_.set_inv_gen[set];
        auto* cached = nat_sw_cache_lookup(&sw_cache_, &inv_ctrl_shadow_, idx);
        out_entry = cached ? *cached : prefetch_entry(idx, pp_base);

        if (out_entry.flags != entry_flags(proto) || out_entry.client_idx >= NAT_MAX_CLIENTS ||
            out_entry.ul_hash_key != candidates.key || out_entry.remote_ip != flow.remote_ip ||
            out_entry.lan_port != flow.lan_port || out_entry.remote_port != flow.remote_port) {
            return nullptr;
        }
        nat_client_entry_t client{};
        axi_read_bytes(CLIENTS + out_entry.client_idx * sizeof(client), &client, sizeof(client));
        if (!(client.flags & 1) || client.dst_port != DP_PORT_ETHERNET ||
            client.client_gen != out_entry.client_gen || client.lan_ip != flow.lan_ip) {
            return nullptr;
        }

        const auto flt_addr = ONCHIP_SRAM_BASE + SRAM_FLT_OFFSET + idx * sizeof(uint16_t);
        uint16_t last;
        axi_read_bytes(flt_addr, &last, sizeof(last));
        uint16_t now = uint16_t(uint64_t(sc_core::sc_time_stamp().to_seconds() * 100) + 1);
        if (!cached && nat_sw_cache_should_promote(1, last, now, length))
            nat_sw_cache_insert(&sw_cache_, &inv_ctrl_shadow_, idx, generation, &out_entry);
        axi_transfer(tlm::TLM_WRITE_COMMAND, flt_addr, &now, sizeof(now));
        if (replay->timing.s2_cycles)
            run_cpu_stage("S2_Prepare_Descriptor", replay->timing.s2_cycles);
        translate(ip, replay->wan_ip, nat_encode_wan_port(idx, out_entry.port_gen));
        run_cpu_stage("S3_SNAT", 110);
        axi_transfer(tlm::TLM_WRITE_COMMAND, RX + ETH, ip, proto == TCP ? 40 : 28);
        send_to_dtd(RX + ETH, acquire_slot(), length, out_entry.client_idx);
        if (replay->timing.schedule == "serial") {
            if (replay->retired < replay->submitted)
                active_->serial_wait = wait_completion(replay->dtd_done, false, "DTD_Serial");
        }
        return cached ? "CACHE_HIT" : "DMA_HIT";
    };

    ul_hash_bucket_t primary_bucket{};
    bool have_primary = false;
    for (size_t bi = 0; bi < candidates.buckets.size(); ++bi) {
        const auto bucket_id = candidates.buckets[bi];
        ul_hash_bucket_t bucket{};
        axi_read_bytes(INDEX + bucket_id * sizeof(bucket), &bucket, sizeof(bucket));
        if (bi == 0U) {
            primary_bucket = bucket;
            have_primary = true;
        }
        for (auto slot : bucket.way) {
            if (!nat_ul_slot_is_valid(slot) || nat_ul_slot_tag(slot) != candidates.tag) continue;
            nat_hot_entry_t entry{};
            if (const char* act = try_entry(nat_ul_slot_idx(slot), entry)) return act;
        }
    }

    /* V0.6.3 [MAJOR-3]: Bounded overflow chain traversal from primary_bucket.way[0] */
    if (have_primary && nat_ul_slot_is_valid(primary_bucket.way[0]) &&
        nat_ul_slot_has_overflow(primary_bucket.way[0])) {
        const uint16_t head_idx = nat_ul_slot_idx(primary_bucket.way[0]);
        axi_read_bytes(ONCHIP_SRAM_BASE + SRAM_SW_INV_GEN_OFF,
                       &inv_ctrl_shadow_, sizeof(inv_ctrl_shadow_));
        auto* cached_head = nat_sw_cache_lookup(&sw_cache_, &inv_ctrl_shadow_, head_idx);
        const nat_hot_entry_t head_entry = cached_head ? *cached_head : prefetch_entry(head_idx, pp_base);
        uint16_t cur_idx = head_entry.next_idx;
        for (unsigned hop = 0; hop < NAT_UL_MAX_CHAIN_LEN && cur_idx < NAT_MAX_FLOWS; ++hop) {
            nat_hot_entry_t chain_entry{};
            if (const char* act = try_entry(cur_idx, chain_entry)) return act;
            cur_idx = chain_entry.next_idx;
        }
    }
    return "PUNT_INDEX";
}

} // namespace u380

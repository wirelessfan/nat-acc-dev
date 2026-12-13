#include "bidi_replay.hpp"
#include "core0_n45_stub.hpp"
#include "core2_n22_stub.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <deque>
#include <iomanip>
#include <iostream>
#include <set>
#include <stdexcept>
#include <unordered_map>

namespace u380 {
namespace {

constexpr uint32_t RX_BUF     = N22_DLM_BASE + N22_USB_PING_OFFSET;
constexpr uint32_t DL_RX_BUF  = N22_DLM_BASE + N22_USB_PONG_OFFSET;
constexpr uint32_t ETH        = 14;
constexpr uint32_t CLIENTS    = ONCHIP_SRAM_BASE + SRAM_CLIENT_OFFSET;
constexpr uint32_t STATIC_TAB = ONCHIP_SRAM_BASE + SRAM_STATIC_OFFSET;
constexpr uint32_t INDEX      = ONCHIP_SRAM_BASE + SRAM_UL_IDX_OFFSET;
constexpr uint16_t TCP        = 6;
constexpr uint16_t UDP        = 17;

uint16_t be16(const uint8_t* p) { return (uint16_t(p[0]) << 8) | p[1]; }
uint32_t be32(const uint8_t* p) { return (uint32_t(be16(p)) << 16) | be16(p + 2); }
void store16(uint8_t* p, uint16_t v) { p[0] = uint8_t(v >> 8); p[1] = uint8_t(v); }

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

struct BidiCandidates {
    uint32_t key;
    uint16_t tag;
    std::array<uint32_t, 2> buckets;
    explicit BidiCandidates(const UlFlow& flow)
        : key(hash_tuple(flow, 2166136261U)), tag(key >> 16),
          buckets{key & NAT_UL_BUCKET_MASK, hash_tuple(flow, 0x9e3779b9U) & NAT_UL_BUCKET_MASK} {}
};

uint8_t entry_flags(uint16_t protocol) {
    const auto proto = protocol == TCP ? NAT_PROTO_TCP : NAT_PROTO_UDP;
    return NAT_FLAG_VALID | NAT_FLAG_ESTABLISHED | (proto << NAT_FLAG_PROTO_SHIFT);
}

void replace_word(uint8_t* checksum, uint16_t old_word, uint16_t new_word) {
    uint32_t sum = uint16_t(~be16(checksum)) + uint16_t(~old_word) + new_word;
    while (sum >> 16) sum = (sum & 0xffffU) + (sum >> 16);
    store16(checksum, uint16_t(~sum));
}

void translate_snat(uint8_t* ip, uint32_t wan_ip, uint16_t wan_port) {
    auto* l4 = ip + 20;
    const bool udp = ip[9] == UDP;
    auto* csum = l4 + (udp ? 6 : 16);
    const bool upd = !udp || be16(csum) != 0;
    replace_word(ip + 10, be16(ip + 8), be16(ip + 8) - 256);
    --ip[8];
    for (int i = 0; i < 2; ++i) {
        auto* field = ip + 12 + i * 2;
        const auto word = uint16_t(wan_ip >> (16 - 16 * i));
        replace_word(ip + 10, be16(field), word);
        if (upd) replace_word(csum, be16(field), word);
        store16(field, word);
    }
    if (upd) {
        replace_word(csum, be16(l4), wan_port);
        if (udp && be16(csum) == 0) store16(csum, 0xffff);
    }
    store16(l4, wan_port);
}

void translate_dnat(uint8_t* ip, uint32_t lan_ip, uint16_t lan_port) {
    auto* l4 = ip + 20;
    const bool udp = ip[9] == UDP;
    auto* csum = l4 + (udp ? 6 : 16);
    const bool upd = !udp || be16(csum) != 0;
    replace_word(ip + 10, be16(ip + 8), be16(ip + 8) - 256);
    --ip[8];
    for (int i = 0; i < 2; ++i) {
        auto* field = ip + 16 + i * 2; /* dst IP */
        const auto word = uint16_t(lan_ip >> (16 - 16 * i));
        replace_word(ip + 10, be16(field), word);
        if (upd) replace_word(csum, be16(field), word);
        store16(field, word);
    }
    if (upd) {
        replace_word(csum, be16(l4 + 2), lan_port); /* dst port */
        if (udp && be16(csum) == 0) store16(csum, 0xffff);
    }
    store16(l4 + 2, lan_port);
}

}  // namespace

BidiReplay::BidiReplay(std::istream& input, std::ostream& output) : results(output) {
    size_t flow_count = 0, static_count = 0;
    if (!(input >> wan_ip >> flow_count >> static_count) ||
        flow_count > NAT_MAX_FLOWS || static_count > NAT_MAX_STATIC_RULES)
        throw std::runtime_error("bad bidi header");

    std::set<uint16_t> indices;
    flows.resize(flow_count);
    for (auto& f : flows) {
        if (!(input >> f.index >> f.generation >> f.lan_ip >> f.lan_port
                    >> f.remote_ip >> f.remote_port >> f.protocol) ||
            f.index >= NAT_MAX_FLOWS || !indices.insert(f.index).second ||
            f.generation > 3 || (f.protocol != TCP && f.protocol != UDP))
            throw std::runtime_error("bad bidi flow entry");
    }

    static_rules.resize(static_count);
    for (auto& r : static_rules) {
        unsigned cidx = 0, proto = 0;
        if (!(input >> r.wan_port >> r.lan_port >> cidx >> proto) ||
            cidx >= NAT_MAX_CLIENTS || (proto != TCP && proto != UDP))
            throw std::runtime_error("bad static rule entry");
        r.client_idx = uint8_t(cidx);
        r.protocol   = uint8_t(proto);
    }

    std::string dir_s, hex;
    while (input >> std::ws && !input.eof()) {
        BidiPacket p{};
        if (!(input >> dir_s >> p.arrival_us >> hex) ||
            (dir_s != "U" && dir_s != "D") || hex.size() % 2 || hex.size() > 3028 ||
            (!packets.empty() && p.arrival_us < packets.back().arrival_us))
            throw std::runtime_error("bad bidi packet line");
        p.dir = dir_s[0];
        p.frame.reserve(hex.size() / 2);
        for (size_t i = 0; i < hex.size(); i += 2) {
            uint8_t byte = 0;
            const char* ptr = hex.data() + i;
            const auto res = std::from_chars(ptr, ptr + 2, byte, 16);
            if (res.ec != std::errc{} || res.ptr != ptr + 2)
                throw std::runtime_error("invalid hex in bidi packet");
            p.frame.push_back(byte);
        }
        packets.push_back(std::move(p));
    }
    if (packets.empty()) throw std::runtime_error("no bidi packets");
}

void Core0N45Stub::seed_bidi() {
    std::unordered_map<uint32_t, uint8_t> clients;
    std::vector<ul_hash_bucket_t> buckets(NAT_UL_BUCKETS);
    std::vector<unsigned> used(NAT_UL_BUCKETS, 0);
    std::vector<unsigned> chain_len(NAT_UL_BUCKETS, 0);
    std::vector<uint16_t> chain_tail(NAT_UL_BUCKETS, 0xffffU);
    std::unordered_map<uint16_t, nat_hot_entry_t> staged;

    for (const auto& f : bidi->flows) {
        auto [client, inserted] = clients.emplace(f.lan_ip, uint8_t(clients.size()));
        if (clients.size() > NAT_MAX_CLIENTS) SC_REPORT_FATAL("Core0", "Too many LAN clients");
        if (inserted) {
            nat_client_entry_t cli{};
            cli.lan_ip     = f.lan_ip;
            cli.client_gen = 1;
            cli.flags      = 1;
            cli.dst_port   = DP_PORT_ETHERNET;
            cli.lan_mac[0] = 0x02U;
            cli.lan_mac[5] = uint8_t(0x10U + client->second);
            axi_write(CLIENTS + client->second * sizeof(cli), &cli, sizeof(cli));
        }

        nat_hot_entry_t entry{};
        entry.flags       = entry_flags(f.protocol);
        entry.client_idx  = client->second;
        entry.client_gen  = 1;
        entry.port_gen    = uint8_t(f.generation);
        entry.lan_port    = f.lan_port;
        entry.remote_port = f.remote_port;
        entry.remote_ip   = f.remote_ip;
        const BidiCandidates cand(f);
        entry.ul_hash_key = cand.key;
        entry.next_idx    = 0xffffU;

        const auto [first, second] = cand.buckets;
        auto bucket = used[first] <= used[second] ? first : second;
        if (used[bucket] < NAT_UL_BUCKET_WAYS) {
            const unsigned way = used[bucket]++;
            buckets[bucket].way[way] = nat_ul_slot_pack(cand.tag, f.index, UL_SLOT_FLAG_VALID);
            if (way == 0U) chain_tail[bucket] = f.index;
        } else {
            if (chain_len[first] >= NAT_UL_MAX_CHAIN_LEN)
                SC_REPORT_FATAL("Core0", "UL overflow chain exceeded NAT_UL_MAX_CHAIN_LEN");
            const uint16_t prev_idx = chain_tail[first];
            auto it = staged.find(prev_idx);
            if (it == staged.end()) SC_REPORT_FATAL("Core0", "Corrupt overflow chain");
            it->second.next_idx = f.index;
            axi_write(DDR_NAT_HOT_BASE + prev_idx * sizeof(nat_hot_entry_t),
                      &it->second, sizeof(nat_hot_entry_t));
            buckets[first].way[0] |= UL_SLOT_FLAG_OVERFLOW;
            chain_tail[first] = f.index;
            ++chain_len[first];
            ++bidi->overflow_seeded;
        }
        staged[f.index] = entry;
        axi_write(DDR_NAT_HOT_BASE + f.index * sizeof(entry), &entry, sizeof(entry));
    }
    axi_write(INDEX, buckets.data(), buckets.size() * sizeof(ul_hash_bucket_t));

    /* Clear static rules table before seeding configured entries */
    std::vector<nat_static_rule_t> rules(NAT_MAX_STATIC_RULES);
    for (size_t i = 0; i < bidi->static_rules.size(); ++i) {
        const auto& r = bidi->static_rules[i];
        rules[i].wan_port   = r.wan_port;
        rules[i].lan_port   = r.lan_port;
        rules[i].client_idx = r.client_idx;
        rules[i].proto      = (r.protocol == TCP) ? NAT_PROTO_TCP : NAT_PROTO_UDP;
        rules[i].flags      = 1U;
    }
    axi_write(STATIC_TAB, rules.data(), rules.size() * sizeof(nat_static_rule_t));
}

void Core2N22Stub::bidi_replay_loop(uint32_t pp_base) {
    const auto epoch = sc_core::sc_time_stamp();
    PerfettoTracer::instance().add_instant(TraceLane::N22_CORE2, "BIDI_Start", "replay",
                                           epoch.to_seconds() * 1e9);

    auto dma2_copy = [&](uint32_t src_addr, uint32_t dst_addr, uint32_t len, uint32_t cidx) {
        mmio_write32(DMA2_SG_MMIO_BASE + 0x08U, src_addr);
        mmio_write32(DMA2_SG_MMIO_BASE + 0x0CU, dst_addr);
        mmio_write32(DMA2_SG_MMIO_BASE + 0x10U, len);
        mmio_write32(DMA2_SG_MMIO_BASE + 0x14U, cidx);
        mmio_write32(DMA2_SG_MMIO_BASE + 0x00U, 0x3U);
        wait_dma(irq2_dma2_done, false);
        mmio_write32(DMA2_SG_MMIO_BASE + 0x04U, 0x2U);
    };

    auto kick_dtd = [&](size_t pkt_idx, uint32_t dst_addr, uint32_t len) {
        bidi->current_ul_idx = pkt_idx;
        mmio_write32(CELL_DTD_MMIO_BASE + 0x00U, dst_addr);
        mmio_write32(CELL_DTD_MMIO_BASE + 0x04U, len);
        mmio_write32(CELL_DTD_MMIO_BASE + 0x08U, 0U);
        mmio_write32(CELL_DTD_MMIO_BASE + 0x0CU, 1U);
    };

    std::deque<size_t> ul_q;
    std::deque<size_t> dl_q;
    size_t next_idx = 0;
    bool prefer_dl = false;
    uint32_t dl_slot_seq = 0;

    auto enqueue_arrived = [&]() {
        const auto now = sc_core::sc_time_stamp();
        while (next_idx < bidi->packets.size()) {
            const auto arr = epoch + sc_core::sc_time(double(bidi->packets[next_idx].arrival_us), sc_core::SC_US);
            if (arr > now) break;
            if (bidi->packets[next_idx].dir == 'U') ul_q.push_back(next_idx);
            else dl_q.push_back(next_idx);
            ++next_idx;
        }
    };

    while (next_idx < bidi->packets.size() || !ul_q.empty() || !dl_q.empty()) {
        enqueue_arrived();

        const bool ul_has_credit = (bidi->ul_submitted - bidi->ul_retired) < bidi->timing.depth;
        const bool ul_ready = !ul_q.empty() && ul_has_credit;
        const bool dl_ready = !dl_q.empty();

        if (!ul_ready && !dl_ready) {
            const bool has_more = next_idx < bidi->packets.size();
            const bool ul_inflight = bidi->ul_submitted > bidi->ul_retired;
            if (has_more && ul_inflight) {
                const auto next_arr = epoch + sc_core::sc_time(double(bidi->packets[next_idx].arrival_us), sc_core::SC_US);
                const auto dt = next_arr > sc_core::sc_time_stamp() ? (next_arr - sc_core::sc_time_stamp()) : sc_core::SC_ZERO_TIME;
                wait(dt, bidi->dtd_done);
            } else if (ul_inflight) {
                wait(bidi->dtd_done);
            } else if (has_more) {
                const auto next_arr = epoch + sc_core::sc_time(double(bidi->packets[next_idx].arrival_us), sc_core::SC_US);
                if (next_arr > sc_core::sc_time_stamp()) wait(next_arr - sc_core::sc_time_stamp());
            }
            continue;
        }

        size_t pkt_idx = 0;
        if (dl_ready && !ul_ready) {
            if (!ul_q.empty()) ++bidi->preemptions; /* DL preempts backpressured UL! */
            pkt_idx = dl_q.front();
            dl_q.pop_front();
        } else if (ul_ready && !dl_ready) {
            pkt_idx = ul_q.front();
            ul_q.pop_front();
        } else {
            /* Both UL and DL ready simultaneously: alternate fairly */
            if (prefer_dl) {
                pkt_idx = dl_q.front();
                dl_q.pop_front();
            } else {
                pkt_idx = ul_q.front();
                ul_q.pop_front();
            }
            prefer_dl = !prefer_dl;
        }

        auto& p = bidi->packets[pkt_idx];
        const auto arrival = epoch + sc_core::sc_time(double(p.arrival_us), sc_core::SC_US);
        p.start = sc_core::sc_time_stamp();
        p.queue_wait = p.start > arrival ? (p.start - arrival) : sc_core::SC_ZERO_TIME;

        if (p.dir == 'U') {
            /* === UPLINK (LAN -> WAN -> DMA2 -> DTD -> Core0 N45 Chain) === */
            axi_transfer(tlm::TLM_WRITE_COMMAND, RX_BUF, p.frame.data(), p.frame.size());
            uint8_t hdr[ETH + 40]{};
            axi_read_bytes(RX_BUF, hdr, std::min<uint32_t>(p.frame.size(), sizeof(hdr)));
            auto* ip = hdr + ETH;
            auto* l4 = ip + 20;
            const auto length = be16(ip + 2);
            const auto proto  = ip[9];
            run_cpu_stage("UL_S1_Lookup", 35);

            if (p.frame.size() < ETH + 28 || be16(hdr + 12) != 0x0800 || ip[0] != 0x45 ||
                length < 28 || length > p.frame.size() - ETH || (be16(ip + 6) & 0xbfff) ||
                (proto != TCP && proto != UDP)) {
                p.action = "PUNT_HEADER";
            } else if (ip[8] <= 1) {
                p.action = "PUNT_TTL";
            } else if (proto == TCP && (length < 40 || ((l4[12] >> 4) * 4 < 20) || (20 + (l4[12] >> 4) * 4 > length))) {
                p.action = "PUNT_HEADER";
            } else if (proto == TCP && ((l4[13] & 0x17) != 0x10)) {
                p.action = "PUNT_TCP_CONTROL";
            } else if (proto == UDP && (be16(l4 + 4) < 8 || be16(l4 + 4) != uint16_t(length - 20))) {
                p.action = "PUNT_HEADER";
            } else {
                const UlFlow flow{be32(ip + 12), be32(ip + 16), be16(l4), be16(l4 + 2), proto, 0, 0};
                const BidiCandidates cand(flow);

                auto try_ul = [&](uint16_t idx, bool via_overflow, nat_hot_entry_t& out_e) -> const char* {
                    const auto set = idx & (NAT_SW_ELEPHANT_SETS - 1);
                    axi_read_bytes(ONCHIP_SRAM_BASE + SRAM_SW_INV_GEN_OFF,
                                   &inv_ctrl_shadow_, sizeof(inv_ctrl_shadow_));
                    const uint32_t gen = inv_ctrl_shadow_.set_inv_gen[set];
                    auto* cached = nat_sw_cache_lookup(&sw_cache_, &inv_ctrl_shadow_, idx);
                    const auto t_d1 = sc_core::sc_time_stamp();
                    out_e = cached ? *cached : prefetch_entry(idx, pp_base);
                    if (!cached) p.dma1_wait += (sc_core::sc_time_stamp() - t_d1);

                    if (out_e.flags != entry_flags(proto) || out_e.client_idx >= NAT_MAX_CLIENTS ||
                        out_e.ul_hash_key != cand.key || out_e.remote_ip != flow.remote_ip ||
                        out_e.lan_port != flow.lan_port || out_e.remote_port != flow.remote_port)
                        return nullptr;
                    nat_client_entry_t cli{};
                    axi_read_bytes(CLIENTS + out_e.client_idx * sizeof(cli), &cli, sizeof(cli));
                    if (!(cli.flags & 1) || cli.client_gen != out_e.client_gen || cli.lan_ip != flow.lan_ip)
                        return nullptr;

                    const auto flt_addr = ONCHIP_SRAM_BASE + SRAM_FLT_OFFSET + idx * sizeof(uint16_t);
                    uint16_t last = 0;
                    axi_read_bytes(flt_addr, &last, sizeof(last));
                    uint16_t now = uint16_t(uint64_t(sc_core::sc_time_stamp().to_seconds() * 100) + 1);
                    if (!cached && nat_sw_cache_should_promote(1, last, now, length))
                        nat_sw_cache_insert(&sw_cache_, &inv_ctrl_shadow_, idx, gen, &out_e);
                    axi_transfer(tlm::TLM_WRITE_COMMAND, flt_addr, &now, sizeof(now));

                    run_cpu_stage("UL_S2_S3_SNAT", 150);
                    translate_snat(ip, bidi->wan_ip, nat_encode_wan_port(idx, out_e.port_gen));
                    axi_transfer(tlm::TLM_WRITE_COMMAND, RX_BUF + ETH, ip, proto == TCP ? 40 : 28);

                    const uint32_t slot_addr = DDR_PKT_POOL_BASE +
                                               (bidi->ul_submitted % bidi->timing.depth) * BidiReplay::slot_bytes;
                    const auto t_d2 = sc_core::sc_time_stamp();
                    dma2_copy(RX_BUF + ETH, slot_addr, length, out_e.client_idx);
                    p.dma2_wait += (sc_core::sc_time_stamp() - t_d2);

                    /* Kick Cellular DTD -> Core0 N45 async chain (no bypass!) */
                    kick_dtd(pkt_idx, slot_addr, length);
                    p.overflow_hit = via_overflow;
                    if (via_overflow) return cached ? "OVERFLOW_CACHE_HIT" : "OVERFLOW_DMA_HIT";
                    return cached ? "CACHE_HIT" : "DMA_HIT";
                };

                ul_hash_bucket_t primary{};
                const char* matched = nullptr;
                for (size_t bi = 0; bi < cand.buckets.size() && !matched; ++bi) {
                    ul_hash_bucket_t b{};
                    axi_read_bytes(INDEX + cand.buckets[bi] * sizeof(b), &b, sizeof(b));
                    if (bi == 0U) primary = b;
                    for (auto slot : b.way) {
                        if (!nat_ul_slot_is_valid(slot) || nat_ul_slot_tag(slot) != cand.tag) continue;
                        nat_hot_entry_t e{};
                        matched = try_ul(nat_ul_slot_idx(slot), false, e);
                        if (matched) break;
                    }
                }
                if (!matched && nat_ul_slot_is_valid(primary.way[0]) &&
                    nat_ul_slot_has_overflow(primary.way[0])) {
                    const uint16_t head_idx = nat_ul_slot_idx(primary.way[0]);
                    axi_read_bytes(ONCHIP_SRAM_BASE + SRAM_SW_INV_GEN_OFF,
                                   &inv_ctrl_shadow_, sizeof(inv_ctrl_shadow_));
                    auto* ch = nat_sw_cache_lookup(&sw_cache_, &inv_ctrl_shadow_, head_idx);
                    const nat_hot_entry_t head = ch ? *ch : prefetch_entry(head_idx, pp_base);
                    uint16_t cur = head.next_idx;
                    for (unsigned hop = 0; hop < NAT_UL_MAX_CHAIN_LEN && cur < NAT_MAX_FLOWS && !matched; ++hop) {
                        nat_hot_entry_t e{};
                        matched = try_ul(cur, true, e);
                        if (!matched) cur = e.next_idx;
                    }
                }
                p.action = matched ? matched : "PUNT_INDEX";
            }
            if (p.submitted == sc_core::SC_ZERO_TIME) {
                p.end = sc_core::sc_time_stamp();
            }
        } else {
            /* === DOWNLINK (WAN -> LAN, O(1) 15-bit Port Decode + Static Rule Lookup) === */
            axi_transfer(tlm::TLM_WRITE_COMMAND, DL_RX_BUF, p.frame.data(), p.frame.size());
            uint8_t ip[40]{};
            axi_read_bytes(DL_RX_BUF, ip, std::min<uint32_t>(p.frame.size(), sizeof(ip)));
            auto* l4 = ip + 20;
            const auto length = be16(ip + 2);
            const auto proto  = ip[9];
            run_cpu_stage("DL_S1_PortDecode", 25);

            if (p.frame.size() < 28 || ip[0] != 0x45 || length < 28 || length > p.frame.size() ||
                (be16(ip + 6) & 0xbfff) || (proto != TCP && proto != UDP)) {
                p.action = "PUNT_HEADER";
            } else if (ip[8] <= 1) {
                p.action = "PUNT_TTL";
            } else if (proto == TCP && (length < 40 || ((l4[12] >> 4) * 4 < 20) || (20 + (l4[12] >> 4) * 4 > length))) {
                p.action = "PUNT_HEADER";
            } else if (proto == TCP && ((l4[13] & 0x17) != 0x10)) {
                p.action = "PUNT_TCP_CONTROL";
            } else if (proto == UDP && (be16(l4 + 4) < 8 || be16(l4 + 4) != uint16_t(length - 20))) {
                p.action = "PUNT_HEADER";
            } else {
                const uint16_t wan_port = be16(l4 + 2); /* dst port on DL */
                uint16_t idx = 0;
                uint8_t decoded_gen = 0;
                if (nat_decode_wan_port(wan_port, &idx, &decoded_gen) != 0) {
                    /* Dynamic port range missed: check SRAM Static Port-Forwarding Table */
                    const uint8_t exp_proto = (proto == TCP) ? NAT_PROTO_TCP : NAT_PROTO_UDP;
                    bool static_hit = false;
                    nat_static_rule_t rules[NAT_MAX_STATIC_RULES]{};
                    if (!bidi->static_rules.empty()) {
                        axi_read_bytes(STATIC_TAB, rules, bidi->static_rules.size() * sizeof(nat_static_rule_t));
                    }
                    for (size_t ri = 0; ri < bidi->static_rules.size(); ++ri) {
                        const auto& rule = rules[ri];
                        if ((rule.flags & 1U) && rule.wan_port == wan_port &&
                            rule.proto == exp_proto && rule.client_idx < NAT_MAX_CLIENTS) {
                            nat_client_entry_t cli{};
                            axi_read_bytes(CLIENTS + rule.client_idx * sizeof(cli), &cli, sizeof(cli));
                            if (cli.flags & 1U) {
                                run_cpu_stage("DL_Static_DNAT", 120);
                                translate_dnat(ip, cli.lan_ip, rule.lan_port);
                                axi_transfer(tlm::TLM_WRITE_COMMAND, DL_RX_BUF, ip, proto == TCP ? 40 : 28);
                                const uint32_t slot_addr = DDR_PKT_POOL_BASE + 0x20000U +
                                                           (dl_slot_seq++ % 4U) * BidiReplay::slot_bytes;
                                const auto t_d2 = sc_core::sc_time_stamp();
                                dma2_copy(DL_RX_BUF, slot_addr, length, rule.client_idx);
                                p.dma2_wait += (sc_core::sc_time_stamp() - t_d2);
                                p.out_l3.resize(length);
                                axi_read_bytes(slot_addr, p.out_l3.data(), length);
                                p.action = "DL_STATIC_HIT";
                                static_hit = true;
                                break;
                            }
                        }
                    }
                    if (!static_hit) p.action = "PUNT_PORT_RANGE";
                } else {
                    const auto set = idx & (NAT_SW_ELEPHANT_SETS - 1);
                    axi_read_bytes(ONCHIP_SRAM_BASE + SRAM_SW_INV_GEN_OFF,
                                   &inv_ctrl_shadow_, sizeof(inv_ctrl_shadow_));
                    const uint32_t gen = inv_ctrl_shadow_.set_inv_gen[set];
                    auto* cached = nat_sw_cache_lookup(&sw_cache_, &inv_ctrl_shadow_, idx);
                    const auto t_d1 = sc_core::sc_time_stamp();
                    const nat_hot_entry_t entry = cached ? *cached : prefetch_entry(idx, pp_base);
                    if (!cached) p.dma1_wait += (sc_core::sc_time_stamp() - t_d1);

                    if (entry.flags != entry_flags(proto) || entry.client_idx >= NAT_MAX_CLIENTS) {
                        p.action = "PUNT_ENTRY";
                    } else if ((entry.port_gen & 3U) != decoded_gen) {
                        p.action = "PUNT_PORT_GEN";
                    } else {
                        nat_client_entry_t cli{};
                        axi_read_bytes(CLIENTS + entry.client_idx * sizeof(cli), &cli, sizeof(cli));
                        if (!(cli.flags & 1) || cli.client_gen != entry.client_gen) {
                            p.action = "PUNT_CLIENT_GEN";
                        } else {
                            const auto flt_addr = ONCHIP_SRAM_BASE + SRAM_FLT_OFFSET + idx * sizeof(uint16_t);
                            uint16_t last = 0;
                            axi_read_bytes(flt_addr, &last, sizeof(last));
                            uint16_t now = uint16_t(uint64_t(sc_core::sc_time_stamp().to_seconds() * 100) + 1);
                            if (!cached && nat_sw_cache_should_promote(1, last, now, length))
                                nat_sw_cache_insert(&sw_cache_, &inv_ctrl_shadow_, idx, gen, &entry);
                            axi_transfer(tlm::TLM_WRITE_COMMAND, flt_addr, &now, sizeof(now));

                            run_cpu_stage("DL_S2_S3_DNAT", 140);
                            translate_dnat(ip, cli.lan_ip, entry.lan_port);
                            axi_transfer(tlm::TLM_WRITE_COMMAND, DL_RX_BUF, ip, proto == TCP ? 40 : 28);

                            const uint32_t slot_addr = DDR_PKT_POOL_BASE + 0x20000U +
                                                       (dl_slot_seq++ % 4U) * BidiReplay::slot_bytes;
                            const auto t_d2 = sc_core::sc_time_stamp();
                            dma2_copy(DL_RX_BUF, slot_addr, length, entry.client_idx);
                            p.dma2_wait += (sc_core::sc_time_stamp() - t_d2);

                            p.out_l3.resize(length);
                            axi_read_bytes(slot_addr, p.out_l3.data(), length);
                            p.action = cached ? "DL_CACHE_HIT" : "DL_DMA_HIT";
                        }
                    }
                }
            }
            p.end = sc_core::sc_time_stamp();
        }
    }

    /* Drain all in-flight UL packets through DTD + Core0 N45 chain */
    while (bidi->ul_retired < bidi->ul_submitted) {
        wait(bidi->dtd_done);
    }

    std::cout << "[U380 VP Bidi] completed=" << bidi->packets.size()
              << " dtd_events=" << bidi->dtd_events
              << " n45_events=" << bidi->n45_events
              << " dl_preemptions=" << bidi->preemptions << "\n";

    auto& out = bidi->results;
    out << "dir\tarrival_us\tstart_us\tend_us\taction\tdma1_us\tdma2_us\toverflow\tl3_hex\tqueue_us\tdtd_us\n"
        << std::fixed << std::setprecision(6);
    const auto us = [](sc_core::sc_time t) { return t.to_seconds() * 1e6; };
    constexpr char digits[] = "0123456789abcdef";
    for (const auto& p : bidi->packets) {
        out << p.dir << '\t' << p.arrival_us << '\t' << us(p.start - epoch) << '\t'
            << us(p.end - epoch) << '\t' << (p.action ? p.action : "MISSING") << '\t'
            << us(p.dma1_wait) << '\t' << us(p.dma2_wait) << '\t'
            << (p.overflow_hit ? 1 : 0) << '\t';
        for (uint8_t b : p.out_l3) out << digits[b >> 4] << digits[b & 15];
        out << '\t' << us(p.queue_wait) << '\t' << us(p.dtd_wait) << '\n';
        if (p.action) ++bidi->completed;
    }
}

}  // namespace u380

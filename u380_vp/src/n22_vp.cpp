#include "n22_vp.hpp"
#include "axi_xbar_tlm.hpp"
#include "hyperram_tlm.hpp"
#include "u380_mem_map.hpp"
#include "ul_replay.hpp"
#include "bidi_replay.hpp"
#include <deque>
#include <iomanip>

#include "core/rv32/elf_loader.h"
#include "core/rv32/iss.h"
#include "core/rv32/mem.h"
#include "platform/common/bus.h"
#include "util/propertytree.h"

#include <tlm_utils/simple_initiator_socket.h>
#include <tlm_utils/simple_target_socket.h>

#include <cmath>
#include <fstream>
#include <optional>
#include <stdexcept>

namespace u380 {
namespace {

struct LocalMemory : load_if {
    SimpleMemTlm& memory;
    const uint32_t base;

    LocalMemory(SimpleMemTlm& memory, uint32_t base) : memory(memory), base(base) {}

    uint64_t get_size() override { return memory.size(); }
    bool covers(uint32_t addr, uint32_t size) const {
        return addr >= base && uint64_t(addr) + size <= base + memory.size();
    }

    void load_data(const char* src, uint64_t offset, size_t size) override {
        if (offset > memory.size() || size > memory.size() - offset)
            throw std::runtime_error("ELF data outside local memory");
        std::memcpy(memory.raw_ptr() + offset, src, size);
    }
    void load_zero(uint64_t offset, size_t size) override {
        if (offset > memory.size() || size > memory.size() - offset)
            throw std::runtime_error("ELF zero fill outside local memory");
        std::memset(memory.raw_ptr() + offset, 0, size);
    }
};

// VP++ skips PT_LOADs outside a particular bank. Validate the complete image
// against both banks before asking the loader to populate each one by VMA.
uint32_t load_image(const std::string& path, LocalMemory& code, LocalMemory& data) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) throw std::runtime_error("Cannot open ELF: " + path);
    const uint64_t size = in.tellg();
    in.seekg(0);
    rv32::Elf32_Ehdr header{};
    if (!in.read(reinterpret_cast<char*>(&header), sizeof(header)) ||
        std::memcmp(header.e_ident, "\177ELF\1\1\1", 7) || header.e_machine != 243 ||
        header.e_type != 2 || header.e_version != 1 || header.e_ehsize != sizeof(header) ||
        !(header.e_flags & 8) || (header.e_flags & 6) || (header.e_entry & 1) ||
        header.e_phentsize != sizeof(rv32::Elf32_Phdr) || header.e_phoff % 4 ||
        uint64_t(header.e_phoff) + header.e_phnum * sizeof(rv32::Elf32_Phdr) > size)
        throw std::runtime_error("Expected ELF32 little-endian RISC-V executable with RVE soft-float ABI");

    bool executable = false;
    for (unsigned i = 0; i < header.e_phnum; ++i) {
        rv32::Elf32_Phdr seg{};
        in.seekg(header.e_phoff + i * sizeof(seg));
        if (!in.read(reinterpret_cast<char*>(&seg), sizeof(seg)))
            throw std::runtime_error("Truncated program header");
        if (seg.p_type != rv32::PT_LOAD) continue;
        if (seg.p_filesz > seg.p_memsz || uint64_t(seg.p_offset) + seg.p_filesz > size ||
            (!code.covers(seg.p_vaddr, seg.p_memsz) && !data.covers(seg.p_vaddr, seg.p_memsz)))
            throw std::runtime_error("Invalid PT_LOAD or wrong memory profile");
        if ((seg.p_flags & 1) && code.covers(seg.p_vaddr, seg.p_filesz) &&
            header.e_entry >= seg.p_vaddr && header.e_entry < uint64_t(seg.p_vaddr) + seg.p_filesz)
            executable = true;
        // A ROM startup may copy initialized data from its load address.
        if (seg.p_filesz && seg.p_paddr != seg.p_vaddr) {
            if (!code.covers(seg.p_paddr, seg.p_filesz))
                throw std::runtime_error("Unexpected ROM load address");
            in.seekg(seg.p_offset);
            auto* dst = code.memory.raw_ptr() + (seg.p_paddr - code.base);
            if (!in.read(reinterpret_cast<char*>(dst), seg.p_filesz))
                throw std::runtime_error("Truncated ROM segment");
        }
    }
    if (!executable) throw std::runtime_error("ELF entry is outside executable ILM");
    rv32::ELFLoader loader(path.c_str());
    loader.load_executable_image(code, code.get_size(), code.base);
    loader.load_executable_image(data, data.get_size(), data.base);
    return loader.get_entrypoint();
}

struct TimeSource : clint_if {
    uint64_t update_and_get_mtime() override {
        return uint64_t(sc_core::sc_time_stamp().to_seconds() * 60e6);
    }
};

struct N22TimingCounters {
    uint64_t ilm_fetches   = 0;
    uint64_t dlm_accesses  = 0;
    uint64_t ext_accesses  = 0;
    uint64_t dma_polls     = 0;
    double   dlm_delay_ns  = 0.0;
    double   mmio_delay_ns = 0.0;
    double   dma_poll_ns   = 0.0;
};

/**
 * Tightly-Coupled Local Memory (ILM/DLM) + External AXI Router for Andes N22.
 * Separates 0-wait local ILM fetch, 1-cycle local DLM port (bypassing AXI crossbar),
 * external AXI/SRAM/MMIO latency, and DMA1/DMA2 status polling wait time.
 */
struct N22LocalBus : sc_core::sc_module {
    tlm_utils::simple_target_socket<N22LocalBus>    cpu_sock{"cpu_sock"};
    tlm_utils::simple_initiator_socket<N22LocalBus> ext_sock{"ext_sock"};

    SimpleMemTlm& dlm;
    const uint32_t dlm_base;
    const sc_core::sc_time dlm_latency;
    N22TimingCounters& stats;

    N22LocalBus(sc_core::sc_module_name name, SimpleMemTlm& dlm_ref, uint32_t base,
                sc_core::sc_time dlm_lat, N22TimingCounters& counters)
        : sc_core::sc_module(name), dlm(dlm_ref), dlm_base(base),
          dlm_latency(dlm_lat), stats(counters) {
        cpu_sock.register_b_transport(this, &N22LocalBus::b_transport);
    }

    void b_transport(tlm::tlm_generic_payload& tr, sc_core::sc_time& delay) {
        const uint32_t addr = static_cast<uint32_t>(tr.get_address());
        const uint32_t len  = tr.get_data_length();

        // Direct 1-cycle N22 DLM port (no AXI crossbar hop)
        if (addr >= dlm_base && uint64_t(addr) + len <= uint64_t(dlm_base) + dlm.size()) {
            const uint32_t off = addr - dlm_base;
            if (tr.is_read()) {
                std::memcpy(tr.get_data_ptr(), dlm.raw_ptr() + off, len);
            } else if (tr.is_write()) {
                std::memcpy(dlm.raw_ptr() + off, tr.get_data_ptr(), len);
            }
            delay += dlm_latency;
            ++stats.dlm_accesses;
            stats.dlm_delay_ns += dlm_latency.to_seconds() * 1e9;
            tr.set_response_status(tlm::TLM_OK_RESPONSE);
            return;
        }

        // External AXI / Shared SRAM / MMIO / HyperRAM
        const sc_core::sc_time before_abs = sc_core::sc_time_stamp() + delay;
        ext_sock->b_transport(tr, delay);
        const sc_core::sc_time after_abs  = sc_core::sc_time_stamp() + delay;
        const double delta_ns = (after_abs - before_abs).to_seconds() * 1e9;
        ++stats.ext_accesses;

        const bool is_dma_status_poll = tr.is_read() && (
            addr == (DMA1_NAT_MMIO_BASE + offsetof(nat_prefetch_dma_regs_t, status)) ||
            addr == (DMA2_SG_MMIO_BASE + 0x04U));
        if (is_dma_status_poll) {
            ++stats.dma_polls;
            stats.dma_poll_ns += delta_ns;
        } else {
            stats.mmio_delay_ns += delta_ns;
        }
    }
};

struct InstructionPort : instr_memory_if {
    rv32::CombinedMemoryInterface& memory;
    rv32::ISS& cpu;
    const bool trace;
    SimpleMemTlm* direct_ilm = nullptr;
    uint32_t direct_ilm_base = 0;
    N22TimingCounters* stats = nullptr;
    uint64_t fetched = 0;
    uint64_t compressed = 0;

    InstructionPort(rv32::CombinedMemoryInterface& memory, rv32::ISS& cpu, bool trace,
                    SimpleMemTlm* ilm_ptr = nullptr, uint32_t ilm_base = 0,
                    N22TimingCounters* counters = nullptr)
        : memory(memory), cpu(cpu), trace(trace),
          direct_ilm(ilm_ptr), direct_ilm_base(ilm_base), stats(counters) {}

    uint32_t load_instr(uint64_t pc) override {
        uint32_t word = 0;
        if (direct_ilm && pc >= direct_ilm_base &&
            pc + 2 <= uint64_t(direct_ilm_base) + direct_ilm->size()) {
            // Tightly-coupled ILM fetch: 0 AXI crossbar overhead (1 issue cycle accounted by ISS)
            const uint64_t off = pc - direct_ilm_base;
            if (off + 4 <= direct_ilm->size()) {
                std::memcpy(&word, direct_ilm->raw_ptr() + off, 4);
            } else {
                uint16_t half = 0;
                std::memcpy(&half, direct_ilm->raw_ptr() + off, 2);
                word = half;
            }
            if (stats) ++stats->ilm_fetches;
        } else {
            word = memory.load_instr(pc);
        }
        ++fetched;
        if ((word & 3) != 3) {
            ++compressed;
            word &= 0xffff;
        }
        if (trace) {
            PerfettoTracer::instance().add_instant(TraceLane::N22_CORE2, "N22_Fetch", "fetch",
                cpu.quantum_keeper.get_current_time().to_seconds() * 1e9,
                "{\"pc\":" + std::to_string(pc) + ",\"opcode\":" + std::to_string(word) + "}");
        }
        return word;
    }
};

struct ExitPort : sc_core::sc_module {
    tlm_utils::simple_target_socket<ExitPort> socket{"socket"};
    rv32::ISS& cpu;
    std::optional<uint32_t> status;

    ExitPort(sc_core::sc_module_name name, rv32::ISS& cpu) : sc_module(name), cpu(cpu) {
        socket.register_b_transport(this, &ExitPort::transport);
    }

    void transport(tlm::tlm_generic_payload& tr, sc_core::sc_time&) {
        if (!tr.is_write() || tr.get_address() || tr.get_data_length() != 4) {
            tr.set_response_status(tlm::TLM_COMMAND_ERROR_RESPONSE);
            return;
        }
        uint32_t value;
        std::memcpy(&value, tr.get_data_ptr(), sizeof(value));
        status = value;
        tr.set_response_status(tlm::TLM_OK_RESPONSE);
        cpu.sys_exit();
    }
};

// U380 UART2 exposes 16550 registers at +0x20 with a four-byte stride.
// TX is always ready. DLAB writes program the divisor, not console output.
struct BootUart : sc_core::sc_module {
    tlm_utils::simple_target_socket<BootUart> socket{"socket"};
    rv32::ISS& cpu;
    std::string marker;
    std::string output;
    uint32_t lcr = 0;
    bool matched = false;

    BootUart(sc_core::sc_module_name name, rv32::ISS& cpu, const std::string& marker)
        : sc_module(name), cpu(cpu), marker(marker) {
        socket.register_b_transport(this, &BootUart::transport);
    }

    void transport(tlm::tlm_generic_payload& tr, sc_core::sc_time& delay) {
        const auto offset = tr.get_address();
        const auto size = tr.get_data_length();
        if ((offset & 3) || (size != 4 && size != 1)) {
            tr.set_response_status(tlm::TLM_ADDRESS_ERROR_RESPONSE);
            return;
        }
        uint32_t value = 0;
        if (tr.is_read()) {
            if (offset == 12) value = lcr;
            if (offset == 20) value = 0x60;
            std::memcpy(tr.get_data_ptr(), &value, size);
        } else if (tr.is_write()) {
            std::memcpy(&value, tr.get_data_ptr(), size);
            if (offset == 12) lcr = value;
            if (offset == 0 && !(lcr & 0x80)) {
                output.push_back(static_cast<char>(value));
                if (!marker.empty() && output.ends_with(marker)) {
                    matched = true;
                    cpu.sys_exit();
                }
            }
        }
        delay += sc_core::sc_time(5.0, sc_core::SC_NS);
        tr.set_response_status(tlm::TLM_OK_RESPONSE);
    }
};

} // namespace

int run_n22_elf(const N22Boot& boot, const std::string& trace, double mhz, double sim_us,
                AxiXbarTlm& bus, SimpleMemTlm& dlm, SimpleMemTlm& sram) {
    const sc_core::sc_time period(1000.0 / mhz, sc_core::SC_NS);
    tlm::tlm_global_quantum::instance().set(period * 10);
    VPPP_PROPERTY_SET("ISS", "clock_cycle_period", sc_core::sc_time, period);
    VPPP_PROPERTY_SET("ISS", "use_legacy_instr_clock_cycle_model", uint64_t, 0);
    SimpleMemTlm ilm("n22_ilm", boot.target ? N22_ILM_SIZE : BOARD_ILM_SIZE, 0, 1600);
    LocalMemory code(ilm, boot.target ? N22_ILM_BASE : BOARD_ILM_BASE);
    LocalMemory data(dlm, boot.target ? N22_DLM_BASE : BOARD_DLM_BASE);
    // Poison before loading so a missing BSS zero-fill is observable.
    std::memset(dlm.raw_ptr(), 0xa5, dlm.size());
    const uint32_t entry = load_image(boot.elf, code, data);
    RV_ISA_Config isa(true);
    isa.cfg = csr_misa::E | csr_misa::M | csr_misa::A | csr_misa::C;
    rv32::ISS cpu(&isa, 2);
    rv32::CombinedMemoryInterface memory("n22_memory", cpu);
    memory.bus_lock = std::make_shared<BusLock>();
    memory.dmi_enable(false);
    memory.isock.bind(bus.in_sock);
    bus.out_sock.bind(ilm.target_sock);
    bus.add_route(code.base, code.get_size(), 7);
    ExitPort exit("n22_exit", cpu);
    bus.out_sock.bind(exit.socket);
    bus.add_route(TRACE_MMIO_BASE, 4, 8);
    std::unique_ptr<BootUart> uart;
    uint32_t mmsc_cfg = 0;  // no extended RNMI feature discovery
    uint32_t mmisc_ctl = 0; // read/write storage only
    if (!boot.target) {
        cpu.csrs.register_mapping[0xfc2] = &mmsc_cfg;
        cpu.csrs.register_mapping[0x7d0] = &mmisc_ctl;
        uart = std::make_unique<BootUart>("uart2", cpu, boot.until_uart);
        bus.out_sock.bind(uart->socket);
        bus.add_route(0x10000020, 32, 9);
    }
    TimeSource timer;
    InstructionPort instructions(memory, cpu, boot.trace_insns);
    cpu.init(&instructions, false, &memory, false, &timer, entry, data.base + data.get_size());
    rv32::DirectCoreRunner<rv32::ISS> runner(cpu);
    std::cout << "[VP++] RV32EMAC hart 2 ELF " << boot.elf << " entry=0x" << std::hex
              << entry << std::dec << " period=" << period << "\n";
    sc_core::sc_start(sim_us, sc_core::SC_US);

    // Terminated can be visible while the runner is still waiting for its
    // last quantum. Only sc_stop() after that sync confirms completion.
    const bool finished = sc_core::sc_get_status() == sc_core::SC_STOPPED &&
                          cpu.get_status() == CoreExecStatus::Terminated;
    const bool matched = uart && uart->matched;
    const auto console = uart ? uart->output : std::string{};
    uint32_t mailbox[16];
    std::memcpy(mailbox, sram.raw_ptr() + 0xff00, sizeof(mailbox));
    const auto elapsed = sc_core::sc_time_stamp().to_seconds() * 1e9;
    const auto cycles = cpu._compute_and_get_current_cycles();
    const auto count = cpu.csrs.instret.reg.val;
    const nlohmann::json summary = {
        {"entry", entry}, {"hart", cpu.get_hart_id()}, {"n22_mhz", mhz},
        {"fetched", instructions.fetched}, {"compressed", instructions.compressed},
        {"minstret", count}, {"mcycle", cycles}, {"finished", finished},
        {"exit", exit.status ? nlohmann::json(*exit.status) : nlohmann::json(nullptr)},
        {"sram", mailbox}, {"uart", console}, {"uart_matched", matched}
    };
    PerfettoTracer::instance().add_span(TraceLane::N22_CORE2, "N22_VP++_ELF", "iss", 0, elapsed,
        summary.dump(-1, ' ', true, nlohmann::json::error_handler_t::replace));
    if (!PerfettoTracer::instance().dump_json(trace)) throw std::runtime_error("Cannot write trace");
    if (!console.empty()) std::cout << console << "\n";
    std::cout << "[VP++] " << (finished ? "halt" : "timeout")
              << (matched ? " UART matched" : "")
              << (exit.status ? " status=" + std::to_string(*exit.status) : "")
              << " fetched=" << instructions.fetched << " minstret=" << count << " model_cycles=" << cycles
              << " elapsed=" << sc_core::sc_time_stamp() << "\n";
    std::cout << "SRAM";
    for (auto value : mailbox) std::cout << " " << std::hex << value;
    std::cout << std::dec << "\n";
    return finished && (boot.until_uart.empty() ? exit.status == 0 : matched) ? 0 : 1;
}


namespace {

struct N22FwMailbox {
    uint32_t rx_cmd;
    uint32_t tx_done;
    uint32_t frame_len;
    uint32_t wan_ip;
    uint32_t now_tick;
    uint32_t ddr_slot;
    uint32_t action_code;
    uint32_t out_len;
    uint32_t instret_delta;
    uint32_t cycle_delta;
    uint32_t dma1_kicks;
    uint32_t dma_err_count;
    uint32_t fw_ready;
    uint32_t rsvd[3];
};

static const char* fw_action_name(uint32_t code) {
    switch (code) {
        case 1U: return "DMA_HIT";
        case 2U: return "CACHE_HIT";
        case 3U: return "PUNT_HEADER";
        case 4U: return "PUNT_TTL";
        case 5U: return "PUNT_TCP_CONTROL";
        case 6U: return "PUNT_INDEX";
        case 7U: return "DMA_ERR";
        default: return "UNKNOWN";
    }
}

struct FwReplayHost : sc_core::sc_module {
    SimpleMemTlm& dlm;
    SimpleMemTlm& sram;
    UlReplay& replay;
    N22TimingCounters& stats;
    const double period_ns;
    const int inject_dma2_err;
    std::vector<uint32_t> pkt_instret;
    std::vector<uint32_t> pkt_cycles;
    std::vector<uint32_t> pkt_dma1;
    std::vector<uint32_t> pkt_ilm_fetches;
    std::vector<double>   pkt_dlm_cycles;
    std::vector<double>   pkt_mmio_cycles;
    std::vector<double>   pkt_dma_poll_cycles;
    std::vector<bool>     pkt_done;
    sc_core::sc_time epoch;

    SC_HAS_PROCESS(FwReplayHost);

    FwReplayHost(sc_core::sc_module_name name, SimpleMemTlm& dlm_ref,
                 SimpleMemTlm& sram_ref, UlReplay& rep,
                 N22TimingCounters& counters, double cyc_ns, int err_pkt)
        : sc_core::sc_module(name), dlm(dlm_ref), sram(sram_ref), replay(rep),
          stats(counters), period_ns(cyc_ns), inject_dma2_err(err_pkt),
          pkt_instret(rep.packets.size(), 0), pkt_cycles(rep.packets.size(), 0),
          pkt_dma1(rep.packets.size(), 0), pkt_ilm_fetches(rep.packets.size(), 0),
          pkt_dlm_cycles(rep.packets.size(), 0.0), pkt_mmio_cycles(rep.packets.size(), 0.0),
          pkt_dma_poll_cycles(rep.packets.size(), 0.0), pkt_done(rep.packets.size(), false) {
        SC_THREAD(host_thread);
    }

    void host_thread() {
        auto* mb = reinterpret_cast<volatile N22FwMailbox*>(sram.raw_ptr() + 0xF000U);
        std::memset(sram.raw_ptr() + 0xF000U, 0, sizeof(N22FwMailbox));

        wait(replay.ready);
        /* Wait for FW_READY handshake so boot & SW cache zeroing never pollute packet 0 stats */
        while (mb->fw_ready != 0x52454144U) {
            wait(sc_core::sc_time(20.0, sc_core::SC_NS));
        }
        epoch = sc_core::sc_time_stamp();
        std::cout << "[VP++ FW Boot] ready_at_us=" << (epoch.to_seconds() * 1e6)
                  << " boot_ilm_fetches=" << stats.ilm_fetches
                  << " boot_dlm_cycles=" << (stats.dlm_delay_ns / period_ns)
                  << " boot_mmio_cycles=" << (stats.mmio_delay_ns / period_ns) << "\n";
        PerfettoTracer::instance().add_instant(TraceLane::N22_CORE2, "FW_UL_Start", "replay",
                                               epoch.to_seconds() * 1e9);

        for (size_t i = 0; i < replay.packets.size(); ++i) {
            auto& pkt = replay.packets[i];
            const auto arrival = epoch + sc_core::sc_time(double(pkt.arrival_us), sc_core::SC_US);
            if (arrival > sc_core::sc_time_stamp()) wait(arrival - sc_core::sc_time_stamp());
            if (replay.submitted - replay.retired >= replay.timing.depth) {
                wait(replay.dtd_done);
            }
            pkt.start = sc_core::sc_time_stamp();
            std::memcpy(dlm.raw_ptr() + N22_USB_PING_OFFSET, pkt.frame.data(), pkt.frame.size());

            const uint32_t slot_addr = (int(i) == inject_dma2_err)
                ? 0xFFFF0000U
                : (DDR_PKT_POOL_BASE + (replay.submitted % replay.timing.depth) * UlReplay::slot_bytes);
            const uint32_t now_tick = uint32_t(uint64_t(sc_core::sc_time_stamp().to_seconds() * 100.0) + 1U);

            const N22TimingCounters before = stats;
            mb->frame_len = uint32_t(pkt.frame.size());
            mb->wan_ip    = replay.wan_ip;
            mb->now_tick  = now_tick;
            mb->ddr_slot  = slot_addr;
            mb->tx_done   = 0U;
            mb->rx_cmd    = 1U;

            while (mb->tx_done == 0U) {
                wait(sc_core::sc_time(20.0, sc_core::SC_NS));
            }
            const N22TimingCounters after = stats;

            pkt.action            = fw_action_name(mb->action_code);
            pkt_instret[i]        = mb->instret_delta;
            pkt_cycles[i]         = mb->cycle_delta;
            pkt_dma1[i]           = mb->dma1_kicks;
            pkt_ilm_fetches[i]    = uint32_t(after.ilm_fetches - before.ilm_fetches);
            pkt_dlm_cycles[i]     = (after.dlm_delay_ns - before.dlm_delay_ns) / period_ns;
            pkt_mmio_cycles[i]    = (after.mmio_delay_ns - before.mmio_delay_ns) / period_ns;
            pkt_dma_poll_cycles[i]= (after.dma_poll_ns - before.dma_poll_ns) / period_ns;
            pkt_done[i]           = true;
            ++replay.completed;

            pkt.released = sc_core::sc_time_stamp();
            if (pkt.submitted == sc_core::SC_ZERO_TIME) pkt.end = pkt.released;
            ++replay.current;
        }

        while (replay.retired < replay.submitted) wait(replay.dtd_done);
        mb->rx_cmd = 0xFFFFFFFFU;
    }
};

} // namespace

int run_n22_elf_replay(const N22Boot& boot, const std::string& trace, double mhz, double sim_us,
                       AxiXbarTlm& bus, SimpleMemTlm& dlm, SimpleMemTlm& sram, UlReplay& replay) {
    const double period_ns = 1000.0 / mhz;
    const sc_core::sc_time period(period_ns, sc_core::SC_NS);
    tlm::tlm_global_quantum::instance().set(period * 10);
    VPPP_PROPERTY_SET("ISS", "clock_cycle_period", sc_core::sc_time, period);
    VPPP_PROPERTY_SET("ISS", "use_legacy_instr_clock_cycle_model", uint64_t, 0);
    SimpleMemTlm ilm("n22_ilm", N22_ILM_SIZE, 0, 1600);
    LocalMemory code(ilm, N22_ILM_BASE);
    LocalMemory data(dlm, N22_DLM_BASE);
    std::memset(dlm.raw_ptr(), 0, dlm.size());
    const uint32_t entry = load_image(boot.elf, code, data);

    RV_ISA_Config isa(true);
    isa.cfg = csr_misa::E | csr_misa::M | csr_misa::A | csr_misa::C;
    rv32::ISS cpu(&isa, 2);
    rv32::CombinedMemoryInterface memory("n22_memory", cpu);
    memory.bus_lock = std::make_shared<BusLock>();
    memory.dmi_enable(false);

    // Tightly-coupled ILM/DLM local timing router (bypasses AXI crossbar for TCM accesses)
    N22TimingCounters timing_stats;
    N22LocalBus local_bus("n22_local_bus", dlm, N22_DLM_BASE, period, timing_stats);
    memory.isock.bind(local_bus.cpu_sock);
    local_bus.ext_sock.bind(bus.in_sock);

    bus.out_sock.bind(ilm.target_sock);
    bus.add_route(code.base, code.get_size(), 7);
    ExitPort exit("n22_exit", cpu);
    bus.out_sock.bind(exit.socket);
    bus.add_route(TRACE_MMIO_BASE, 4, 8);

    TimeSource timer;
    InstructionPort instructions(memory, cpu, boot.trace_insns, &ilm, N22_ILM_BASE, &timing_stats);
    cpu.init(&instructions, false, &memory, false, &timer, entry, data.base + data.get_size());
    rv32::DirectCoreRunner<rv32::ISS> runner(cpu);
    FwReplayHost host("fw_replay_host", dlm, sram, replay, timing_stats, period_ns, boot.inject_dma2_err);

    std::cout << "[VP++ FW Replay] RV32EMAC hart 2 ELF " << boot.elf
              << " | packets=" << replay.packets.size() << " | N22=" << mhz << " MHz"
              << " | TCM_ILM=0-wait TCM_DLM=1-cyc\n";
    sc_core::sc_start(sim_us, sc_core::SC_US);

    const bool finished = sc_core::sc_get_status() == sc_core::SC_STOPPED &&
                          cpu.get_status() == CoreExecStatus::Terminated &&
                          exit.status == 0;
    auto& out = replay.results;
    out << "arrival_us\tstart_us\tend_us\taction\tl3_hex\tminstret\tmcycle\tdma1_kicks"
        << "\tilm_fetches\tdlm_cycles\tmmio_cycles\tdma_poll_cycles\n"
        << std::fixed << std::setprecision(6);
    const auto us = [](sc_core::sc_time tm) { return tm.to_seconds() * 1e6; };
    constexpr char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < replay.packets.size(); ++i) {
        const auto& p = replay.packets[i];
        const bool ok = host.pkt_done[i];
        out << p.arrival_us << '\t' << (ok ? us(p.start - host.epoch) : 0.0) << '\t'
            << (ok ? us(p.end - host.epoch) : 0.0) << '\t'
            << (ok && p.action ? p.action : "MISSING") << '\t';
        for (uint8_t b : p.payload) out << digits[b >> 4] << digits[b & 15];
        out << '\t' << host.pkt_instret[i] << '\t' << host.pkt_cycles[i]
            << '\t' << host.pkt_dma1[i] << '\t' << host.pkt_ilm_fetches[i]
            << '\t' << host.pkt_dlm_cycles[i] << '\t' << host.pkt_mmio_cycles[i]
            << '\t' << host.pkt_dma_poll_cycles[i] << '\n';
    }
    PerfettoTracer::instance().dump_json(trace);
    const bool all_done = (replay.completed == replay.packets.size()) && (replay.submitted == replay.retired);
    std::cout << "[VP++ FW Replay] " << (finished && all_done ? "halt status=0" : "FAILED/INCOMPLETE")
              << " completed=" << replay.completed << "/" << replay.packets.size()
              << " dtd=" << replay.retired << "/" << replay.submitted
              << " total_fetched=" << instructions.fetched
              << " total_minstret=" << cpu.csrs.instret.reg.val
              << " elapsed=" << sc_core::sc_time_stamp() << "\n";
    return (finished && all_done) ? 0 : 1;
}

namespace {

struct N22BidiMailbox {
    uint32_t rx_cmd;
    uint32_t tx_done;
    uint32_t frame_len;
    uint32_t wan_ip;
    uint32_t now_tick;
    uint32_t ddr_slot;
    uint32_t action_code;
    uint32_t out_len;
    uint32_t instret_delta;
    uint32_t cycle_delta;
    uint32_t dma1_kicks;
    uint32_t dma_err_count;
    uint32_t fw_ready;
    uint32_t static_rule_count;
    uint32_t overflow_hit;
    uint32_t sched_mode;
};

static const char* bidi_fw_action_name(uint32_t code) {
    switch (code) {
        case 1U:  return "DMA_HIT";
        case 2U:  return "CACHE_HIT";
        case 3U:  return "PUNT_HEADER";
        case 4U:  return "PUNT_TTL";
        case 5U:  return "PUNT_TCP_CONTROL";
        case 6U:  return "PUNT_INDEX";
        case 7U:  return "DMA_ERR";
        case 8U:  return "OVERFLOW_DMA_HIT";
        case 9U:  return "OVERFLOW_CACHE_HIT";
        case 10U: return "DL_DMA_HIT";
        case 11U: return "DL_CACHE_HIT";
        case 12U: return "DL_STATIC_HIT";
        case 13U: return "PUNT_PORT_RANGE";
        case 14U: return "PUNT_ENTRY";
        case 15U: return "PUNT_PORT_GEN";
        case 16U: return "PUNT_CLIENT_GEN";
        default:  return "UNKNOWN";
    }
}

struct FwBidiReplayHost : sc_core::sc_module {
    SimpleMemTlm& dlm;
    SimpleMemTlm& sram;
    HyperRamTlm& hyperram;
    BidiReplay& bidi;
    sc_core::sc_event& bidi_ready;
    N22TimingCounters& stats;
    const double period_ns;
    const int inject_dma2_err;

    std::vector<uint32_t> pkt_instret;
    std::vector<uint32_t> pkt_cycles;
    std::vector<uint32_t> pkt_dma1;
    std::vector<uint32_t> pkt_ilm_fetches;
    std::vector<double>   pkt_dlm_cycles;
    std::vector<double>   pkt_mmio_cycles;
    std::vector<double>   pkt_dma_poll_cycles;
    std::vector<double>   pkt_cpu_busy_us;
    std::vector<bool>     pkt_done;
    sc_core::sc_time epoch;
    double total_cpu_busy_us = 0.0;
    double first_pkt_start_us = 0.0;
    double last_pkt_done_us = 0.0;

    SC_HAS_PROCESS(FwBidiReplayHost);

    FwBidiReplayHost(sc_core::sc_module_name name, SimpleMemTlm& dlm_ref,
                     SimpleMemTlm& sram_ref, HyperRamTlm& hyperram_ref,
                     BidiReplay& bidi_ref, sc_core::sc_event& ready_ev,
                     N22TimingCounters& counters, double cyc_ns, int err_pkt)
        : sc_core::sc_module(name), dlm(dlm_ref), sram(sram_ref), hyperram(hyperram_ref),
          bidi(bidi_ref), bidi_ready(ready_ev), stats(counters), period_ns(cyc_ns),
          inject_dma2_err(err_pkt),
          pkt_instret(bidi_ref.packets.size(), 0), pkt_cycles(bidi_ref.packets.size(), 0),
          pkt_dma1(bidi_ref.packets.size(), 0), pkt_ilm_fetches(bidi_ref.packets.size(), 0),
          pkt_dlm_cycles(bidi_ref.packets.size(), 0.0), pkt_mmio_cycles(bidi_ref.packets.size(), 0.0),
          pkt_dma_poll_cycles(bidi_ref.packets.size(), 0.0), pkt_cpu_busy_us(bidi_ref.packets.size(), 0.0),
          pkt_done(bidi_ref.packets.size(), false) {
        SC_THREAD(host_thread);
    }

    void host_thread() {
        auto* mb = reinterpret_cast<volatile N22BidiMailbox*>(sram.raw_ptr() + 0xF000U);
        std::memset(sram.raw_ptr() + 0xF000U, 0, sizeof(N22BidiMailbox));

        wait(bidi_ready);
        while (mb->fw_ready == 0U) {
            wait(sc_core::sc_time(20.0, sc_core::SC_NS));
        }
        if (mb->fw_ready != 0x42494432U) {
            std::cerr << "[VP++ Bidi FW Boot] ABI/capability mismatch: fw_ready=0x"
                      << std::hex << mb->fw_ready << " expected 0x42494432 (BID2)\n" << std::dec;
            mb->rx_cmd = 0xFFFFFFFFU;
            sc_core::sc_stop();
            return;
        }
        epoch = sc_core::sc_time_stamp();
        std::cout << "[VP++ Bidi FW Boot] ready_at_us=" << (epoch.to_seconds() * 1e6)
                  << " boot_ilm_fetches=" << stats.ilm_fetches
                  << " boot_dlm_cycles=" << (stats.dlm_delay_ns / period_ns)
                  << " boot_mmio_cycles=" << (stats.mmio_delay_ns / period_ns) << "\n";
        PerfettoTracer::instance().add_instant(TraceLane::N22_CORE2, "FW_Bidi_Start", "replay",
                                               epoch.to_seconds() * 1e9);

        std::deque<size_t> ul_q;
        std::deque<size_t> dl_q;
        size_t next_idx = 0;
        size_t dl_slot_seq = 0;
        bool have_first = false;

        auto enqueue_arrived = [&]() {
            const auto now = sc_core::sc_time_stamp();
            while (next_idx < bidi.packets.size()) {
                const auto arr = epoch + sc_core::sc_time(double(bidi.packets[next_idx].arrival_us), sc_core::SC_US);
                if (arr > now) break;
                if (bidi.packets[next_idx].dir == 'U') ul_q.push_back(next_idx);
                else dl_q.push_back(next_idx);
                ++next_idx;
            }
        };

        while (next_idx < bidi.packets.size() || !ul_q.empty() || !dl_q.empty()) {
            enqueue_arrived();
            const bool ul_has_credit = (bidi.ul_submitted - bidi.ul_retired) < bidi.timing.depth;
            const bool can_ul = !ul_q.empty() && ul_has_credit;
            const bool can_dl = !dl_q.empty();

            if (!can_ul && !can_dl) {
                const bool has_more = next_idx < bidi.packets.size();
                const bool ul_inflight = bidi.ul_submitted > bidi.ul_retired;
                if (has_more && ul_inflight) {
                    const auto next_arr = epoch + sc_core::sc_time(double(bidi.packets[next_idx].arrival_us), sc_core::SC_US);
                    const auto dt = next_arr > sc_core::sc_time_stamp()
                                        ? (next_arr - sc_core::sc_time_stamp())
                                        : sc_core::SC_ZERO_TIME;
                    wait(dt, bidi.dtd_done);
                } else if (ul_inflight) {
                    wait(bidi.dtd_done);
                } else if (has_more) {
                    const auto next_arr = epoch + sc_core::sc_time(double(bidi.packets[next_idx].arrival_us), sc_core::SC_US);
                    if (next_arr > sc_core::sc_time_stamp()) wait(next_arr - sc_core::sc_time_stamp());
                }
                continue;
            }

            size_t pkt_idx = 0;
            if (can_ul && can_dl) {
                if (bidi.packets[ul_q.front()].arrival_us <= bidi.packets[dl_q.front()].arrival_us) {
                    pkt_idx = ul_q.front();
                    ul_q.pop_front();
                } else {
                    pkt_idx = dl_q.front();
                    dl_q.pop_front();
                }
            } else if (can_dl) {
                if (!ul_q.empty()) ++bidi.preemptions; /* DL preempts backpressured UL */
                pkt_idx = dl_q.front();
                dl_q.pop_front();
            } else {
                pkt_idx = ul_q.front();
                ul_q.pop_front();
            }

            auto& p = bidi.packets[pkt_idx];
            const auto arr = epoch + sc_core::sc_time(double(p.arrival_us), sc_core::SC_US);
            p.start = sc_core::sc_time_stamp();
            p.queue_wait = (p.start > arr) ? (p.start - arr) : sc_core::SC_ZERO_TIME;
            if (!have_first) {
                first_pkt_start_us = (p.start - epoch).to_seconds() * 1e6;
                have_first = true;
            }

            const uint32_t now_tick = uint32_t(uint64_t(p.start.to_seconds() * 100.0) + 1U);
            uint32_t slot_addr = 0;
            uint32_t cmd = 0;

            if (p.dir == 'U') {
                std::memcpy(dlm.raw_ptr() + N22_USB_PING_OFFSET, p.frame.data(), p.frame.size());
                bidi.current_ul_idx = pkt_idx;
                slot_addr = (int(pkt_idx) == inject_dma2_err)
                                ? 0xFFFF0000U
                                : bidi.ul_slot_addr(bidi.ul_submitted);
                cmd = 1U;
            } else {
                std::memcpy(dlm.raw_ptr() + N22_USB_PONG_OFFSET, p.frame.data(), p.frame.size());
                slot_addr = (int(pkt_idx) == inject_dma2_err)
                                ? 0xFFFF0000U
                                : bidi.dl_slot_addr(dl_slot_seq++);
                cmd = 2U;
            }

            const N22TimingCounters before = stats;
            mb->frame_len         = uint32_t(p.frame.size());
            mb->wan_ip            = bidi.wan_ip;
            mb->now_tick          = now_tick;
            mb->ddr_slot          = slot_addr;
            mb->static_rule_count = uint32_t(bidi.static_rules.size());
            mb->tx_done           = 0U;
            mb->rx_cmd            = cmd;

            while (mb->tx_done == 0U) {
                wait(sc_core::sc_time(20.0, sc_core::SC_NS));
            }
            const auto fw_done = sc_core::sc_time_stamp();
            const N22TimingCounters after = stats;

            const double busy_us = (fw_done - p.start).to_seconds() * 1e6;
            total_cpu_busy_us += busy_us;
            last_pkt_done_us = (fw_done - epoch).to_seconds() * 1e6;

            p.action                 = bidi_fw_action_name(mb->action_code);
            p.overflow_hit           = (mb->overflow_hit != 0U);
            pkt_instret[pkt_idx]     = mb->instret_delta;
            pkt_cycles[pkt_idx]      = mb->cycle_delta;
            pkt_dma1[pkt_idx]        = mb->dma1_kicks;
            pkt_ilm_fetches[pkt_idx] = uint32_t(after.ilm_fetches - before.ilm_fetches);
            pkt_dlm_cycles[pkt_idx]  = (after.dlm_delay_ns - before.dlm_delay_ns) / period_ns;
            pkt_mmio_cycles[pkt_idx] = (after.mmio_delay_ns - before.mmio_delay_ns) / period_ns;
            pkt_dma_poll_cycles[pkt_idx] = (after.dma_poll_ns - before.dma_poll_ns) / period_ns;
            pkt_cpu_busy_us[pkt_idx] = busy_us;
            pkt_done[pkt_idx]        = true;
            ++bidi.completed;

            if (p.dir == 'D') {
                const uint32_t out_len = mb->out_len;
                if (out_len > 0U && slot_addr >= HYPERRAM_BASE &&
                    uint64_t(slot_addr - HYPERRAM_BASE) + out_len <= hyperram.size()) {
                    p.out_l3.assign(hyperram.raw_ptr() + (slot_addr - HYPERRAM_BASE),
                                    hyperram.raw_ptr() + (slot_addr - HYPERRAM_BASE) + out_len);
                }
                p.end = fw_done;
            } else {
                if (p.submitted == sc_core::SC_ZERO_TIME) {
                    p.end = fw_done;
                }
            }
        }

        while (bidi.ul_retired < bidi.ul_submitted) {
            wait(bidi.dtd_done);
        }
        mb->rx_cmd = 0xFFFFFFFFU;
    }
};

} // namespace

int run_n22_elf_bidi_replay(const N22Boot& boot, const std::string& trace, double mhz, double sim_us,
                            AxiXbarTlm& bus, SimpleMemTlm& dlm, SimpleMemTlm& sram,
                            HyperRamTlm& hyperram, BidiReplay& bidi, sc_core::sc_event& bidi_ready) {
    const double period_ns = 1000.0 / mhz;
    const sc_core::sc_time period(period_ns, sc_core::SC_NS);
    tlm::tlm_global_quantum::instance().set(period * 10);
    VPPP_PROPERTY_SET("ISS", "clock_cycle_period", sc_core::sc_time, period);
    VPPP_PROPERTY_SET("ISS", "use_legacy_instr_clock_cycle_model", uint64_t, 0);
    SimpleMemTlm ilm("n22_ilm", N22_ILM_SIZE, 0, 1600);
    LocalMemory code(ilm, N22_ILM_BASE);
    LocalMemory data(dlm, N22_DLM_BASE);
    std::memset(dlm.raw_ptr(), 0, dlm.size());
    const uint32_t entry = load_image(boot.elf, code, data);

    RV_ISA_Config isa(true);
    isa.cfg = csr_misa::E | csr_misa::M | csr_misa::A | csr_misa::C;
    rv32::ISS cpu(&isa, 2);
    rv32::CombinedMemoryInterface memory("n22_memory", cpu);
    memory.bus_lock = std::make_shared<BusLock>();
    memory.dmi_enable(false);

    N22TimingCounters timing_stats;
    N22LocalBus local_bus("n22_local_bus", dlm, N22_DLM_BASE, period, timing_stats);
    memory.isock.bind(local_bus.cpu_sock);
    local_bus.ext_sock.bind(bus.in_sock);

    bus.out_sock.bind(ilm.target_sock);
    bus.add_route(code.base, code.get_size(), 7);
    ExitPort exit("n22_exit", cpu);
    bus.out_sock.bind(exit.socket);
    bus.add_route(TRACE_MMIO_BASE, 4, 8);

    TimeSource timer;
    InstructionPort instructions(memory, cpu, boot.trace_insns, &ilm, N22_ILM_BASE, &timing_stats);
    cpu.init(&instructions, false, &memory, false, &timer, entry, data.base + data.get_size());
    rv32::DirectCoreRunner<rv32::ISS> runner(cpu);
    FwBidiReplayHost host("fw_bidi_replay_host", dlm, sram, hyperram, bidi, bidi_ready,
                          timing_stats, period_ns, boot.inject_dma2_err);

    std::cout << "[VP++ Bidi FW Replay] RV32EMAC hart 2 ELF " << boot.elf
              << " | packets=" << bidi.packets.size() << " | N22=" << mhz << " MHz"
              << " | TCM_ILM=0-wait TCM_DLM=1-cyc\n";
    sc_core::sc_start(sim_us, sc_core::SC_US);

    const bool finished = sc_core::sc_get_status() == sc_core::SC_STOPPED &&
                          cpu.get_status() == CoreExecStatus::Terminated &&
                          exit.status == 0;
    auto& out = bidi.results;
    out << "dir\tarrival_us\tstart_us\tend_us\tqueue_us\taction\toverflow\tl3_hex"
        << "\tminstret\tmcycle\tdma1_kicks\tilm_fetches\tdlm_cycles\tmmio_cycles\tdma_poll_cycles\tcpu_busy_us\n"
        << std::fixed << std::setprecision(6);
    const auto us = [](sc_core::sc_time tm) { return tm.to_seconds() * 1e6; };
    constexpr char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < bidi.packets.size(); ++i) {
        const auto& p = bidi.packets[i];
        const bool ok = host.pkt_done[i];
        out << p.dir << '\t' << p.arrival_us << '\t'
            << (ok ? us(p.start - host.epoch) : 0.0) << '\t'
            << (ok ? us(p.end - host.epoch) : 0.0) << '\t'
            << (ok ? us(p.queue_wait) : 0.0) << '\t'
            << (ok && p.action ? p.action : "MISSING") << '\t'
            << (p.overflow_hit ? 1 : 0) << '\t';
        for (uint8_t b : p.out_l3) out << digits[b >> 4] << digits[b & 15];
        out << '\t' << host.pkt_instret[i] << '\t' << host.pkt_cycles[i]
            << '\t' << host.pkt_dma1[i] << '\t' << host.pkt_ilm_fetches[i]
            << '\t' << host.pkt_dlm_cycles[i] << '\t' << host.pkt_mmio_cycles[i]
            << '\t' << host.pkt_dma_poll_cycles[i] << '\t' << host.pkt_cpu_busy_us[i] << '\n';
    }
    PerfettoTracer::instance().dump_json(trace);

    const double span_us = (host.last_pkt_done_us > host.first_pkt_start_us)
                               ? (host.last_pkt_done_us - host.first_pkt_start_us)
                               : 1e-6;
    const double cpu_util_pct = (host.total_cpu_busy_us / span_us) * 100.0;
    const double cpu_headroom_pct = (cpu_util_pct < 100.0) ? (100.0 - cpu_util_pct) : 0.0;
    const bool all_done = (bidi.completed == bidi.packets.size()) && (bidi.ul_submitted == bidi.ul_retired);
    std::cout << "[VP++ Bidi FW Replay] " << (finished && all_done ? "halt status=0" : "FAILED/INCOMPLETE")
              << " completed=" << bidi.completed << "/" << bidi.packets.size()
              << " dtd_events=" << bidi.dtd_events
              << " n45_events=" << bidi.n45_events
              << " dl_preemptions=" << bidi.preemptions
              << std::fixed << std::setprecision(3)
              << " cpu_busy_us=" << host.total_cpu_busy_us
              << " span_us=" << span_us
              << " cpu_util_pct=" << cpu_util_pct
              << " cpu_headroom_pct=" << cpu_headroom_pct
              << " total_fetched=" << instructions.fetched
              << " total_minstret=" << cpu.csrs.instret.reg.val
              << " elapsed=" << sc_core::sc_time_stamp() << "\n";
    return (finished && all_done) ? 0 : 1;
}

} // namespace u380

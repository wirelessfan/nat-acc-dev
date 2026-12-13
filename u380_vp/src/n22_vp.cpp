#include "n22_vp.hpp"
#include "axi_xbar_tlm.hpp"
#include "hyperram_tlm.hpp"
#include "u380_mem_map.hpp"

#include "core/rv32/elf_loader.h"
#include "core/rv32/iss.h"
#include "core/rv32/mem.h"
#include "platform/common/bus.h"
#include "util/propertytree.h"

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

struct InstructionPort : instr_memory_if {
    rv32::CombinedMemoryInterface& memory;
    rv32::ISS& cpu;
    const bool trace;
    uint64_t fetched = 0;
    uint64_t compressed = 0;

    InstructionPort(rv32::CombinedMemoryInterface& memory, rv32::ISS& cpu, bool trace)
        : memory(memory), cpu(cpu), trace(trace) {}

    uint32_t load_instr(uint64_t pc) override {
        uint32_t word = memory.load_instr(pc);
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

} // namespace u380

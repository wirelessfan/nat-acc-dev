#include "n22_vp.hpp"
#include "axi_xbar_tlm.hpp"
#include "hyperram_tlm.hpp"
#include "u380_mem_map.hpp"
#include "resume_latency_profiler.hpp"
#include "ul_replay.hpp"
#include "bidi_replay.hpp"
#include <deque>
#include <functional>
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

struct DwCostProfiler {
    struct RegStat {
        uint64_t reads = 0;
        uint64_t writes = 0;
        double   read_ns = 0.0;
        double   write_ns = 0.0;
    };

    const uint32_t ilm_base;
    const uint32_t ilm_size;
    std::function<bool()> is_active_fn;
    std::function<bool()> is_dma_phase_fn;
    std::function<bool()> is_nat_phase_fn;
    std::function<bool()> is_sched_phase_fn;

    std::vector<uint64_t> pc_count;
    std::vector<double>   pc_ns;
    std::vector<uint64_t> pc_dma_count;
    std::vector<double>   pc_dma_ns;
    std::vector<double>   pc_nat_ns;
    std::vector<double>   pc_sched_ns;

    bool     have_last_pc = false;
    uint32_t last_pc = 0;
    uint32_t last_word = 0;
    bool     last_active = false;
    bool     last_in_dma = false;
    bool     last_in_nat = false;
    bool     last_in_sched = false;
    double   last_time_ns = 0.0;

    uint64_t fence_total_cnt = 0;
    double   fence_total_ns = 0.0;
    uint64_t fence_wo_cnt = 0;
    double   fence_wo_ns = 0.0;
    uint64_t fence_ir_cnt = 0;
    double   fence_ir_ns = 0.0;
    uint64_t fence_other_cnt = 0;
    double   fence_other_ns = 0.0;

    uint64_t dma_fence_wo_cnt = 0;
    double   dma_fence_wo_ns = 0.0;
    uint64_t dma_fence_ir_cnt = 0;
    double   dma_fence_ir_ns = 0.0;
    uint64_t dma_fence_other_cnt = 0;
    double   dma_fence_other_ns = 0.0;

    uint64_t dlm_reads_active = 0;
    uint64_t dlm_writes_active = 0;
    uint64_t dlm_reads_dma = 0;
    uint64_t dlm_writes_dma = 0;
    double   dlm_read_ns_dma = 0.0;
    double   dlm_write_ns_dma = 0.0;
    uint64_t dlm_reads_nat = 0;
    uint64_t dlm_writes_nat = 0;
    uint64_t dlm_reads_sched = 0;
    uint64_t dlm_writes_sched = 0;
    uint64_t dlm_cmd_ring_reads = 0;
    uint64_t dlm_cmd_ring_writes = 0;
    uint64_t dlm_rsp_ring_reads = 0;
    uint64_t dlm_rsp_ring_writes = 0;
    uint64_t dlm_pkt_ctx_reads = 0;
    uint64_t dlm_pkt_ctx_writes = 0;
    uint64_t dlm_eslots_reads = 0;
    uint64_t dlm_eslots_writes = 0;

    std::map<uint32_t, RegStat> cmdq_regs;
    uint64_t cmdq_reads = 0;
    uint64_t cmdq_writes = 0;
    double   cmdq_read_ns = 0.0;
    double   cmdq_write_ns = 0.0;

    std::map<uint32_t, RegStat> dma2_regs;
    uint64_t dma2_reads = 0;
    uint64_t dma2_writes = 0;
    double   dma2_read_ns = 0.0;
    double   dma2_write_ns = 0.0;
    uint64_t dma2_reads_dma_phase = 0;
    uint64_t dma2_writes_dma_phase = 0;
    double   dma2_read_ns_dma_phase = 0.0;
    double   dma2_write_ns_dma_phase = 0.0;

    bool     last_mmio_was_poll = false;
    uint32_t last_poll_off = 0;
    uint32_t last_poll_pc = 0;
    double   last_poll_end_ns = 0.0;
    uint64_t poll_first_checks = 0;
    double   poll_first_check_ns = 0.0;
    uint64_t poll_spin_iters = 0;
    double   poll_spin_mmio_ns = 0.0;
    double   poll_spin_loop_ns = 0.0;
    double   poll_spin_total_ns = 0.0;

    explicit DwCostProfiler(uint32_t base, uint32_t size)
        : ilm_base(base), ilm_size(size),
          pc_count(size / 2U, 0U), pc_ns(size / 2U, 0.0),
          pc_dma_count(size / 2U, 0U), pc_dma_ns(size / 2U, 0.0),
          pc_nat_ns(size / 2U, 0.0), pc_sched_ns(size / 2U, 0.0) {}

    void on_fetch(uint64_t pc64, uint32_t word, double now_ns) {
        const uint32_t pc = static_cast<uint32_t>(pc64);
        if (have_last_pc) {
            const double dt = (now_ns >= last_time_ns) ? (now_ns - last_time_ns) : 0.0;
            if (last_active && last_pc >= ilm_base && last_pc < ilm_base + ilm_size) {
                const uint32_t idx = (last_pc - ilm_base) >> 1U;
                pc_ns[idx] += dt;
                if (last_in_dma) pc_dma_ns[idx] += dt;
                if (last_in_nat) pc_nat_ns[idx] += dt;
                if (last_in_sched) pc_sched_ns[idx] += dt;
                if ((last_word & 0x707FU) == 0x000FU) {
                    const uint32_t pred = (last_word >> 24U) & 0xFU;
                    const uint32_t succ = (last_word >> 20U) & 0xFU;
                    ++fence_total_cnt;
                    fence_total_ns += dt;
                    if (pred == 1U && succ == 4U) {
                        ++fence_wo_cnt; fence_wo_ns += dt;
                        if (last_in_dma) { ++dma_fence_wo_cnt; dma_fence_wo_ns += dt; }
                    } else if (pred == 8U && succ == 2U) {
                        ++fence_ir_cnt; fence_ir_ns += dt;
                        if (last_in_dma) { ++dma_fence_ir_cnt; dma_fence_ir_ns += dt; }
                    } else {
                        ++fence_other_cnt; fence_other_ns += dt;
                        if (last_in_dma) { ++dma_fence_other_cnt; dma_fence_other_ns += dt; }
                    }
                }
            }
        }
        const bool active = is_active_fn ? is_active_fn() : true;
        const bool in_dma = is_dma_phase_fn ? is_dma_phase_fn() : false;
        const bool in_nat = is_nat_phase_fn ? is_nat_phase_fn() : false;
        const bool in_sched = is_sched_phase_fn ? is_sched_phase_fn() : false;
        if (active && pc >= ilm_base && pc < ilm_base + ilm_size) {
            const uint32_t idx = (pc - ilm_base) >> 1U;
            ++pc_count[idx];
            if (in_dma) ++pc_dma_count[idx];
        }
        have_last_pc = true;
        last_pc = pc;
        last_word = word;
        last_active = active;
        last_in_dma = in_dma;
        last_in_nat = in_nat;
        last_in_sched = in_sched;
        last_time_ns = now_ns;
    }

    void on_dlm_access(uint32_t off, bool is_write, double delta_ns) {
        if (is_active_fn && !is_active_fn()) return;
        if (is_write) ++dlm_writes_active; else ++dlm_reads_active;
        if (is_dma_phase_fn && is_dma_phase_fn()) {
            if (is_write) { ++dlm_writes_dma; dlm_write_ns_dma += delta_ns; }
            else          { ++dlm_reads_dma;  dlm_read_ns_dma  += delta_ns; }
        } else if (is_nat_phase_fn && is_nat_phase_fn()) {
            if (is_write) ++dlm_writes_nat; else ++dlm_reads_nat;
        } else if (is_sched_phase_fn && is_sched_phase_fn()) {
            if (is_write) ++dlm_writes_sched; else ++dlm_reads_sched;
        }
        if (off >= 0x7000U && off < 0x7400U) {
            if (is_write) ++dlm_cmd_ring_writes; else ++dlm_cmd_ring_reads;
        } else if (off >= 0x7400U && off < 0x7800U) {
            if (is_write) ++dlm_rsp_ring_writes; else ++dlm_rsp_ring_reads;
        } else if (off >= 0x8000U && off < 0x8800U) {
            if (is_write) ++dlm_pkt_ctx_writes; else ++dlm_pkt_ctx_reads;
        } else if (off >= 0x8800U && off < 0x8A20U) {
            if (is_write) ++dlm_eslots_writes; else ++dlm_eslots_reads;
        }
    }

    void on_cmdq_mmio(uint32_t off, bool is_write, double delta_ns) {
        if (is_active_fn && !is_active_fn()) return;
        auto& st = cmdq_regs[off];
        if (is_write) {
            ++st.writes; st.write_ns += delta_ns;
            ++cmdq_writes; cmdq_write_ns += delta_ns;
        } else {
            ++st.reads; st.read_ns += delta_ns;
            ++cmdq_reads; cmdq_read_ns += delta_ns;
        }
    }

    void on_dma2_mmio(uint32_t off, bool is_write, double before_ns, double after_ns) {
        if (is_active_fn && !is_active_fn()) return;
        const double delta_ns = (after_ns >= before_ns) ? (after_ns - before_ns) : 0.0;
        const bool in_dma = is_dma_phase_fn ? is_dma_phase_fn() : false;
        auto& st = dma2_regs[off];
        if (is_write) {
            ++st.writes; st.write_ns += delta_ns;
            ++dma2_writes; dma2_write_ns += delta_ns;
            if (in_dma) { ++dma2_writes_dma_phase; dma2_write_ns_dma_phase += delta_ns; }
            last_mmio_was_poll = false;
        } else {
            ++st.reads; st.read_ns += delta_ns;
            ++dma2_reads; dma2_read_ns += delta_ns;
            if (in_dma) { ++dma2_reads_dma_phase; dma2_read_ns_dma_phase += delta_ns; }
            const bool is_poll_reg = (off == 0x018U || off == 0x030U ||
                                      off == 0x004U || off == 0x020U || off == 0x024U);
            if (is_poll_reg) {
                const uint32_t cur_pc = last_pc;
                if (last_mmio_was_poll && off == last_poll_off && cur_pc == last_poll_pc &&
                    before_ns >= last_poll_end_ns && (before_ns - last_poll_end_ns) <= 400.0) {
                    const double loop_ns = before_ns - last_poll_end_ns;
                    ++poll_spin_iters;
                    poll_spin_mmio_ns += delta_ns;
                    poll_spin_loop_ns += loop_ns;
                    poll_spin_total_ns += (delta_ns + loop_ns);
                } else {
                    ++poll_first_checks;
                    poll_first_check_ns += delta_ns;
                }
                last_mmio_was_poll = true;
                last_poll_off = off;
                last_poll_pc = cur_pc;
                last_poll_end_ns = after_ns;
            } else {
                last_mmio_was_poll = false;
            }
        }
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
    std::function<void(uint32_t, sc_core::sc_time)> on_active_flag;
    std::function<void(uint32_t, sc_core::sc_time)> on_pkt_start;
    std::function<void(uint32_t, sc_core::sc_time)> on_phase_hook;
    std::function<void(uint32_t)> on_irq_ack;
    DwCostProfiler* profiler = nullptr;
    ResumeLatencyProfiler* resume_profiler = nullptr;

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
                if (len == 4U && (off == 0x15F0U || off == 0x15F4U || off == 0x15F8U || off == 0x15FCU)) {
                    uint32_t v = 0;
                    std::memcpy(&v, tr.get_data_ptr(), 4U);
                    const sc_core::sc_time ts = sc_core::sc_time_stamp() + delay;
                    if (off == 0x15F0U && on_active_flag) on_active_flag(v, ts);
                    else if (off == 0x15F4U && on_pkt_start) on_pkt_start(v, ts);
                    else if (off == 0x15F8U && on_phase_hook) on_phase_hook(v, ts);
                    else if (off == 0x15FCU && on_irq_ack) on_irq_ack(v);
                }
            }
            delay += dlm_latency;
            ++stats.dlm_accesses;
            const double dlm_ns = dlm_latency.to_seconds() * 1e9;
            stats.dlm_delay_ns += dlm_ns;
            if (profiler) profiler->on_dlm_access(off, tr.is_write(), dlm_ns);
            if (resume_profiler) {
                resume_profiler->on_dlm_access(off, len, tr.get_data_ptr(), tr.is_write(),
                                               (sc_core::sc_time_stamp() + delay).to_seconds() * 1e9);
            }
            tr.set_response_status(tlm::TLM_OK_RESPONSE);
            return;
        }

        // External AXI / Shared SRAM / MMIO / HyperRAM
        const sc_core::sc_time before_abs = sc_core::sc_time_stamp() + delay;
        ext_sock->b_transport(tr, delay);
        const sc_core::sc_time after_abs  = sc_core::sc_time_stamp() + delay;
        const double delta_ns = (after_abs - before_abs).to_seconds() * 1e9;
        ++stats.ext_accesses;
        if (profiler) {
            if (addr >= DMA2_SG_MMIO_BASE && addr < DMA2_SG_MMIO_BASE + MMIO_REG_WINDOW_SIZE) {
                profiler->on_dma2_mmio(addr - DMA2_SG_MMIO_BASE, tr.is_write(),
                                       before_abs.to_seconds() * 1e9, after_abs.to_seconds() * 1e9);
            } else if (addr >= DMA1_NAT_MMIO_BASE && addr < DMA1_NAT_MMIO_BASE + 0x80U) {
                profiler->on_cmdq_mmio(addr - DMA1_NAT_MMIO_BASE, tr.is_write(), delta_ns);
            }
        }
        if (resume_profiler) {
            if (addr >= DMA1_NAT_MMIO_BASE && addr < DMA1_NAT_MMIO_BASE + 0x80U && len == 4U) {
                uint32_t v = 0U;
                std::memcpy(&v, tr.get_data_ptr(), 4U);
                resume_profiler->on_cmdq_mmio(addr - DMA1_NAT_MMIO_BASE, tr.is_write(), v,
                                              before_abs.to_seconds() * 1e9, after_abs.to_seconds() * 1e9);
            } else if (addr >= DMA2_SG_MMIO_BASE && addr < DMA2_SG_MMIO_BASE + MMIO_REG_WINDOW_SIZE) {
                resume_profiler->on_dma2_mmio(addr - DMA2_SG_MMIO_BASE, tr.is_write(),
                                              after_abs.to_seconds() * 1e9);
            }
        }

        const bool is_dma_status_poll = tr.is_read() && (
            addr == (DMA1_NAT_MMIO_BASE + offsetof(nat_prefetch_dma_regs_t, status)) ||
            (addr == (DMA2_SG_MMIO_BASE + 0x04U) || addr == (DMA2_SG_MMIO_BASE + 0x20U) || addr == (DMA2_SG_MMIO_BASE + 0x24U) ||
             addr == (DMA2_SG_MMIO_BASE + 0x18U) || addr == (DMA2_SG_MMIO_BASE + 0x30U)));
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
    std::function<void(sc_core::sc_time)> on_trap_enter;
    std::function<void(sc_core::sc_time)> on_trap_exit;
    uint32_t trap_depth = 0;
    bool pending_mret = false;
    DwCostProfiler* profiler = nullptr;
    ResumeLatencyProfiler* resume_profiler = nullptr;

    InstructionPort(rv32::CombinedMemoryInterface& memory, rv32::ISS& cpu, bool trace,
                    SimpleMemTlm* ilm_ptr = nullptr, uint32_t ilm_base = 0,
                    N22TimingCounters* counters = nullptr)
        : memory(memory), cpu(cpu), trace(trace),
          direct_ilm(ilm_ptr), direct_ilm_base(ilm_base), stats(counters) {}

    uint32_t load_instr(uint64_t pc) override {
        if (on_trap_enter || on_trap_exit) {
            const uint32_t mtvec_base = cpu.csrs.mtvec.reg.val & ~3U;
            if (pending_mret) {
                pending_mret = false;
                const sc_core::sc_time now = cpu.quantum_keeper.get_current_time();
                if (mtvec_base != 0U && pc == mtvec_base) {
                    /* Back-to-back interrupt right after MRET: close prior trap, open new one */
                    if (on_trap_exit) on_trap_exit(now);
                    if (on_trap_enter) on_trap_enter(now);
                } else {
                    if (trap_depth > 0U) --trap_depth;
                    if (on_trap_exit) on_trap_exit(now);
                }
            } else if (mtvec_base != 0U && pc == mtvec_base) {
                ++trap_depth;
                if (on_trap_enter) on_trap_enter(cpu.quantum_keeper.get_current_time());
            }
        }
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
        if (profiler) {
            profiler->on_fetch(pc, word, cpu.quantum_keeper.get_current_time().to_seconds() * 1e9);
        }
        if (resume_profiler) {
            resume_profiler->on_fetch(static_cast<uint32_t>(pc));
        }
        if (trap_depth > 0U && word == 0x30200073U) {
            pending_mret = true;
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

struct N22RxDesc {
    uint32_t pkt_idx;
    uint32_t frame_len;
    uint32_t arrival_us_lo;
    uint32_t now_tick;
};

struct N22CompDesc {
    uint32_t pkt_idx;
    uint32_t is_dl;
    uint32_t action_code;
    uint32_t out_len;
    uint32_t ddr_slot;
    uint32_t instret_delta;
    uint32_t cycle_delta;
    uint32_t dma1_kicks;
    uint32_t overflow_hit;
};

static constexpr uint32_t V093_RX_RING_SIZE   = 8U;
static constexpr uint32_t V093_RX_RING_MASK   = V093_RX_RING_SIZE - 1U;
static constexpr uint32_t V093_RX_SLOT_BYTES  = 2048U;
static constexpr uint32_t V093_COMP_RING_SIZE = 32U;
static constexpr uint32_t V093_COMP_RING_MASK = V093_COMP_RING_SIZE - 1U;
static constexpr uint32_t V093_BIDI_MAGIC     = 0x42494433U; /* 'BID3' */

struct N22V093RingCtrl {
    uint32_t fw_ready;
    uint32_t shutdown;
    uint32_t wan_ip;
    uint32_t dtd_depth;
    uint32_t dl_pool_base;
    uint32_t static_rule_count;
    uint32_t static_rule_gen;
    uint32_t inject_dma2_err_idx;

    uint32_t ul_prod;
    uint32_t ul_cons;
    uint32_t dl_prod;
    uint32_t dl_cons;
    uint32_t comp_prod;
    uint32_t comp_cons;

    uint32_t dtd_retired_cnt;
    uint32_t dtd_doorbell_pkt_idx;

    uint32_t fw_ul_submitted;
    uint32_t fw_dl_preemptions;
    uint32_t fw_dma2_pipelined;
    uint32_t fw_static_fast_rejects;
    uint32_t fw_static_mask_hits;
    uint32_t fw_dma_err_count;
    uint32_t ul_pool_base;
    uint32_t irq_ctrl_flags;
    uint32_t bg_work_cycles;
    uint32_t fw_wfi_count;
    uint32_t fw_ext_irq_count;
    uint32_t fw_timer_irq_count;
    uint32_t fw_isr_cycles;
    uint32_t vp_isr_instret_total;
    uint32_t vp_isr_mcycle_total;
    uint32_t rsvd[1];

    N22RxDesc   ul_ring[V093_RX_RING_SIZE];
    N22RxDesc   dl_ring[V093_RX_RING_SIZE];
    N22CompDesc comp_ring[V093_COMP_RING_SIZE];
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
    rv32::ISS& cpu;
    const std::string irq_mode;
    const double tick_us;
    const uint32_t bg_cycles;
    bool sim_done = false;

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

    /* Hardware-monitored active/idle & per-packet accounting (DLM hooks 0x15F0/0x15F4) */
    bool boot_done = false;
    bool is_active = false;
    sc_core::sc_time active_enter_ts;
    double active_enter_dma_poll_ns = 0.0;
    double active_enter_dlm_ns = 0.0;
    double active_enter_mmio_ns = 0.0;
    uint64_t active_enter_ilm = 0;

    enum class ActivePhase { IDLE, SCHED, PKT, REAP, ISR };
    ActivePhase phase = ActivePhase::IDLE;
    int phase_pkt_idx = -1;
    ActivePhase saved_phase = ActivePhase::IDLE;
    int saved_pkt_idx = -1;
    bool isr_woke_from_idle = false;
    sc_core::sc_time phase_ts;
    uint64_t phase_ilm = 0;
    uint64_t phase_instret = 0;
    uint64_t phase_mcycle = 0;
    double phase_dlm_ns = 0.0;
    double phase_mmio_ns = 0.0;
    double phase_dma_poll_ns = 0.0;

    double total_active_ns = 0.0;
    double total_active_dma_poll_ns = 0.0;
    double total_active_dlm_ns = 0.0;
    double total_active_mmio_ns = 0.0;
    uint64_t total_active_ilm = 0;
    double scheduler_ns = 0.0;
    double dma2_reap_ns = 0.0;
    double isr_ns = 0.0;
    uint64_t isr_enter_instret = 0;
    uint64_t isr_enter_mcycle = 0;
    uint64_t total_isr_instret = 0;
    uint64_t total_isr_mcycle = 0;
    uint32_t fw_wfi_count = 0;
    uint32_t fw_ext_irq_count = 0;
    uint32_t fw_timer_irq_count = 0;
    uint32_t fw_isr_cycles = 0;

    bool have_first_active = false;
    double first_active_us = 0.0;
    double last_active_exit_us = 0.0;
    bool have_first_start = false;
    double first_pkt_start_us = 0.0;
    double last_pkt_done_us = 0.0;
    bool abi_ok = false;
    bool addr_err = false;

    uint32_t max_ul_ddr_slot = 0U;
    uint32_t min_dl_ddr_slot = 0xFFFFFFFFU;

    uint32_t fw_dl_preemptions = 0;
    uint32_t fw_dma2_pipelined = 0;
    uint32_t fw_static_fast_rejects = 0;
    uint32_t fw_static_mask_hits = 0;

    sc_core::sc_event fw_booted_ev;

    SC_HAS_PROCESS(FwBidiReplayHost);

    FwBidiReplayHost(sc_core::sc_module_name name, SimpleMemTlm& dlm_ref,
                     SimpleMemTlm& sram_ref, HyperRamTlm& hyperram_ref,
                     BidiReplay& bidi_ref, sc_core::sc_event& ready_ev,
                     N22TimingCounters& counters, double cyc_ns, int err_pkt,
                     rv32::ISS& cpu_ref, std::string irq_m, double t_us, uint32_t bg_c)
        : sc_core::sc_module(name), dlm(dlm_ref), sram(sram_ref), hyperram(hyperram_ref),
          bidi(bidi_ref), bidi_ready(ready_ev), stats(counters), period_ns(cyc_ns),
          inject_dma2_err(err_pkt), cpu(cpu_ref), irq_mode(std::move(irq_m)),
          tick_us(t_us), bg_cycles(bg_c),
          pkt_instret(bidi_ref.packets.size(), 0), pkt_cycles(bidi_ref.packets.size(), 0),
          pkt_dma1(bidi_ref.packets.size(), 0), pkt_ilm_fetches(bidi_ref.packets.size(), 0),
          pkt_dlm_cycles(bidi_ref.packets.size(), 0.0), pkt_mmio_cycles(bidi_ref.packets.size(), 0.0),
          pkt_dma_poll_cycles(bidi_ref.packets.size(), 0.0), pkt_cpu_busy_us(bidi_ref.packets.size(), 0.0),
          pkt_done(bidi_ref.packets.size(), false) {
        SC_THREAD(boot_thread);
        SC_THREAD(ul_feeder_thread);
        SC_THREAD(dl_feeder_thread);
        SC_THREAD(reaper_thread);
        if (irq_mode != "poll") {
            SC_THREAD(dtd_wake_thread);
        }
        if (tick_us > 0.0 && irq_mode == "irq") {
            SC_THREAD(tick_irq_thread);
        }
    }

    void wake_n22_ext_irq() {
        if (irq_mode != "poll") {
            cpu.trigger_external_interrupt(MachineMode);
        }
    }

    void dtd_wake_thread() {
        wait(fw_booted_ev);
        if (!abi_ok) return;
        while (!sim_done) {
            wait(bidi.dtd_done);
            if (!sim_done) wake_n22_ext_irq();
        }
    }

    void tick_irq_thread() {
        wait(fw_booted_ev);
        if (!abi_ok) return;
        const sc_core::sc_time interval(tick_us, sc_core::SC_US);
        while (!sim_done) {
            wait(interval);
            if (!sim_done) cpu.trigger_timer_interrupt();
        }
    }

    void snapshot_phase(sc_core::sc_time ts) {
        phase_ts          = ts;
        phase_ilm         = stats.ilm_fetches;
        phase_instret     = cpu.csrs.instret.reg.val;
        phase_mcycle      = cpu._compute_and_get_current_cycles();
        phase_dlm_ns      = stats.dlm_delay_ns;
        phase_mmio_ns     = stats.mmio_delay_ns;
        phase_dma_poll_ns = stats.dma_poll_ns;
    }

    void flush_phase(sc_core::sc_time ts) {
        if (!is_active || phase == ActivePhase::IDLE) return;
        const double dt_ns = (ts > phase_ts) ? (ts - phase_ts).to_seconds() * 1e9 : 0.0;
        if (phase == ActivePhase::SCHED) {
            scheduler_ns += dt_ns;
        } else if (phase == ActivePhase::ISR) {
            isr_ns += dt_ns;
        } else if (phase_pkt_idx >= 0 && size_t(phase_pkt_idx) < bidi.packets.size()) {
            const size_t i = size_t(phase_pkt_idx);
            const uint64_t now_cyc = cpu._compute_and_get_current_cycles();
            const uint32_t d_ilm   = uint32_t(stats.ilm_fetches - phase_ilm);
            pkt_cpu_busy_us[i]     += dt_ns * 1e-3;
            pkt_ilm_fetches[i]     += d_ilm;
            pkt_instret[i]         += uint32_t(cpu.csrs.instret.reg.val - phase_instret);
            pkt_cycles[i]          += uint32_t(now_cyc - phase_mcycle);
            pkt_dlm_cycles[i]      += (stats.dlm_delay_ns - phase_dlm_ns) / period_ns;
            pkt_mmio_cycles[i]     += (stats.mmio_delay_ns - phase_mmio_ns) / period_ns;
            pkt_dma_poll_cycles[i] += (stats.dma_poll_ns - phase_dma_poll_ns) / period_ns;
            if (phase == ActivePhase::REAP) {
                dma2_reap_ns += dt_ns;
            }
        }
        snapshot_phase(ts);
    }

    void handle_active_flag(uint32_t flag, sc_core::sc_time ts) {
        if (!boot_done) return;
        if (flag != 0U && !is_active) {
            is_active = true;
            active_enter_ts = ts;
            active_enter_dma_poll_ns = stats.dma_poll_ns;
            active_enter_dlm_ns = stats.dlm_delay_ns;
            active_enter_mmio_ns = stats.mmio_delay_ns;
            active_enter_ilm = stats.ilm_fetches;
            phase = ActivePhase::SCHED;
            phase_pkt_idx = -1;
            snapshot_phase(ts);
            if (!have_first_active) {
                first_active_us = (ts - epoch).to_seconds() * 1e6;
                have_first_active = true;
            }
        } else if (flag == 0U && is_active) {
            flush_phase(ts);
            is_active = false;
            phase = ActivePhase::IDLE;
            phase_pkt_idx = -1;
            if (ts > active_enter_ts) {
                total_active_ns += (ts - active_enter_ts).to_seconds() * 1e9;
            }
            total_active_dma_poll_ns += (stats.dma_poll_ns - active_enter_dma_poll_ns);
            total_active_dlm_ns += (stats.dlm_delay_ns - active_enter_dlm_ns);
            total_active_mmio_ns += (stats.mmio_delay_ns - active_enter_mmio_ns);
            total_active_ilm += (stats.ilm_fetches - active_enter_ilm);
            last_active_exit_us = (ts - epoch).to_seconds() * 1e6;
        }
    }

    void handle_pkt_start(uint32_t pkt_idx, sc_core::sc_time ts) {
        if (!boot_done || pkt_idx >= bidi.packets.size()) return;
        if (is_active) flush_phase(ts);
        auto& p = bidi.packets[pkt_idx];
        const auto arr = epoch + sc_core::sc_time(double(p.arrival_us), sc_core::SC_US);
        p.start = ts;
        p.queue_wait = (ts > arr) ? (ts - arr) : sc_core::SC_ZERO_TIME;
        if (!have_first_start) {
            first_pkt_start_us = (ts - epoch).to_seconds() * 1e6;
            have_first_start = true;
        }
        phase = ActivePhase::PKT;
        phase_pkt_idx = int(pkt_idx);
        snapshot_phase(ts);
    }

    uint32_t host_trap_depth = 0;

    void handle_trap_enter(sc_core::sc_time ts) {
        if (!boot_done) return;
        if (host_trap_depth++ > 0U) return;
        isr_enter_instret = cpu.csrs.instret.reg.val;
        isr_enter_mcycle  = cpu._compute_and_get_current_cycles();
        if (!is_active) {
            isr_woke_from_idle = true;
            handle_active_flag(1U, ts);
            saved_phase = ActivePhase::IDLE;
            saved_pkt_idx = -1;
        } else {
            isr_woke_from_idle = false;
            flush_phase(ts);
            saved_phase = phase;
            saved_pkt_idx = phase_pkt_idx;
        }
        phase = ActivePhase::ISR;
        phase_pkt_idx = -1;
        snapshot_phase(ts);
    }

    void handle_trap_exit(sc_core::sc_time ts) {
        if (!boot_done) return;
        if (host_trap_depth == 0U || --host_trap_depth > 0U) return;
        const uint64_t now_ins = cpu.csrs.instret.reg.val;
        const uint64_t now_cyc = cpu._compute_and_get_current_cycles();
        const uint64_t d_ins = (now_ins >= isr_enter_instret) ? (now_ins - isr_enter_instret) : 0ULL;
        const uint64_t d_cyc = (now_cyc >= isr_enter_mcycle)  ? (now_cyc - isr_enter_mcycle)  : 0ULL;
        total_isr_instret += d_ins;
        total_isr_mcycle  += d_cyc;
        auto* ctrl = reinterpret_cast<volatile N22V093RingCtrl*>(dlm.raw_ptr() + 0x1800U);
        ctrl->vp_isr_instret_total = uint32_t(total_isr_instret);
        ctrl->vp_isr_mcycle_total  = uint32_t(total_isr_mcycle);
        if (is_active) flush_phase(ts);
        if (isr_woke_from_idle) {
            isr_woke_from_idle = false;
            handle_active_flag(0U, ts);
        } else if (is_active) {
            phase = saved_phase;
            phase_pkt_idx = saved_pkt_idx;
            snapshot_phase(ts);
        }
    }

    void handle_phase_hook(uint32_t val, sc_core::sc_time ts) {
        if (!boot_done) return;
        if (val == 0x20000000U) {
            /* Enter ISR: may preempt active work or wake from IDLE */
            if (!is_active) {
                isr_woke_from_idle = true;
                handle_active_flag(1U, ts);
                saved_phase = ActivePhase::IDLE;
                saved_pkt_idx = -1;
            } else {
                isr_woke_from_idle = false;
                flush_phase(ts);
                saved_phase = phase;
                saved_pkt_idx = phase_pkt_idx;
            }
            phase = ActivePhase::ISR;
            phase_pkt_idx = -1;
            snapshot_phase(ts);
            return;
        }
        if (val == 0x20000001U) {
            /* Exit ISR: flush ISR duration and restore interrupted phase or IDLE */
            if (is_active) flush_phase(ts);
            if (isr_woke_from_idle) {
                isr_woke_from_idle = false;
                handle_active_flag(0U, ts);
            } else if (is_active) {
                phase = saved_phase;
                phase_pkt_idx = saved_pkt_idx;
                snapshot_phase(ts);
            }
            return;
        }
        if (!is_active) return;
        flush_phase(ts);
        if (val == 0xFFFFFFFFU) {
            phase = ActivePhase::SCHED;
            phase_pkt_idx = -1;
        } else if ((val & 0x80000000U) != 0U) {
            phase = ActivePhase::REAP;
            phase_pkt_idx = int(val & 0x3FFFFFFFU);
        } else if ((val & 0x40000000U) != 0U) {
            phase = ActivePhase::PKT;
            phase_pkt_idx = int(val & 0x3FFFFFFFU);
        }
        snapshot_phase(ts);
    }

    void boot_thread() {
        static_assert(sizeof(N22V093RingCtrl) == 1536U, "N22V093RingCtrl must be 1536 B (0x1800..0x1E00)");
        static_assert(sizeof(N22V093RingCtrl) <= 0x800U, "N22V093RingCtrl overflows DLM 0x1800..0x2000");
        auto* ctrl = reinterpret_cast<volatile N22V093RingCtrl*>(dlm.raw_ptr() + 0x1800U);
        std::memset(dlm.raw_ptr() + 0x1800U, 0, sizeof(N22V093RingCtrl));
        auto* legacy_mb_ready = reinterpret_cast<volatile uint32_t*>(sram.raw_ptr() + 0xF030U);
        *legacy_mb_ready = 0U;

        /* Populate static configuration BEFORE Core0 signals ready */
        ctrl->wan_ip              = bidi.wan_ip;
        ctrl->dtd_depth           = bidi.timing.depth;
        ctrl->ul_pool_base        = bidi.ul_pool_base();
        ctrl->dl_pool_base        = bidi.dl_pool_base();
        ctrl->static_rule_count   = uint32_t(bidi.static_rules.size());
        ctrl->static_rule_gen     = 1U;
        ctrl->inject_dma2_err_idx = (inject_dma2_err >= 0) ? uint32_t(inject_dma2_err) : 0xFFFFFFFFU;
        uint32_t irq_flags = 0U;
        if (irq_mode == "wfi") irq_flags = 1U;
        else if (irq_mode == "irq") irq_flags = 3U;
        ctrl->irq_ctrl_flags = irq_flags;
        ctrl->bg_work_cycles = bg_cycles;

        /* Wire CellularDtdTlm directly to DLM native ring counters */
        bidi.dtd_pkt_idx_ptr = &ctrl->dtd_doorbell_pkt_idx;
        bidi.dtd_retired_ptr = &ctrl->dtd_retired_cnt;

        wait(bidi_ready);
        /* Refresh static_rule_count after Core0 seed_bidi() */
        ctrl->static_rule_count = uint32_t(bidi.static_rules.size());
        ctrl->static_rule_gen   = 2U;

        while (ctrl->fw_ready == 0U && *legacy_mb_ready == 0U) {
            wait(sc_core::sc_time(20.0, sc_core::SC_NS));
        }
        if (ctrl->fw_ready != V093_BIDI_MAGIC) {
            const uint32_t seen = ctrl->fw_ready ? ctrl->fw_ready : *legacy_mb_ready;
            std::cerr << "[VP++ Bidi FW Boot] ABI/capability mismatch: fw_ready=0x"
                      << std::hex << seen << " expected 0x" << V093_BIDI_MAGIC
                      << " (BID3)\n" << std::dec;
            ctrl->shutdown = 1U;
            sc_core::sc_stop();
            return;
        }
        abi_ok = true;
        boot_done = true;
        epoch = sc_core::sc_time_stamp();
        std::cout << "[VP++ Bidi FW Boot] ready_at_us=" << (epoch.to_seconds() * 1e6)
                  << " abi=BID3 ul_pool=0x" << std::hex << bidi.ul_pool_base()
                  << " dl_pool=0x" << bidi.dl_pool_base() << std::dec
                  << " boot_ilm_fetches=" << stats.ilm_fetches
                  << " boot_dlm_cycles=" << (stats.dlm_delay_ns / period_ns)
                  << " boot_mmio_cycles=" << (stats.mmio_delay_ns / period_ns) << "\n";
        PerfettoTracer::instance().add_instant(TraceLane::N22_CORE2, "FW_Bidi_V093_Start", "replay",
                                               epoch.to_seconds() * 1e9);
        fw_booted_ev.notify(sc_core::SC_ZERO_TIME);
    }

    /* Independent UL RX Hardware Feeder (never blocks DL when UL ring is full) */
    void ul_feeder_thread() {
        wait(fw_booted_ev);
        if (!abi_ok) return;
        auto* ctrl = reinterpret_cast<volatile N22V093RingCtrl*>(dlm.raw_ptr() + 0x1800U);

        for (size_t i = 0; i < bidi.packets.size(); ++i) {
            const auto& p = bidi.packets[i];
            if (p.dir != 'U') continue;
            const auto arr = epoch + sc_core::sc_time(double(p.arrival_us), sc_core::SC_US);
            if (arr > sc_core::sc_time_stamp()) {
                wait(arr - sc_core::sc_time_stamp());
            }
            while ((ctrl->ul_prod - ctrl->ul_cons) >= V093_RX_RING_SIZE) {
                wait(sc_core::sc_time(20.0, sc_core::SC_NS));
            }
            const uint32_t now_tick = uint32_t(uint64_t(sc_core::sc_time_stamp().to_seconds() * 100.0) + 1U);
            const uint32_t slot = ctrl->ul_prod & V093_RX_RING_MASK;
            std::memcpy(dlm.raw_ptr() + N22_USB_PING_OFFSET + slot * V093_RX_SLOT_BYTES,
                        p.frame.data(), p.frame.size());
            ctrl->ul_ring[slot].pkt_idx       = uint32_t(i);
            ctrl->ul_ring[slot].frame_len     = uint32_t(p.frame.size());
            ctrl->ul_ring[slot].arrival_us_lo = uint32_t(p.arrival_us);
            ctrl->ul_ring[slot].now_tick      = now_tick;
            ctrl->ul_prod = ctrl->ul_prod + 1U;
            wake_n22_ext_irq();
        }
    }

    /* Independent DL RX Hardware Feeder (never blocked by UL ring backpressure) */
    void dl_feeder_thread() {
        wait(fw_booted_ev);
        if (!abi_ok) return;
        auto* ctrl = reinterpret_cast<volatile N22V093RingCtrl*>(dlm.raw_ptr() + 0x1800U);

        for (size_t i = 0; i < bidi.packets.size(); ++i) {
            const auto& p = bidi.packets[i];
            if (p.dir != 'D') continue;
            const auto arr = epoch + sc_core::sc_time(double(p.arrival_us), sc_core::SC_US);
            if (arr > sc_core::sc_time_stamp()) {
                wait(arr - sc_core::sc_time_stamp());
            }
            while ((ctrl->dl_prod - ctrl->dl_cons) >= V093_RX_RING_SIZE) {
                wait(sc_core::sc_time(20.0, sc_core::SC_NS));
            }
            const uint32_t now_tick = uint32_t(uint64_t(sc_core::sc_time_stamp().to_seconds() * 100.0) + 1U);
            const uint32_t slot = ctrl->dl_prod & V093_RX_RING_MASK;
            std::memcpy(dlm.raw_ptr() + N22_USB_PONG_OFFSET + slot * V093_RX_SLOT_BYTES,
                        p.frame.data(), p.frame.size());
            ctrl->dl_ring[slot].pkt_idx       = uint32_t(i);
            ctrl->dl_ring[slot].frame_len     = uint32_t(p.frame.size());
            ctrl->dl_ring[slot].arrival_us_lo = uint32_t(p.arrival_us);
            ctrl->dl_ring[slot].now_tick      = now_tick;
            ctrl->dl_prod = ctrl->dl_prod + 1U;
            wake_n22_ext_irq();
        }
    }

    void reaper_thread() {
        wait(fw_booted_ev);
        if (!abi_ok) return;
        auto* ctrl = reinterpret_cast<volatile N22V093RingCtrl*>(dlm.raw_ptr() + 0x1800U);
        const uint32_t ul_base = bidi.ul_pool_base();
        const uint32_t dl_base = bidi.dl_pool_base();
        const uint32_t dl_end  = dl_base + bidi.dl_pool_bytes();

        while (bidi.completed < bidi.packets.size()) {
            if (ctrl->comp_prod == ctrl->comp_cons) {
                wait(sc_core::sc_time(20.0, sc_core::SC_NS));
                continue;
            }
            while (ctrl->comp_prod != ctrl->comp_cons) {
                const uint32_t cidx = ctrl->comp_cons & V093_COMP_RING_MASK;
                const volatile N22CompDesc& c = ctrl->comp_ring[cidx];
                const uint32_t pkt_idx = c.pkt_idx;
                const uint32_t is_dl   = c.is_dl;
                const uint32_t act     = c.action_code;
                const uint32_t out_len = c.out_len;
                const uint32_t ddr_slot= c.ddr_slot;
                const uint32_t instret = c.instret_delta;
                const uint32_t cyc     = c.cycle_delta;
                const uint32_t d1k     = c.dma1_kicks;
                const uint32_t ovf     = c.overflow_hit;
                ctrl->comp_cons = ctrl->comp_cons + 1U;

                if (pkt_idx < bidi.packets.size() && !pkt_done[pkt_idx]) {
                    auto& p = bidi.packets[pkt_idx];
                    const auto now = sc_core::sc_time_stamp();
                    p.action                = bidi_fw_action_name(act);
                    p.overflow_hit          = (ovf != 0U);
                    (void)instret;
                    (void)cyc;
                    pkt_dma1[pkt_idx]       = d1k;
                    pkt_done[pkt_idx]       = true;
                    ++bidi.completed;

                    if (out_len > 0U && act != 7U) {
                        if (!is_dl) {
                            if (ddr_slot < ul_base || ddr_slot >= dl_base ||
                                ((ddr_slot - ul_base) % V093_RX_SLOT_BYTES) != 0U) {
                                std::cerr << "[VP++ Bidi FW AddrCheck] UL ddr_slot=0x" << std::hex << ddr_slot
                                          << " out of expected [0x" << ul_base << ", 0x" << dl_base << ")\n" << std::dec;
                                addr_err = true;
                            } else if (ddr_slot > max_ul_ddr_slot) {
                                max_ul_ddr_slot = ddr_slot;
                            }
                        } else {
                            if (ddr_slot < dl_base || ddr_slot >= dl_end ||
                                ((ddr_slot - dl_base) % V093_RX_SLOT_BYTES) != 0U) {
                                std::cerr << "[VP++ Bidi FW AddrCheck] DL ddr_slot=0x" << std::hex << ddr_slot
                                          << " out of expected [0x" << dl_base << ", 0x" << dl_end << ")\n" << std::dec;
                                addr_err = true;
                            } else if (ddr_slot < min_dl_ddr_slot) {
                                min_dl_ddr_slot = ddr_slot;
                            }
                        }
                    }

                    if (is_dl) {
                        if (out_len > 0U && ddr_slot >= HYPERRAM_BASE &&
                            uint64_t(ddr_slot - HYPERRAM_BASE) + out_len <= hyperram.size()) {
                            p.out_l3.assign(hyperram.raw_ptr() + (ddr_slot - HYPERRAM_BASE),
                                            hyperram.raw_ptr() + (ddr_slot - HYPERRAM_BASE) + out_len);
                        }
                        p.end = now;
                    } else if (out_len == 0U) {
                        p.end = now;
                    }
                    last_pkt_done_us = (now - epoch).to_seconds() * 1e6;
                }
            }
        }

        while (bidi.ul_retired < bidi.ul_submitted) {
            wait(bidi.dtd_done);
        }
        bidi.preemptions       = ctrl->fw_dl_preemptions;
        fw_dl_preemptions      = ctrl->fw_dl_preemptions;
        fw_dma2_pipelined      = ctrl->fw_dma2_pipelined;
        fw_static_fast_rejects = ctrl->fw_static_fast_rejects;
        fw_static_mask_hits    = ctrl->fw_static_mask_hits;
        fw_wfi_count           = ctrl->fw_wfi_count;
        fw_ext_irq_count       = ctrl->fw_ext_irq_count;
        fw_timer_irq_count     = ctrl->fw_timer_irq_count;
        fw_isr_cycles          = total_isr_mcycle ? uint32_t(total_isr_mcycle) : ctrl->fw_isr_cycles;
        sim_done               = true;
        ctrl->shutdown = 1U;
        wake_n22_ext_irq();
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
    cpu.block_on_wfi(boot.irq_mode != "poll");
    rv32::DirectCoreRunner<rv32::ISS> runner(cpu);
    FwBidiReplayHost host("fw_bidi_replay_host", dlm, sram, hyperram, bidi, bidi_ready,
                          timing_stats, period_ns, boot.inject_dma2_err,
                          cpu, boot.irq_mode, boot.tick_us, boot.bg_cycles);
    local_bus.on_active_flag = [&](uint32_t f, sc_core::sc_time ts) { host.handle_active_flag(f, ts); };
    local_bus.on_pkt_start   = [&](uint32_t idx, sc_core::sc_time ts) { host.handle_pkt_start(idx, ts); };
    local_bus.on_phase_hook  = [&](uint32_t val, sc_core::sc_time ts) { host.handle_phase_hook(val, ts); };
    instructions.on_trap_enter = [&](sc_core::sc_time ts) { host.handle_trap_enter(ts); };
    instructions.on_trap_exit  = [&](sc_core::sc_time ts) { host.handle_trap_exit(ts); };
    local_bus.on_irq_ack     = [&](uint32_t mask) {
        if (mask & 1U) cpu.clear_external_interrupt(MachineMode);
        if (mask & 2U) cpu.clear_timer_interrupt();
    };

    std::cout << "[VP++ Bidi FW Replay] RV32EMAC hart 2 ELF " << boot.elf
              << " | packets=" << bidi.packets.size() << " | N22=" << mhz << " MHz"
              << " | V0.9.3 NativeRing + DMA2Pipe + StaticFastReject\n";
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

    /* Compute real cross-packet DMA2 overlap directly from DMA2_SGDMA transfer spans */
    std::vector<double> pkt_start_abs_us;
    pkt_start_abs_us.reserve(bidi.packets.size());
    for (size_t i = 0; i < bidi.packets.size(); ++i) {
        if (host.pkt_done[i]) {
            pkt_start_abs_us.push_back(bidi.packets[i].start.to_seconds() * 1e6);
        }
    }
    std::sort(pkt_start_abs_us.begin(), pkt_start_abs_us.end());
    uint32_t dma2_true_overlap_count = 0U;
    double dma2_overlap_us = 0.0;
    double dma2_total_xfer_us = 0.0;
    for (const auto& ev : PerfettoTracer::instance().events()) {
        if (ev.lane != TraceLane::DMA2_SGDMA || ev.instant || ev.dur_us <= 0.0) continue;
        const double s_us = ev.ts_us;
        const double e_us = ev.ts_us + ev.dur_us;
        dma2_total_xfer_us += ev.dur_us;
        auto it = std::upper_bound(pkt_start_abs_us.begin(), pkt_start_abs_us.end(), s_us);
        if (it != pkt_start_abs_us.end() && *it < e_us) {
            ++dma2_true_overlap_count;
            dma2_overlap_us += (e_us - *it);
        }
    }
    const double dma2_overlap_pct = (dma2_total_xfer_us > 0.0)
                                        ? (dma2_overlap_us / dma2_total_xfer_us) * 100.0
                                        : 0.0;

    const double cpu_busy_us  = host.total_active_ns * 1e-3;
    const double scheduler_us = host.scheduler_ns * 1e-3;
    const double isr_us       = host.isr_ns * 1e-3;
    const double dma2_reap_us = host.dma2_reap_ns * 1e-3;
    const double dma_poll_us  = host.total_active_dma_poll_ns * 1e-3;
    const double compute_us   = (cpu_busy_us > dma_poll_us) ? (cpu_busy_us - dma_poll_us) : 0.0;
    const double win_start_us = host.have_first_active
                                    ? std::min(host.first_active_us, host.first_pkt_start_us)
                                    : host.first_pkt_start_us;
    const double win_end_us   = std::max(host.last_pkt_done_us, host.last_active_exit_us);
    const double span_us      = (win_end_us > win_start_us) ? (win_end_us - win_start_us) : 1e-6;
    const double idle_us      = (span_us > cpu_busy_us) ? (span_us - cpu_busy_us) : 0.0;
    const double cpu_util_pct = std::min(100.0, (cpu_busy_us / span_us) * 100.0);
    const double cpu_headroom_pct = std::max(0.0, 100.0 - cpu_util_pct);
    const bool all_done = !host.addr_err && (bidi.completed == bidi.packets.size()) && (bidi.ul_submitted == bidi.ul_retired);
    std::cout << "[VP++ Bidi FW Replay] " << (finished && all_done ? "halt status=0" : "FAILED/INCOMPLETE")
              << " completed=" << bidi.completed << "/" << bidi.packets.size()
              << " dtd_events=" << bidi.dtd_events
              << " n45_events=" << bidi.n45_events
              << " dl_preemptions=" << bidi.preemptions
              << std::fixed << std::setprecision(3)
              << " cpu_busy_us=" << cpu_busy_us
              << " compute_us=" << compute_us
              << " scheduler_us=" << scheduler_us
              << " isr_us=" << isr_us
              << " dma2_reap_us=" << dma2_reap_us
              << " dma_poll_us=" << dma_poll_us
              << " idle_us=" << idle_us
              << " span_us=" << span_us
              << " cpu_util_pct=" << cpu_util_pct
              << " cpu_headroom_pct=" << cpu_headroom_pct
              << " dma2_pipelined=" << host.fw_dma2_pipelined
              << " dma2_true_overlap_count=" << dma2_true_overlap_count
              << " dma2_overlap_us=" << dma2_overlap_us
              << " dma2_overlap_pct=" << dma2_overlap_pct
              << " static_fast_rejects=" << host.fw_static_fast_rejects
              << " static_mask_hits=" << host.fw_static_mask_hits
              << " max_ul_ddr_slot=0x" << std::hex << host.max_ul_ddr_slot
              << " min_dl_ddr_slot=0x" << (host.min_dl_ddr_slot == 0xFFFFFFFFU ? 0U : host.min_dl_ddr_slot) << std::dec
              << " wfi_count=" << host.fw_wfi_count
              << " ext_irq_count=" << host.fw_ext_irq_count
              << " timer_irq_count=" << host.fw_timer_irq_count
              << " fw_isr_cycles=" << host.fw_isr_cycles
              << " total_fetched=" << instructions.fetched
              << " total_minstret=" << cpu.csrs.instret.reg.val
              << " elapsed=" << sc_core::sc_time_stamp() << "\n";
    return (finished && all_done) ? 0 : 1;
}

} // namespace u380

#include "n22_rndis_host.hpp"
#include "n22_sdio_host.hpp"
#include "n22_sched_host.hpp"
#include "n22_cmdq_host.hpp"
#include "n22_pipe_host.hpp"
#include "n22_dw_dma_host.hpp"

#pragma once
/**
 * @file u380_mem_map.hpp
 * @brief U380 5G NR RedCap MiFi SoC — Unified 32-bit Virtual Platform Memory Map & IRQ Table
 *
 * Aligns strictly with nat_dataplane_spec_v06_3.h (V0.6.3 SSOT).
 */

#include <cstdint>
#include "nat_dataplane_spec_v06_3.h"

namespace u380 {

// Existing U380 hart2 bare-metal image. NATACC has its own proposed map below.
constexpr uint32_t BOARD_ILM_BASE = 0x00200000;
constexpr uint32_t BOARD_ILM_SIZE = 32 * 1024;
constexpr uint32_t BOARD_DLM_BASE = 0x00208000;
constexpr uint32_t BOARD_DLM_SIZE = 8 * 1024;

/* ============================================================================
 * 1. On-Chip Memory Regions
 * ============================================================================ */
constexpr uint32_t N22_ILM_BASE          = 0x0000'0000U;
constexpr uint32_t N22_ILM_SIZE          = 64U * 1024U;   /* 64 KB N22 Instruction Local Mem */

constexpr uint32_t N22_DLM_BASE          = 0x1000'0000U;
constexpr uint32_t N22_DLM_SIZE          = 64U * 1024U;   /* 64 KB N22 Data Local Mem (Gate G7) */
constexpr uint32_t N22_NAT_PP_OFFSET     = 0x0000'0000U;  /* 512 B DMA1 Ping-Pong (2 x 8 x 32B) */
constexpr uint32_t N22_SW_CACHE_OFFSET   = 0x0000'0200U;  /* SoA SW Elephant Cache (8x4=1248B, 16x4=2496B, 32x4=4992B) */
constexpr uint32_t N22_USB_PING_OFFSET   = 0x0000'2000U;  /* 16 KB USB/DTD Ping Buffer (V0.6.3 P0 fix: moved from 0x1000) */
constexpr uint32_t N22_USB_PONG_OFFSET   = 0x0000'6000U;  /* 16 KB USB/DTD Pong Buffer (ends at 0xA000; 24 KB free for stack/meta) */

constexpr uint32_t ONCHIP_SRAM_BASE      = 0x2000'0000U;
constexpr uint32_t ONCHIP_SRAM_SIZE      = 64U * 1024U;   /* 64 KB Shared On-Chip SRAM */
constexpr uint32_t SRAM_FLT_OFFSET       = 0x0000'0000U;  /* 16 KB FLT (8192 x 2B) */
constexpr uint32_t SRAM_UL_IDX_OFFSET    = 0x0000'4000U;  /* 32 KB UL 2-Choice Hash Index (4096 x 2 x 4B) */
constexpr uint32_t SRAM_CLIENT_OFFSET    = 0x0000'C000U;  /* 256 B Client Table (16 x 16B) */
constexpr uint32_t SRAM_STATIC_OFFSET    = 0x0000'C100U;  /* 128 B Static Rules (16 x 8B) */
constexpr uint32_t SRAM_DMA_STAT_OFFSET  = 0x0000'C200U;  /* 384 B DMA2 Per-Client Stats (16 x 24B) */
constexpr uint32_t SRAM_SW_INV_GEN_OFF   = 0x0000'C400U;  /* up to 128 B Lock-free set_inv_gen[NAT_SW_ELEPHANT_SETS] */
constexpr uint32_t SRAM_PP_FALLBACK_OFF  = 0x0000'C600U;  /* 512 B Fallback Ping-Pong (G7=0) */

/* Compile-Time Bounds Guards (V0.6.3 P0 Closure) */
static_assert((NAT_SW_ELEPHANT_SETS <= 32U &&
               (N22_SW_CACHE_OFFSET + sizeof(nat_sw_elephant_cache_t) <= N22_USB_PING_OFFSET)) ||
              (NAT_SW_ELEPHANT_SETS == 64U &&
               sizeof(nat_sw_elephant_cache_t) <= 10240U &&
               (0xA000U + sizeof(nat_sw_elephant_cache_t) + 4096U <= N22_DLM_SIZE)),
              "P0 Guard: N22 SW Elephant Cache exceeds DLM region budget!");
static_assert(N22_USB_PING_OFFSET + 16384U <= N22_USB_PONG_OFFSET,
              "P0 Guard: USB Ping overlaps USB Pong!");
static_assert(N22_USB_PONG_OFFSET + 16384U <= N22_DLM_SIZE,
              "P0 Guard: USB Pong overflows 64 KB N22 DLM!");
static_assert(SRAM_SW_INV_GEN_OFF + (sizeof(uint32_t) * NAT_SW_ELEPHANT_SETS) <= SRAM_PP_FALLBACK_OFF,
              "SRAM Guard: set_inv_gen[] overlaps SRAM_PP_FALLBACK_OFF!");
static_assert(SRAM_PP_FALLBACK_OFF + sizeof(nat_tcm_pingpong_t) <= ONCHIP_SRAM_SIZE,
              "SRAM Guard: Shared On-Chip SRAM layout exceeds 64 KB!");

/* ============================================================================
 * 2. Off-Chip HyperRAM / DDR Regions
 * ============================================================================ */
constexpr uint32_t HYPERRAM_BASE         = 0x4000'0000U;
constexpr uint32_t HYPERRAM_SIZE         = 8U * 1024U * 1024U; /* 8 MB HyperRAM / DDR */
constexpr uint32_t DDR_NAT_HOT_BASE      = HYPERRAM_BASE + 0x0000'0000U; /* 256 KB (8192 x 32B) */
constexpr uint32_t DDR_NAT_HOT_SIZE      = NAT_MAX_FLOWS * sizeof(nat_hot_entry_t); /* 256 KB */
constexpr uint32_t DDR_PKT_POOL_BASE     = HYPERRAM_BASE + 0x0010'0000U; /* uni-netbuf Payload Pool */

static_assert(DDR_NAT_HOT_SIZE == 256U * 1024U, "V0.6.3 Hot Table must be exactly 256 KB (8192 x 32B)");

/* ============================================================================
 * 3. Peripheral MMIO Regions (4 KB stride)
 * ============================================================================ */
constexpr uint32_t DMA1_NAT_MMIO_BASE    = 0x5000'0000U;  /* DMA1 (NATDMA, 0x24 bytes) */
constexpr uint32_t DMA2_SG_MMIO_BASE     = 0x5001'0000U;  /* DMA2 (DW_axi_dmac SG-DMA) */
constexpr uint32_t USB_RNDIS_MMIO_BASE   = 0x5002'0000U;  /* USB RNDIS Device Controller */
constexpr uint32_t SDIO_WIFI_MMIO_BASE   = 0x5003'0000U;  /* SDIO Wi-Fi Host Controller */
constexpr uint32_t CELL_DTD_MMIO_BASE    = 0x5004'0000U;  /* Cellular DPU / DTD Engine */
constexpr uint32_t TRACE_MMIO_BASE       = 0x5005'0000U;  /* Virtual Perfetto Trace Marker Reg */
constexpr uint32_t MMIO_REG_WINDOW_SIZE  = 0x0000'1000U;

/* ============================================================================
 * 4. Interrupt IDs (PLIC) & AXI QoS Priorities (Higher = Higher Priority)
 * ============================================================================ */
enum IrqId : uint32_t {
    IRQ_DMA1_NAT_DONE  = 1U,
    IRQ_DMA2_SG_DONE   = 2U,
    IRQ_USB_RNDIS_RX   = 3U,
    IRQ_SDIO_WIFI_RX   = 4U,
    IRQ_CELL_DTD_RX    = 5U,
    IRQ_CELL_IMS_HIPRI = 6U,
};

enum AxiQos : uint8_t {
    QOS_DMA2_SGDMA = 4U,
    QOS_N22_CORE   = 8U,
    QOS_DMA1_NAT   = 12U,  /* Higher than DMA2 to flatten HyperRAM L_p99 */
    QOS_CELL_PHY   = 15U,
};

}  // namespace u380

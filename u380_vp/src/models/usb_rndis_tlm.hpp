#pragma once
/**
 * @file usb_rndis_tlm.hpp
 * @brief USB RNDIS Device Controller TLM-2.0 Traffic Generator (5G NR RedCap cadence).
 *
 * Writes 16 KB RNDIS aggregated bursts into N22 DTCM Ping/Pong buffers and raises USB_IRQ.
 * Extension point: swap synthetic payload fill with .pcap replay or Linux TAP socket.
 */

#include <systemc>
#include <tlm>
#include <tlm_utils/simple_initiator_socket.h>
#include <cstdint>
#include <sstream>
#include <vector>

#include "perfetto_tracer.hpp"
#include "u380_mem_map.hpp"

namespace u380 {

class UsbRndisTlm : public sc_core::sc_module {
public:
    bool enabled = true;
    tlm_utils::simple_initiator_socket<UsbRndisTlm> axi_sock;
    sc_core::sc_out<bool>                           irq_rx;
    sc_core::sc_out<uint32_t>                       rx_bank_out; /* 0 = Ping, 1 = Pong */

    SC_HAS_PROCESS(UsbRndisTlm);

    UsbRndisTlm(sc_core::sc_module_name name,
                double rate_mbps = 110.0,       /* 5G NR RedCap UL peak = 110 Mbps */
                uint32_t batch_bytes = 16384U)
        : sc_core::sc_module(name),
          axi_sock("axi_sock"),
          irq_rx("irq_rx"),
          rx_bank_out("rx_bank_out"),
          rate_mbps_(rate_mbps),
          batch_bytes_(batch_bytes) {
        SC_THREAD(rx_generator_thread);
    }

private:
    void rx_generator_thread() {
        irq_rx.write(false);
        rx_bank_out.write(0U);
        if (!enabled) return;

        /* Wait briefly for Core0 N45 initialization */
        wait(sc_core::sc_time(10.0, sc_core::SC_US));

        /* 16 KB window: e.g. 110 Mbps -> 1,191.6 us; 220 Mbps -> 595.8 us */
        const double win_us = (static_cast<double>(batch_bytes_) * 8.0) / rate_mbps_;
        /* USB 2.0 HS effective Bulk transfer time (~35 MB/s -> ~468 us for 16 KB) */
        const double usb_bus_us = std::min(win_us * 0.45, (static_cast<double>(batch_bytes_) / 35.0));

        std::vector<uint8_t> dummy_agg(batch_bytes_, 0xA5);
        uint32_t bank = 0U;
        uint32_t seq  = 0U;

        while (true) {
            const double t0_ns = sc_core::sc_time_stamp().to_seconds() * 1e9;
            const uint32_t dst_addr =
                N22_DLM_BASE + ((bank == 0U) ? N22_USB_PING_OFFSET : N22_USB_PONG_OFFSET);

            /* Simulate USB Bulk DMA depositing 16 KB into Ping or Pong buffer */
            wait(sc_core::sc_time(usb_bus_us, sc_core::SC_US));

            tlm::tlm_generic_payload wr;
            wr.set_command(tlm::TLM_WRITE_COMMAND);
            wr.set_address(dst_addr);
            wr.set_data_ptr(dummy_agg.data());
            wr.set_data_length(batch_bytes_);
            wr.set_streaming_width(batch_bytes_);
            sc_core::sc_time d = sc_core::SC_ZERO_TIME;
            axi_sock->b_transport(wr, d);

            const double t1_ns = sc_core::sc_time_stamp().to_seconds() * 1e9;
            std::ostringstream args;
            args << "{\"seq\":" << seq << ",\"bank\":\"" << (bank ? "Pong" : "Ping") << "\"}";
            PerfettoTracer::instance().add_span(
                TraceLane::USB_RNDIS,
                std::string("USB_IN_16KB_") + (bank ? "Pong" : "Ping"),
                "usb", t0_ns, t1_ns - t0_ns, args.str());

            /* Notify N22 via USB RX IRQ */
            rx_bank_out.write(bank);
            irq_rx.write(true);
            wait(sc_core::sc_time(100.0, sc_core::SC_NS));
            irq_rx.write(false);

            bank ^= 1U;
            seq++;

            const double remain_us = win_us - usb_bus_us - 0.1;
            if (remain_us > 0.0) {
                wait(sc_core::sc_time(remain_us, sc_core::SC_US));
            }
        }
    }

    double   rate_mbps_;
    uint32_t batch_bytes_;
};

}  // namespace u380

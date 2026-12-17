#pragma once

#include <cstdint>

namespace u380 {

struct CmdqRspReadyEvent {
    uint64_t rsp_seq = 0;
    uint32_t rsp_prod_after = 0;
    uint32_t queue_epoch = 0;
    uint32_t cookie = 0;
    uint16_t opcode = 0;
    uint8_t  priority = 0;
    uint32_t status = 0;
    uint32_t completed_bytes = 0;
    double   t_publish_ns = 0.0;
    double   t_accept_ns = 0.0;
    double   t_eng_start_ns = 0.0;
    double   t_eng_done_ns = 0.0;
    double   t_rsp_ready_ns = 0.0;
};

}  // namespace u380

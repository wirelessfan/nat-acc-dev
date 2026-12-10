#ifndef U560_FAST_NAT_PRIV_H
#define U560_FAST_NAT_PRIV_H

#include <stdint.h>

#include "lwip/netif.h"
#include "nat.h"
#include "u560_fast_nat.h"

#define U560_ETH_HDR_LEN        14U
#define U560_ETH_TYPE_IPV4      0x0800U
#define U560_IPV4_MIN_HDR_LEN   20U
#define U560_TCP_ACK_FLAG       0x10U
#define U560_TCP_SYN_FLAG       0x02U
#define U560_TCP_FIN_FLAG       0x01U
#define U560_TCP_RST_FLAG       0x04U
#define U560_TCP_DATA_OFFSET(p) (((uint16_t)((p)[12] >> 4)) * 4U)
#define U560_ETH_ADDR_LEN       6U
#define U560_ETH_MIN_FRAME      60U

typedef enum {
    U560_FAST_NAT_DIR_UNKNOWN = 0,
    U560_FAST_NAT_DIR_INBOUND,
    U560_FAST_NAT_DIR_OUTBOUND,
} u560_fast_nat_dir_t;

typedef enum {
    U560_FAST_NAT_FWD_FALLBACK = -1,
    U560_FAST_NAT_FWD_CONSUMED = 0,
} u560_fast_nat_fwd_status_t;

typedef struct {
    uint8_t proto;
    uint16_t ip_hlen;
    uint16_t ip_len;
    uint16_t l4_len;
    in_addr_t src_ip;
    in_addr_t dst_ip;
    uint16_t src_port;
    uint16_t dst_port;
} u560_fast_nat_tuple_t;

typedef struct {
    struct netif *egress;
    struct netif *ingress;
    ipv4_nat_fast_entry_t entry;
    u560_fast_nat_dir_t dir;
} u560_fast_nat_route_t;

u560_fast_nat_fwd_status_t u560_fast_nat_forward_frame(uni_netbuf *rx_netbuf,
                                                       const uint8_t *frame,
                                                       const u560_fast_nat_tuple_t *tuple,
                                                       const u560_fast_nat_route_t *route,
                                                       u560_fast_nat_stats_snapshot *stats);

#endif /* U560_FAST_NAT_PRIV_H */

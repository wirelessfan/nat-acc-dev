#ifndef U560_FAST_NAT_H
#define U560_FAST_NAT_H

#include <stdint.h>

#include "lwip/netif.h"
#include "uni_netbuf.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    U560_FAST_NAT_MISS = 0,
    U560_FAST_NAT_HIT,
    U560_FAST_NAT_FALLBACK,
} u560_fast_nat_result_t;

typedef struct {
    uint32_t rx_packets;
    uint32_t inbound_rx;
    uint32_t outbound_rx;
    uint32_t unknown_dir;
    uint32_t no_wan_netif;
    uint32_t no_lan_netif;
    uint32_t disabled;
    uint32_t short_frame;
    uint32_t non_ipv4;
    uint32_t fragmented;
    uint32_t unsupported_proto;
    uint32_t pure_ack;
    uint32_t tcp_control;
    uint32_t lookup_miss;
    uint32_t lookup_hit;
    uint32_t inbound_miss;
    uint32_t inbound_hit;
    uint32_t outbound_miss;
    uint32_t outbound_hit;
    uint32_t dry_run_hit;
    uint32_t forwarded;
    uint32_t fallback;
    uint32_t ttl_drop;
    uint32_t mac_miss;
    uint32_t alloc_fail;
    uint32_t checksum_fail;
    uint32_t tx_fail;
} u560_fast_nat_stats_snapshot;

/**
 * Classify one ingress Ethernet frame for the fast NAT path.
 *
 * A HIT means the callee consumed the RX netbuf (forwarded or dropped).
 * A MISS/FALLBACK leaves the RX netbuf owned by the caller.
 */
u560_fast_nat_result_t u560_fast_nat_classify_and_forward(uni_netbuf *netbuf,
                                                          const uint8_t *frame,
                                                          uint32_t frame_len,
                                                          struct netif *ingress);

/** Enable or disable fast NAT classification at runtime. */
void u560_fast_nat_set_enabled(int enabled);

/** Return non-zero when fast NAT classification is enabled. */
int u560_fast_nat_is_enabled(void);

/** Copy fast NAT counters into the caller-provided snapshot. */
void u560_fast_nat_get_stats(u560_fast_nat_stats_snapshot *snapshot);

/** Clear fast NAT counters without changing the runtime enable state. */
void u560_fast_nat_reset_stats(void);

#ifdef __cplusplus
}
#endif

#endif /* U560_FAST_NAT_H */

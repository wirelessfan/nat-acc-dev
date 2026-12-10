#include "u560_fast_nat_priv.h"
#include "u560_client_traffic.h"

#include <string.h>

#include "lwip/etharp.h"
#include "lwip/err.h"
#include "lwip/pbuf.h"
#include "lwip/prot/ip.h"
#include "lwip/tcpip.h"
#include "uni_netbuf.h"
#include "virtio_netif.h"
#include "usb_rndis_core.h"
#include "usb_rndis_netif.h"
#include "netif/bridgeif.h"

#define U560_FAST_NAT_TX_CONSUMED_ERROR 2

#define U560_FAST_NAT_VIRTIO_IFNAME0 'v'
#define U560_FAST_NAT_VIRTIO_IFNAME1 'i'

static uint16_t u560_load_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static void u560_store_be16(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)(value >> 8);
    p[1] = (uint8_t)value;
}

static void u560_store_u16_raw(uint8_t *p, uint16_t value)
{
    memcpy(p, &value, sizeof(value));
}

static void u560_store_nat_ip4(uint8_t *p, in_addr_t value)
{
    uint16_t word0 = (uint16_t)(value & 0xFFFFU);
    uint16_t word1 = (uint16_t)(value >> 16);

    memcpy(p, &word0, sizeof(word0));
    memcpy(p + 2U, &word1, sizeof(word1));
}

/* RFC 1624: HC' = ~(~HC + ~m + m'), with end-around carry. */
static uint32_t u560_checksum_replace_word(uint32_t sum, uint16_t old_word, uint16_t new_word)
{
    return sum + (uint16_t)~old_word + new_word;
}

static uint16_t u560_checksum_finish(uint32_t sum)
{
    while ((sum >> 16) != 0U)
    {
        sum = (sum & 0xFFFFU) + (sum >> 16);
    }

    return (uint16_t)(~sum);
}

static int u560_fast_nat_get_lan_dst_mac(struct netif *lan,
                                         in_addr_t local_ip,
                                         uint8_t mac[U560_ETH_ADDR_LEN],
                                         u560_fast_nat_stats_snapshot *stats)
{
    ip4_addr_t ipaddr;
    struct eth_addr *eth = NULL;
    const ip4_addr_t *unused_ip = NULL;
    ssize_t idx;

    ipaddr.addr = local_ip;
#if LWIP_TCPIP_CORE_LOCKING
    /* Fall back to the bounded slow path if the core is busy. */
    if (xSemaphoreTake(lock_tcpip_core, 0) != pdTRUE)
    {
        return -1;
    }
#endif
    idx = etharp_find_addr(lan, &ipaddr, &eth, &unused_ip);
    if ((idx >= 0) && (eth != NULL))
    {
        memcpy(mac, eth->addr, U560_ETH_ADDR_LEN);
    }
    UNLOCK_TCPIP_CORE();

    if ((idx < 0) || (eth == NULL))
    {
        stats->mac_miss++;
        return -1;
    }

    return 0;
}

static int u560_fast_nat_get_outbound_mac(struct netif *wan,
                                          uint8_t mac[U560_ETH_ADDR_LEN],
                                          u560_fast_nat_stats_snapshot *stats)
{
    if (virtio_netif_get_peer_mac_or_fallback(wan, mac) != 0)
    {
        stats->mac_miss++;
        return -1;
    }

    return 0;
}

static void u560_fast_nat_set_eth_addrs(uint8_t *frame,
                                        struct netif *egress,
                                        const uint8_t dst_mac[U560_ETH_ADDR_LEN])
{
    memcpy(frame, dst_mac, U560_ETH_ADDR_LEN);
    memcpy(frame + U560_ETH_ADDR_LEN, egress->hwaddr, U560_ETH_ADDR_LEN);
}

static int u560_fast_nat_update_checksums(uint8_t *ip,
                                          const u560_fast_nat_tuple_t *tuple,
                                          const uint16_t old_addr[2],
                                          uint16_t old_port,
                                          uint16_t old_ttl_proto,
                                          u560_fast_nat_dir_t dir,
                                          u560_fast_nat_stats_snapshot *stats)
{
    uint8_t *l4 = ip + tuple->ip_hlen;
    const uint8_t *addr = ip + ((dir == U560_FAST_NAT_DIR_OUTBOUND) ? 12U : 16U);
    const uint8_t *port = l4 + ((dir == U560_FAST_NAT_DIR_OUTBOUND) ? 0U : 2U);
    uint16_t new_addr0 = u560_load_be16(addr);
    uint16_t new_addr1 = u560_load_be16(addr + 2U);
    uint16_t checksum_offset;
    uint16_t l4_checksum;
    uint32_t sum;

    if (ip[8] <= 1U)
    {
        stats->ttl_drop++;
        return -1;
    }
    if (tuple->proto == IP_PROTO_TCP)
    {
        checksum_offset = 16U;
    }
    else if (tuple->proto == IP_PROTO_UDP)
    {
        checksum_offset = 6U;
    }
    else
    {
        return -1;
    }

    ip[8]--;
    sum = (uint16_t)~u560_load_be16(ip + 10U);
    sum = u560_checksum_replace_word(sum, old_addr[0], new_addr0);
    sum = u560_checksum_replace_word(sum, old_addr[1], new_addr1);
    sum = u560_checksum_replace_word(sum, old_ttl_proto, u560_load_be16(ip + 8U));
    u560_store_be16(ip + 10U, u560_checksum_finish(sum));

    l4_checksum = u560_load_be16(l4 + checksum_offset);
    /* IPv4 UDP zero means no checksum; TCP zero is a valid checksum. */
    if ((tuple->proto == IP_PROTO_UDP) && (l4_checksum == 0U))
    {
        return 0;
    }
    sum = (uint16_t)~l4_checksum;
    sum = u560_checksum_replace_word(sum, old_addr[0], new_addr0);
    sum = u560_checksum_replace_word(sum, old_addr[1], new_addr1);
    sum = u560_checksum_replace_word(sum, old_port, u560_load_be16(port));
    l4_checksum = u560_checksum_finish(sum);
    if ((tuple->proto == IP_PROTO_UDP) && (l4_checksum == 0U))
    {
        l4_checksum = 0xFFFFU;
    }
    u560_store_be16(l4 + checksum_offset, l4_checksum);
    return 0;
}

static int u560_fast_nat_prepare_rewrite(const uint8_t *frame,
                                        const u560_fast_nat_tuple_t *tuple,
                                        const u560_fast_nat_route_t *route,
                                        uint8_t dst_mac[U560_ETH_ADDR_LEN],
                                        u560_fast_nat_stats_snapshot *stats)
{
    const uint8_t *ip = frame + U560_ETH_HDR_LEN;

    if ((route->egress == NULL) || (route->egress->linkoutput == NULL) ||
        (netif_is_up(route->egress) == 0U) || (netif_is_link_up(route->egress) == 0U))
    {
        stats->tx_fail++;
        return -1;
    }

    if (ip[8] <= 1U)
    {
        stats->ttl_drop++;
        return -1;
    }

    if (route->dir == U560_FAST_NAT_DIR_OUTBOUND)
    {
        return u560_fast_nat_get_outbound_mac(route->egress, dst_mac, stats);
    }

    if (route->dir == U560_FAST_NAT_DIR_INBOUND)
    {
        return u560_fast_nat_get_lan_dst_mac(route->egress,
                                             route->entry.local_ip,
                                             dst_mac,
                                             stats);
    }

    return -1;
}

static void u560_fast_nat_rewrite_frame(uint8_t *frame,
                                        const u560_fast_nat_tuple_t *tuple,
                                        const u560_fast_nat_route_t *route,
                                        const uint8_t dst_mac[U560_ETH_ADDR_LEN],
                                        u560_fast_nat_stats_snapshot *stats)
{
    uint8_t *ip = frame + U560_ETH_HDR_LEN;
    uint8_t *l4 = ip + tuple->ip_hlen;
    const uint8_t *addr = ip + ((route->dir == U560_FAST_NAT_DIR_OUTBOUND) ? 12U : 16U);
    const uint8_t *port = l4 + ((route->dir == U560_FAST_NAT_DIR_OUTBOUND) ? 0U : 2U);
    uint16_t old_addr[2];
    uint16_t old_port = u560_load_be16(port);
    uint16_t old_ttl_proto = u560_load_be16(ip + 8U);

    old_addr[0] = u560_load_be16(addr);
    old_addr[1] = u560_load_be16(addr + 2U);
    u560_fast_nat_set_eth_addrs(frame, route->egress, dst_mac);

    if (route->dir == U560_FAST_NAT_DIR_OUTBOUND)
    {
        u560_store_nat_ip4(ip + 12U, route->entry.external_ip);
        u560_store_u16_raw(l4, route->entry.external_port);
    }
    else
    {
        u560_store_nat_ip4(ip + 16U, route->entry.local_ip);
        u560_store_u16_raw(l4 + 2U, route->entry.local_port);
    }

    if (u560_fast_nat_update_checksums(ip, tuple, old_addr, old_port,
                                       old_ttl_proto, route->dir, stats) != 0)
    {
        stats->checksum_fail++;
    }
}

#if LWIP_SUPPORT_CUSTOM_PBUF
typedef struct
{
    struct pbuf_custom pc;
    uni_netbuf *netbuf;
} u560_fast_nat_cookie;

typedef char u560_fast_nat_cookie_size_check[
    (sizeof(u560_fast_nat_cookie) <= UNI_NETBUF_COOKIE_SIZE) ? 1 : -1];

static void u560_fast_nat_pbuf_free(struct pbuf *p)
{
    u560_fast_nat_cookie *cookie = (u560_fast_nat_cookie *)p;
    uni_netbuf *netbuf = cookie->netbuf;

    uni_netbuf_release(netbuf);
}
#endif

typedef struct
{
    uint8_t eth_hdr[U560_ETH_HDR_LEN];
    uint8_t ttl;
    uint8_t ip_chksum[2];
    uint8_t ip_src[4];
    uint8_t ip_dst[4];
    uint8_t l4_ports[4];
    uint8_t l4_chksum[2];
} u560_fast_nat_frame_backup_t;

static void u560_fast_nat_backup_frame(const u560_fast_nat_tuple_t *tuple,
                                       const uint8_t *frame,
                                       u560_fast_nat_frame_backup_t *backup)
{
    const uint8_t *ip = frame + U560_ETH_HDR_LEN;
    const uint8_t *l4 = ip + tuple->ip_hlen;

    memcpy(backup->eth_hdr, frame, sizeof(backup->eth_hdr));
    backup->ttl = ip[8];
    memcpy(backup->ip_chksum, ip + 10U, sizeof(backup->ip_chksum));
    memcpy(backup->ip_src, ip + 12U, sizeof(backup->ip_src));
    memcpy(backup->ip_dst, ip + 16U, sizeof(backup->ip_dst));
    memcpy(backup->l4_ports, l4, sizeof(backup->l4_ports));
    if (tuple->proto == IP_PROTO_TCP)
    {
        memcpy(backup->l4_chksum, l4 + 16U, sizeof(backup->l4_chksum));
    }
    else
    {
        memcpy(backup->l4_chksum, l4 + 6U, sizeof(backup->l4_chksum));
    }
}

static void u560_fast_nat_restore_frame(const u560_fast_nat_tuple_t *tuple,
                                        uint8_t *frame,
                                        const u560_fast_nat_frame_backup_t *backup)
{
    uint8_t *ip = frame + U560_ETH_HDR_LEN;
    uint8_t *l4 = ip + tuple->ip_hlen;

    memcpy(frame, backup->eth_hdr, sizeof(backup->eth_hdr));
    ip[8] = backup->ttl;
    memcpy(ip + 10U, backup->ip_chksum, sizeof(backup->ip_chksum));
    memcpy(ip + 12U, backup->ip_src, sizeof(backup->ip_src));
    memcpy(ip + 16U, backup->ip_dst, sizeof(backup->ip_dst));
    memcpy(l4, backup->l4_ports, sizeof(backup->l4_ports));
    if (tuple->proto == IP_PROTO_TCP)
    {
        memcpy(l4 + 16U, backup->l4_chksum, sizeof(backup->l4_chksum));
    }
    else
    {
        memcpy(l4 + 6U, backup->l4_chksum, sizeof(backup->l4_chksum));
    }
}

static int u560_fast_nat_is_virtio_egress(const struct netif *egress)
{
    if (egress == NULL)
    {
        return 0;
    }

    return (egress->name[0] == U560_FAST_NAT_VIRTIO_IFNAME0) &&
           (egress->name[1] == U560_FAST_NAT_VIRTIO_IFNAME1);
}

static int u560_fast_nat_try_direct_virtio_send(struct netif *egress,
                                                uni_netbuf *netbuf,
                                                uint16_t frame_len)
{
    uint32_t free_slots;

    if ((egress == NULL) || (netbuf == NULL) ||
        (u560_fast_nat_is_virtio_egress(egress) == 0))
    {
        return -1;
    }

    if (uni_netbuf_class_type(netbuf) == UNI_NETBUF_CLASS_RX_POSTED)
    {
        /*
         * Keep the posted-slot ring healthy first. The current RX slot is still
         * being processed when we sample free_count, so require one extra slot
         * above the steady-state low-water mark before borrowing it for TX.
         */
        free_slots = usb_rndis_rx_zerocopy_free_count();
        if (free_slots <= (U560_USB_RNDIS_RX_ZEROCOPY_MIN_FREE + 1U))
        {
            return -1;
        }
    }

    return virtio_netif_tx_netbuf(egress, netbuf, frame_len);
}

static int u560_fast_nat_send_frame(struct netif *egress,
                                    uni_netbuf *netbuf,
                                    uint16_t frame_len,
                                    u560_fast_nat_stats_snapshot *stats)
{
#if LWIP_SUPPORT_CUSTOM_PBUF
    u560_fast_nat_cookie *cookie;
    struct pbuf *p;
    err_t err;
    int send_ret;

    if ((egress == NULL) || (egress->linkoutput == NULL))
    {
        return -1;
    }

    send_ret = u560_fast_nat_try_direct_virtio_send(egress, netbuf, frame_len);
    if (send_ret >= 0)
    {
        return send_ret;
    }
    if (send_ret == VIRTIO_NET_TX_NO_DESC)
    {
        /* Let CP return descriptors before the linkoutput fallback. */
        vTaskDelay(3);
    }

    cookie = (u560_fast_nat_cookie *)uni_netbuf_cookie_ptr(netbuf);
    memset(cookie, 0, sizeof(*cookie));
    cookie->netbuf = netbuf;
    cookie->pc.custom_free_function = u560_fast_nat_pbuf_free;
    p = pbuf_alloced_custom(PBUF_RAW,
                            frame_len,
                            PBUF_REF,
                            &cookie->pc,
                            uni_netbuf_data(netbuf),
                            (u16_t)uni_netbuf_data_capacity(netbuf));
    if (p == NULL)
    {
        stats->alloc_fail++;
        return -1;
    }

    /* Async egress may retain p itself, not just the backing packet. */
    uni_netbuf_retain(netbuf);
#if defined(ENABLE_U560_USB) && (ENABLE_U560_USB == 1) && U560_USB_RNDIS_TX_BATCH_PUBLISH_ACTIVE
    if (usb_rndis_tx_batch_stage(egress, p, &err) == 0)
#endif
    {
        err = egress->linkoutput(egress, p);
    }
    if (err != ERR_OK)
    {
        if (netbuf->direction == UNI_NETBUF_DIR_DOWN)
        {
            uni_netbuf_note_direction_submit_error(UNI_NETBUF_DIR_DOWN);
        }
        /* A driver can retain/queue the frame even when it reports an error. */
        stats->tx_fail++;
        send_ret = U560_FAST_NAT_TX_CONSUMED_ERROR;
    }
    else
    {
        send_ret = u560_fast_nat_is_virtio_egress(egress) &&
                   !(p->flags & PBUF_FLAG_VI_TX_SENT) ? VIRTIO_NETIF_TX_RATE_DROPPED : 0;
    }
    (void)pbuf_free(p);
    return send_ret;
#else
    (void)egress;
    (void)netbuf;
    (void)frame_len;
    stats->alloc_fail++;
    return -1;
#endif
}

u560_fast_nat_fwd_status_t u560_fast_nat_forward_frame(uni_netbuf *rx_netbuf,
                                                       const uint8_t *frame,
                                                       const u560_fast_nat_tuple_t *tuple,
                                                       const u560_fast_nat_route_t *route,
                                                       u560_fast_nat_stats_snapshot *stats)
{
    uint16_t frame_len = (uint16_t)(U560_ETH_HDR_LEN + tuple->ip_len);
    uint8_t dst_mac[U560_ETH_ADDR_LEN];
    struct eth_addr dst_eth;
    struct netif *tx_egress;
    uint8_t *rx_frame;
    uni_netbuf_owner_t old_owner;
    u560_fast_nat_frame_backup_t backup;
    u560_client_traffic_ticket_t traffic_ticket;
    int send_ret;

    if ((rx_netbuf == NULL) || (frame == NULL) || (route == NULL) || (stats == NULL))
    {
        return U560_FAST_NAT_FWD_FALLBACK;
    }

    rx_frame = uni_netbuf_data(rx_netbuf);
    if ((rx_frame == NULL) || (rx_frame != frame) || (uni_netbuf_data_len(rx_netbuf) < frame_len))
    {
        return U560_FAST_NAT_FWD_FALLBACK;
    }

    if (u560_fast_nat_prepare_rewrite(frame, tuple, route, dst_mac, stats) != 0)
    {
        return U560_FAST_NAT_FWD_FALLBACK;
    }

    memcpy(dst_eth.addr, dst_mac, sizeof(dst_eth.addr));
    if (bridgeif_resolve_unicast_port(route->egress, &dst_eth, &tx_egress) != ERR_OK)
    {
        return U560_FAST_NAT_FWD_FALLBACK;
    }

    traffic_ticket.generation = 0U;
    if (u560_client_traffic_active &&
        (u560_fast_nat_is_virtio_egress(route->egress) ||
         u560_fast_nat_is_virtio_egress(route->ingress)))
    {
        uint8_t direction = (route->dir == U560_FAST_NAT_DIR_OUTBOUND) ?
                            U560_CLIENT_UP : U560_CLIENT_DOWN;
        const uint8_t *client_mac = (direction == U560_CLIENT_UP) ? frame + 6U : dst_mac;

        if (!u560_client_traffic_begin(client_mac, direction, frame_len, &traffic_ticket))
        {
            virtio_netif_note_rate_drop(direction == U560_CLIENT_DOWN);
            uni_netbuf_note_direction_drop((route->dir == U560_FAST_NAT_DIR_OUTBOUND) ?
                                           UNI_NETBUF_DIR_UP : UNI_NETBUF_DIR_DOWN);
            uni_netbuf_release(rx_netbuf);
            return U560_FAST_NAT_FWD_CONSUMED;
        }
    }

    old_owner = uni_netbuf_live_owner(rx_netbuf);
    u560_fast_nat_backup_frame(tuple, rx_frame, &backup);
    uni_netbuf_set_live_owner(rx_netbuf,
                              (route->dir == U560_FAST_NAT_DIR_OUTBOUND) ?
                              UNI_NETBUF_OWNER_VIRTIO : UNI_NETBUF_OWNER_USB);
    u560_fast_nat_rewrite_frame(rx_frame, tuple, route, dst_mac, stats);

    send_ret = u560_fast_nat_send_frame(tx_egress, rx_netbuf, frame_len, stats);
    /* An error can still transmit later, so do not refund its rate budget. */
    u560_client_traffic_finish(&traffic_ticket,
                              (send_ret == 0) || (send_ret == U560_FAST_NAT_TX_CONSUMED_ERROR));
    if (send_ret < 0)
    {
        stats->tx_fail++;
        u560_fast_nat_restore_frame(tuple, rx_frame, &backup);
        uni_netbuf_set_live_owner(rx_netbuf, old_owner);
        return U560_FAST_NAT_FWD_FALLBACK;
    }

    uni_netbuf_release(rx_netbuf);
    if (send_ret == 0) stats->forwarded++;
    return U560_FAST_NAT_FWD_CONSUMED;
}

#include "u560_fast_nat_priv.h"

#include <string.h>

#include "FreeRTOS.h"
#include "task.h"
#include "lwip/prot/ip.h"
#include "lwip/prot/tcp.h"
#include "lwip/prot/udp.h"
#include "u560_netmgr.h"

#ifndef U560_FAST_NAT_DEFAULT_ENABLE
#define U560_FAST_NAT_DEFAULT_ENABLE 1
#endif

#ifndef U560_FAST_NAT_FORWARD_ENABLE
#define U560_FAST_NAT_FORWARD_ENABLE 0
#endif

static u560_fast_nat_stats_snapshot g_fast_nat_stats;
static volatile uint32_t g_fast_nat_enabled = U560_FAST_NAT_DEFAULT_ENABLE;

static uint16_t u560_load_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint16_t u560_load_u16_raw(const uint8_t *p)
{
    uint16_t value;
    memcpy(&value, p, sizeof(value));
    return value;
}

static in_addr_t u560_load_nat_ip4(const uint8_t *p)
{
    uint16_t word0;
    uint16_t word1;

    memcpy(&word0, p, sizeof(word0));
    memcpy(&word1, p + 2U, sizeof(word1));
    return ((in_addr_t)word1 << 16) | word0;
}

static int u560_fast_nat_ipv4_header_len(const uint8_t *ip,
                                         uint32_t ip_avail,
                                         uint16_t *ip_hlen)
{
    uint16_t hlen;

    if (ip_avail < U560_IPV4_MIN_HDR_LEN)
    {
        return -1;
    }
    if ((ip[0] >> 4) != 4U)
    {
        return -1;
    }

    hlen = (uint16_t)((ip[0] & 0x0FU) * 4U);
    if ((hlen < U560_IPV4_MIN_HDR_LEN) || (hlen > ip_avail))
    {
        return -1;
    }

    *ip_hlen = hlen;
    return 0;
}

static int u560_fast_nat_is_fragmented(const uint8_t *ip)
{
    return (u560_load_be16(ip + 6U) & 0x3FFFU) != 0U;
}

static int u560_fast_nat_is_tcp_control_or_ack(const uint8_t *tcp,
                                               uint32_t tcp_avail)
{
    uint16_t tcp_hlen;
    uint8_t flags;

    if (tcp_avail < TCP_HLEN)
    {
        return 1;
    }

    tcp_hlen = U560_TCP_DATA_OFFSET(tcp);
    if ((tcp_hlen < TCP_HLEN) || (tcp_hlen > tcp_avail))
    {
        return 1;
    }

    flags = tcp[13];
    if ((flags & (U560_TCP_SYN_FLAG | U560_TCP_FIN_FLAG | U560_TCP_RST_FLAG)) != 0U)
    {
        g_fast_nat_stats.tcp_control++;
        return 1;
    }
    if (((flags & U560_TCP_ACK_FLAG) != 0U) && (tcp_avail == tcp_hlen))
    {
        g_fast_nat_stats.pure_ack++;
        return 0;
    }

    return 0;
}

static int u560_fast_nat_parse_tuple(const uint8_t *ip,
                                     uint16_t ip_hlen,
                                     uint16_t ip_len,
                                     u560_fast_nat_tuple_t *tuple)
{
    const uint8_t *l4 = ip + ip_hlen;
    uint32_t l4_len = (uint32_t)ip_len - ip_hlen;
    uint8_t proto = ip[9];

    if (proto == IP_PROTO_TCP)
    {
        if (u560_fast_nat_is_tcp_control_or_ack(l4, l4_len))
        {
            return -1;
        }
    }
    else if (proto != IP_PROTO_UDP)
    {
        g_fast_nat_stats.unsupported_proto++;
        return -1;
    }

    if (l4_len < ((proto == IP_PROTO_TCP) ? TCP_HLEN : UDP_HLEN))
    {
        g_fast_nat_stats.short_frame++;
        return -1;
    }

    tuple->proto = proto;
    tuple->ip_hlen = ip_hlen;
    tuple->ip_len = ip_len;
    tuple->l4_len = (uint16_t)l4_len;
    tuple->src_ip = u560_load_nat_ip4(ip + 12U);
    tuple->dst_ip = u560_load_nat_ip4(ip + 16U);
    tuple->src_port = u560_load_u16_raw(l4);
    tuple->dst_port = u560_load_u16_raw(l4 + 2U);
    return 0;
}

static u560_fast_nat_dir_t u560_fast_nat_get_dir(const struct netif *ingress)
{
    u560_netif_role_t role;

    if (ingress == NULL)
    {
        return U560_FAST_NAT_DIR_UNKNOWN;
    }

    role = u560_netmgr_get_netif_role(ingress);
    if (role == U560_NETIF_ROLE_WAN)
    {
        return U560_FAST_NAT_DIR_INBOUND;
    }
    if (role == U560_NETIF_ROLE_LAN)
    {
        return U560_FAST_NAT_DIR_OUTBOUND;
    }

    if ((ingress->name[0] == 'v') && (ingress->name[1] == 'i'))
    {
        return U560_FAST_NAT_DIR_INBOUND;
    }
    if ((ingress->name[0] == 'u') && (ingress->name[1] == 's'))
    {
        return U560_FAST_NAT_DIR_OUTBOUND;
    }

    return U560_FAST_NAT_DIR_UNKNOWN;
}

static struct netif *u560_fast_nat_get_wan_netif(const struct netif *ingress)
{
    struct netif *wan = u560_netmgr_get_wan_netif();

    if ((wan == NULL) || (wan == ingress) || (netif_is_up(wan) == 0U) ||
        (netif_is_link_up(wan) == 0U))
    {
        g_fast_nat_stats.no_wan_netif++;
        return NULL;
    }

    return wan;
}

static struct netif *u560_fast_nat_get_lan_netif(const struct netif *ingress)
{
    struct netif *lan = u560_netmgr_get_lan_netif();

    if ((lan == NULL) || (lan == ingress) || (netif_is_up(lan) == 0U) ||
        (lan->linkoutput == NULL))
    {
        g_fast_nat_stats.no_lan_netif++;
        return NULL;
    }

    return lan;
}

static int u560_fast_nat_lookup_route(struct netif *ingress,
                                      const u560_fast_nat_tuple_t *tuple,
                                      u560_fast_nat_route_t *route)
{
    u560_fast_nat_dir_t dir = u560_fast_nat_get_dir(ingress);

    memset(route, 0, sizeof(*route));
    route->dir = dir;
    route->ingress = ingress;

    if (dir == U560_FAST_NAT_DIR_INBOUND)
    {
        g_fast_nat_stats.inbound_rx++;
        route->egress = u560_fast_nat_get_lan_netif(ingress);
        if (route->egress == NULL)
        {
            return -1;
        }
        if (ipv4_nat_inbound_lookup_fast(tuple->proto,
                                         tuple->dst_ip,
                                         tuple->dst_port,
                                         tuple->src_ip,
                                         tuple->src_port,
                                         &route->entry) == 0)
        {
            g_fast_nat_stats.inbound_hit++;
            return 0;
        }
        g_fast_nat_stats.inbound_miss++;
        return -1;
    }

    if (dir == U560_FAST_NAT_DIR_OUTBOUND)
    {
        g_fast_nat_stats.outbound_rx++;
        route->egress = u560_fast_nat_get_wan_netif(ingress);
        if (route->egress == NULL)
        {
            return -1;
        }
        if (ipv4_nat_outbound_lookup_fast(route->egress,
                                          tuple->proto,
                                          tuple->src_ip,
                                          tuple->src_port,
                                          tuple->dst_ip,
                                          tuple->dst_port,
                                          &route->entry) == 0)
        {
            g_fast_nat_stats.outbound_hit++;
            return 0;
        }
        g_fast_nat_stats.outbound_miss++;
        return -1;
    }

    g_fast_nat_stats.unknown_dir++;
    return -1;
}

u560_fast_nat_result_t u560_fast_nat_classify_and_forward(uni_netbuf *netbuf,
                                                          const uint8_t *frame,
                                                          uint32_t frame_len,
                                                          struct netif *ingress)
{
    const uint8_t *ip;
    uint32_t ip_avail;
    uint16_t ip_hlen;
    uint16_t ip_len;
    u560_fast_nat_tuple_t tuple;
    u560_fast_nat_route_t route;

    g_fast_nat_stats.rx_packets++;

    if (g_fast_nat_enabled == 0U)
    {
        g_fast_nat_stats.disabled++;
        return U560_FAST_NAT_MISS;
    }
    if ((netbuf == NULL) || (frame == NULL) ||
        (frame_len < (U560_ETH_HDR_LEN + U560_IPV4_MIN_HDR_LEN)))
    {
        g_fast_nat_stats.short_frame++;
        return U560_FAST_NAT_MISS;
    }
    if (u560_load_be16(frame + 12U) != U560_ETH_TYPE_IPV4)
    {
        g_fast_nat_stats.non_ipv4++;
        return U560_FAST_NAT_MISS;
    }

    ip = frame + U560_ETH_HDR_LEN;
    ip_avail = frame_len - U560_ETH_HDR_LEN;
    if (u560_fast_nat_ipv4_header_len(ip, ip_avail, &ip_hlen) != 0)
    {
        g_fast_nat_stats.short_frame++;
        return U560_FAST_NAT_MISS;
    }

    ip_len = u560_load_be16(ip + 2U);
    if ((ip_len < ip_hlen) || (ip_len > ip_avail))
    {
        g_fast_nat_stats.short_frame++;
        return U560_FAST_NAT_MISS;
    }
    if (u560_fast_nat_is_fragmented(ip))
    {
        g_fast_nat_stats.fragmented++;
        return U560_FAST_NAT_MISS;
    }

    memset(&tuple, 0, sizeof(tuple));
    if (u560_fast_nat_parse_tuple(ip, ip_hlen, ip_len, &tuple) != 0)
    {
        g_fast_nat_stats.lookup_miss++;
        return U560_FAST_NAT_MISS;
    }
    if (u560_fast_nat_lookup_route(ingress, &tuple, &route) != 0)
    {
        g_fast_nat_stats.lookup_miss++;
        return U560_FAST_NAT_MISS;
    }

    g_fast_nat_stats.lookup_hit++;

#if (U560_FAST_NAT_FORWARD_ENABLE == 1)
    if (u560_fast_nat_forward_frame(netbuf, frame, &tuple, &route, &g_fast_nat_stats) ==
        U560_FAST_NAT_FWD_CONSUMED)
    {
        return U560_FAST_NAT_HIT;
    }

    g_fast_nat_stats.fallback++;
    return U560_FAST_NAT_MISS;
#else
    (void)netbuf;
    (void)frame;
    (void)route;
    g_fast_nat_stats.dry_run_hit++;
    return U560_FAST_NAT_MISS;
#endif
}

void u560_fast_nat_set_enabled(int enabled)
{
    g_fast_nat_enabled = (enabled != 0) ? 1U : 0U;
}

int u560_fast_nat_is_enabled(void)
{
    return (g_fast_nat_enabled != 0U) ? 1 : 0;
}

void u560_fast_nat_get_stats(u560_fast_nat_stats_snapshot *snapshot)
{
    if (snapshot == NULL)
    {
        return;
    }

    taskENTER_CRITICAL();
    *snapshot = g_fast_nat_stats;
    taskEXIT_CRITICAL();
}

void u560_fast_nat_reset_stats(void)
{
    taskENTER_CRITICAL();
    memset(&g_fast_nat_stats, 0, sizeof(g_fast_nat_stats));
    taskEXIT_CRITICAL();
}

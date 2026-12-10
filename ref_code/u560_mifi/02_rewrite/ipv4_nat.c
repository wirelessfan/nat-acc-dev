/***************************************************************************
@(#)Copyright(C)2026,BlueWave Technology Co,. LTD.
File name   : ipv4_nat.c
Description : IPv4 packet address translation.
History:
***************************************************************************/

/****************************************************************************
 * Included Files
 ****************************************************************************/
#include "nat.h"
#include "nat_firewall.h"
#include "utils.h"

#if defined(CONFIG_NET_NAT)

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

/* Getting L4 header from IPv4 header. */
#define L4_HDR(ipv4) \
  (void *)((uint8_t *)(ipv4) + (((ipv4)->vhl & IPv4_HLMASK) << 2))

#define IS_IPV4_FRAG(ipv4) \
  (((ipv4)->ipoffset[1] != 0) ? 1 : 0)

typedef struct ipv4_nat_entry_cache {

  // in_addr_t outbound_tcp_ip;
  // in_addr_t outbound_udp_ip;
  // in_addr_t outbound_icmp_ip;
  in_addr_t inbound_tcp_ip;
  in_addr_t inbound_udp_ip;
  in_addr_t inbound_icmp_ip;

} ipv4_nat_entry_cache_t;

static ipv4_nat_entry_cache_t nat_entry_cache;
static bool g_nat_iperf_test_mode;

#define L4_MAXHDRLEN TCP_HDRLEN

#define IPERF_TEST_EXT_IP_NR    (0x0302a8c0)

#define IPERF_TEST_EXT_IP_LTE   (0x0202a8c0)

#ifdef RNDIS_ENABLE
#define IPERF_TEST_PC_IP_ADDR    (0xa07a8c0)
#else
#define IPERF_TEST_PC_IP_ADDR    (0xa01a8c0)
#endif

static struct ipv4_nat_entry nat_entry_test = {
  .local_ip = 0x6401a8c0,
};

/****************************************************************************
 * Private Function Prototypes
 ****************************************************************************/

static bool
ipv4_nat_inbound_internal(struct ipv4_hdr_s *ipv4,
                          enum nat_manip_type_e manip_type);

static bool
ipv4_nat_outbound_internal(struct netif *netif,
                           struct ipv4_hdr_s *ipv4,
                           enum nat_manip_type_e manip_type);

#ifndef CONFIG_NET_NAT_HASH
struct ipv4_nat_entry nat_entries[NUM_NAT_ENTRY] =
{
    /* local_ip            external_ip      local_port    external_port    expire_time */
#ifdef RNDIS_ENABLE
        { 0xa07a8c0, 0x0201000a ,  5001,          5001,        24 * 60 * 60 },
#else
        { 0xa01a8c0, 0x0201000a ,  5001,          5001,        24 * 60 * 60 },
#endif
};
#endif
#if defined(CONFIG_NET_NAT)
extern struct netif gnetif;
#endif

/****************************************************************************
 * Inline Functions
 ****************************************************************************/
static inline struct ipv4_nat_entry *get_test_ipv4_nat_entry(uint16_t local_port)
{
  nat_entry_test.local_port = local_port;

  return &nat_entry_test;
}

void nat_set_iperf_test_mode(bool enabled)
{
  g_nat_iperf_test_mode = enabled;
}

bool nat_get_iperf_test_mode(void)
{
  return g_nat_iperf_test_mode;
}

/****************************************************************************
 * Name: ipv4_nat_l4_hdrlen
 *
 * Description:
 *   Get L4 header length
 *
 ****************************************************************************/

static inline uint8_t ipv4_nat_l4_hdrlen(uint8_t proto)
{
  switch (proto)
    {
      case IP_PROTO_TCP:
        return TCP_HDRLEN;

      case IP_PROTO_UDP:
        return UDP_HDRLEN;

      case IP_PROTO_ICMP:
        return ICMP_HDRLEN;

      default:
        printf("WARNING: Unsupported protocol %u inside ICMP\n", proto);
    }

  return 0;
}

/****************************************************************************
 * Private Functions
 ****************************************************************************/

/****************************************************************************
 * Name: ipv4_nat_ip_adjust
 *
 * Description:
 *   Adjust address and checksum for network packet.
 *
 * Input Parameters:
 *   ipv4       - Points to the IPv4 header to adjust.
 *   l4chksum   - Points to the L4 checksum to adjust, NULL for not adjust.
 *   old_ip     - The IP to be set.
 *   new_ip     - The IP to set into header.
 *   manip_type - Whether manipulate source ip or destination ip.
 *
 ****************************************************************************/

static void ipv4_nat_ip_adjust(struct ipv4_hdr_s *ipv4,
                               uint16_t *l4chksum, uint16_t *old_ip, in_addr_t new_ip,
                               enum nat_manip_type_e manip_type)
{
// #ifdef ETH_ENABLE
//     // if(NAT_MANIP_DST != manip_type || net_ipv4addr_cmp(new_ip,gnetif.ip_addr.addr))
//     if(NAT_MANIP_DST != manip_type || net_ipv4addr_cmp(new_ip, IPV4_LOCAL_ADDRESS))
// #endif  
    // {
      if (l4chksum != NULL)
      {
          chksum_adjust(l4chksum, old_ip, &new_ip, sizeof(new_ip));
      }
  
      chksum_adjust(&ipv4->ipchksum, old_ip, &new_ip, sizeof(new_ip));
    // }

  net_ipv4addr_hdrcopy(old_ip, &new_ip);
}

/****************************************************************************
 * Name: ipv4_nat_port_adjust
 *
 * Description:
 *   Adjust port and checksum for network packet.
 *
 * Input Parameters:
 *   l4chksum - Points to the L4 checksum to adjust, NULL for not adjust.
 *   old_port - The port to be set.
 *   new_port - The port to set into header.
 *
 ****************************************************************************/

static void ipv4_nat_port_adjust(uint16_t *l4chksum,
                                 uint16_t *old_port, uint16_t new_port, in_addr_t new_ip,
                                 enum nat_manip_type_e manip_type)
{
// #ifdef ETH_ENABLE
//     // if(NAT_MANIP_DST != manip_type || net_ipv4addr_cmp(new_ip,gnetif.ip_addr.addr))
//     if(NAT_MANIP_DST != manip_type || net_ipv4addr_cmp(new_ip, IPV4_LOCAL_ADDRESS))
// #endif  
//     {
      if (l4chksum != NULL)
      {
        chksum_adjust(l4chksum, old_port, &new_port, sizeof(new_port));
      }
    // }
  *old_port = new_port;
}

/****************************************************************************
 * Name: ipv4_nat_inbound_tcp
 *
 * Description:
 *   Check if a received TCP packet belongs to a NAT entry. If so, translate
 *   the external IP/Port to local IP/Port.
 *
 * Input Parameters:
 *   ipv4       - Points to the IPv4 header to translate.
 *   manip_type - Whether external IP/Port is in source or destination.
 *
 * Returned Value:
 *   True if the packet was translated.
 *
 * Assumptions:
 *   Packet is received on NAT device and is targeting at the address
 *   assigned to the device.
 *
 ****************************************************************************/

static bool
ipv4_nat_inbound_tcp(struct ipv4_hdr_s *ipv4,
                     enum nat_manip_type_e manip_type)
{
  struct tcp_hdr_s      *tcp           = L4_HDR(ipv4);
  uint16_t              *external_ip   = MANIP_IPADDR(ipv4, manip_type);
  uint16_t              *external_port = MANIP_PORT(tcp, manip_type);
  uint16_t              *peer_ip       = PEER_IPADDR(ipv4, manip_type);
  uint16_t              *peer_port     = PEER_PORT(tcp, manip_type);

  if (IS_IPV4_FRAG(ipv4))
  {
    ipv4_nat_ip_adjust(ipv4, NULL, external_ip, nat_entry_cache.inbound_tcp_ip, manip_type);

    return true;
  }

#ifndef CONFIG_NET_NAT_HASH
#if defined(DTD_TEST) && !defined(PYTHON_TEST) && !defined(TTCN_TEST)
    struct ipv4_nat_entry *entry = &nat_entries[0];
#else
    struct ipv4_nat_entry *entry = &nat_entries[1];
#endif 
#else
  struct ipv4_nat_entry *entry         =
                 ipv4_nat_inbound_entry_find(IP_PROTO_TCP,
                                             net_ip4addr_conv32(external_ip),
                                             *external_port,
                                             net_ip4addr_conv32(peer_ip),
                                             *peer_port, true);
#endif

  if (!entry)
    {
      /* No mapped NAT session — this is device-originated traffic (DNS, NTP,
       * web requests).  Let it pass through to the local stack unchanged. */
      return false;
    }

  if (tcp->flags & (TCP_FIN | TCP_RST))
    {
      entry->expire_time = TICK2SEC(nat_timer64_get()) + CONFIG_NET_NAT_TCP_FIN_EXPIRE_SEC;
    }

  nat_entry_cache.inbound_tcp_ip = entry->local_ip;

  /* Note: Field tcpchksum is not guaranteed exists in TCP header inside
   * ICMP Error MSG, but we manually guarantee that it is inside valid memory
   * address (IOB >= IP + ICMP + IP + TCP), so we can update it safely.
   */

#ifdef CONFIG_NET_NAT_HASH
    ipv4_nat_port_adjust(&tcp->tcpchksum, external_port, entry->local_port, entry->local_ip, manip_type);
#endif
    ipv4_nat_ip_adjust(ipv4, &tcp->tcpchksum, external_ip, entry->local_ip, manip_type);

  return true;
}

/****************************************************************************
 * Name: ipv4_nat_inbound_udp
 *
 * Description:
 *   Check if a received UDP packet belongs to a NAT entry. If so, translate
 *   the external IP/Port to local IP/Port.
 *
 * Input Parameters:
 *   ipv4       - Points to the IPv4 header to translate.
 *   manip_type - Whether external IP/Port is in source or destination.
 *
 * Returned Value:
 *   True if the packet was translated.
 *
 * Assumptions:
 *   Packet is received on NAT device and is targeting at the address
 *   assigned to the device.
 *
 ****************************************************************************/

static bool
ipv4_nat_inbound_udp(struct ipv4_hdr_s *ipv4,
                     enum nat_manip_type_e manip_type)
{
  struct udp_hdr_s      *udp           = L4_HDR(ipv4);
  uint16_t              *external_ip   = MANIP_IPADDR(ipv4, manip_type);
  uint16_t              *external_port = MANIP_PORT(udp, manip_type);
  uint16_t              *peer_ip       = PEER_IPADDR(ipv4, manip_type);
  uint16_t              *peer_port     = PEER_PORT(udp, manip_type);
  uint16_t              *udpchksum;

  if (IS_IPV4_FRAG(ipv4))
  {
    ipv4_nat_ip_adjust(ipv4, NULL, external_ip, nat_entry_cache.inbound_udp_ip, manip_type);
    return true;
  }

#ifndef CONFIG_NET_NAT_HASH
#if defined(DTD_TEST) && !defined(PYTHON_TEST) && !defined(TTCN_TEST)
    struct ipv4_nat_entry *entry = &nat_entries[0];
#else
    struct ipv4_nat_entry *entry = &nat_entries[1];
#endif
#else
  ipv4_nat_entry_t *entry         =
                 ipv4_nat_inbound_entry_find(IP_PROTO_UDP,
                                             net_ip4addr_conv32(external_ip),
                                             *external_port,
                                             net_ip4addr_conv32(peer_ip),
                                             *peer_port, true);
#endif

  if (!entry)
    {
      /* No mapped NAT session — this is device-originated traffic (DNS, NTP,
       * web requests).  Let it pass through to the local stack unchanged. */
      // if (!nat_get_iperf_test_mode())
      //   {
          return false;
      //   }

      entry = get_test_ipv4_nat_entry(*external_port);
    }

  nat_entry_cache.inbound_udp_ip = entry->local_ip;

  /* UDP checksum has special case 0 (no checksum) */
  udpchksum = udp->udpchksum != 0 ? &udp->udpchksum : NULL;
#ifdef CONFIG_NET_NAT_HASH
  ipv4_nat_port_adjust(udpchksum, external_port, entry->local_port, entry->local_ip, manip_type);
#endif
  ipv4_nat_ip_adjust(ipv4, udpchksum, external_ip, entry->local_ip, manip_type);

  return true;
}

/****************************************************************************
 * Name: ipv4_nat_inbound_icmp
 *
 * Description:
 *   Check if a received ICMP packet belongs to a NAT entry. If so, translate
 *   the external IP/ID to local IP/ID.
 *
 * Input Parameters:
 *   ipv4       - Points to the IPv4 header to translate.
 *   manip_type - Whether external IP is in source or destination.
 *
 * Returned Value:
 *   True if the packet was translated.
 *
 * Assumptions:
 *   Packet is received on g_dev and is targeting at the address assigned to
 *   g_dev.
 *
 ****************************************************************************/

static bool
ipv4_nat_inbound_icmp(struct ipv4_hdr_s *ipv4,
                      enum nat_manip_type_e manip_type)
{
  struct icmp_hdr_s     *icmp = L4_HDR(ipv4);
  uint16_t              *external_ip = MANIP_IPADDR(ipv4, manip_type);
  uint16_t              *peer_ip     = PEER_IPADDR(ipv4, manip_type);
  struct ipv4_nat_entry *entry;
  
  if (IS_IPV4_FRAG(ipv4))
  {
    ipv4_nat_ip_adjust(ipv4, NULL, external_ip, nat_entry_cache.inbound_icmp_ip, manip_type);
  
    return true;
  }

  switch (icmp->type)
    {
      case ICMP_ECHO:
      case ICMP_ER:
#ifndef CONFIG_NET_NAT_HASH
#if defined(DTD_TEST) && !defined(PYTHON_TEST) && !defined(TTCN_TEST)
        entry = &nat_entries[0];
#else
        entry = &nat_entries[1];
#endif
#else
        entry = ipv4_nat_inbound_entry_find(IP_PROTO_ICMP,
                                            net_ip4addr_conv32(external_ip),
                                            icmp->id,
                                            net_ip4addr_conv32(peer_ip),
                                            icmp->id, true);
#endif

    if (!entry)
      {
        /* No mapped NAT session — device-originated ICMP. Pass through. */
        return false;
      }

        nat_entry_cache.inbound_icmp_ip = entry->local_ip;

#ifdef CONFIG_NET_NAT_HASH
        ipv4_nat_port_adjust(&icmp->icmpchksum, &icmp->id, entry->local_port, entry->local_ip,manip_type);
#endif
        ipv4_nat_ip_adjust(ipv4, NULL, external_ip, entry->local_ip, manip_type);
        return true;

      case ICMP_DUR:
      case ICMP_TE:
      case ICMP_PP:
        /* ICMP Error MSG inside another ICMP Error MSG is forbidden by
         * RFC1122, Section 3.2.2, Page 38, so we only process the outermost
         * ICMP Error MSG (manip type is DST).
         */
		 return false;

        if (manip_type == NAT_MANIP_DST)
          {
            /* The payload in the ICMP packet is the origin packet we sent. */

            struct ipv4_hdr_s *inner =
                (struct ipv4_hdr_s *)(icmp + 1);
            void *inner_l4;
            uint16_t outer_l3len = (ipv4->len[0] << 8) + ipv4->len[1];
            int16_t  inner_l4len;
            int16_t  inner_l4hdrlen;
            uint16_t inner_l4hdrbak[L4_MAXHDRLEN];

            /* Make sure we have a full inner IPv4 header. */

            if (outer_l3len < (uintptr_t)(inner + 1) - (uintptr_t)ipv4)
              {
                return false;
              }

            inner_l4 = L4_HDR(inner);
            inner_l4len = (intptr_t)ipv4 + outer_l3len - (intptr_t)inner_l4;
            inner_l4hdrlen = ipv4_nat_l4_hdrlen(inner->proto);
            inner_l4hdrlen = LWIP_MIN(inner_l4len, inner_l4hdrlen);
            if (inner_l4hdrlen < 8)
              {
                /* RFC792: The original L4 data should be at least 64 bits. */

                return false;
              }

            /* Try backup origin L4 header for later checksum update. */

            // DEBUGASSERT((intptr_t)inner_l4 - (intptr_t)ipv4 + inner_l4hdrlen
            //             <= CONFIG_IOB_BUFSIZE);
            memcpy(inner_l4hdrbak, inner_l4, inner_l4hdrlen);

            /* Find entry and translate inner. */

            if (!ipv4_nat_inbound_internal(inner, NAT_MANIP_SRC))
              {
                return false;
              }

            /* Adjust outer IP */

            ipv4_nat_ip_adjust(ipv4, NULL, external_ip, net_ip4addr_conv32(inner->srcipaddr), manip_type);

            /* Recalculate ICMP checksum, we only need to re-calc data in L4
             * header, because the inner IPv4 header's checksum is updated,
             * and the overall checksum of IPv4 header will not change.
             */

            chksum_adjust(&icmp->icmpchksum, inner_l4hdrbak, inner_l4,
                          inner_l4hdrlen);

            return true;
          }
    }

  return false;
}

static int ipv4_nat_filter_ports(struct ipv4_hdr_s *ipv4,
                                 uint16_t *source_port,
                                 uint16_t *destination_port)
{
  if (IS_IPV4_FRAG(ipv4))
    {
      return 0;
    }

  if (ipv4->proto == IP_PROTO_TCP)
    {
      struct tcp_hdr_s *tcp = L4_HDR(ipv4);
      *source_port = PP_NTOHS(tcp->srcport);
      *destination_port = PP_NTOHS(tcp->destport);
      return 1;
    }

  if (ipv4->proto == IP_PROTO_UDP)
    {
      struct udp_hdr_s *udp = L4_HDR(ipv4);
      *source_port = PP_NTOHS(udp->srcport);
      *destination_port = PP_NTOHS(udp->destport);
      return 1;
    }

  return 0;
}

static int ipv4_nat_inbound_filter_allowed(struct ipv4_hdr_s *ipv4)
{
  ipv4_nat_entry_t *entry;
  uint32_t source_ip;
  uint32_t destination_ip;
  uint16_t source_port;
  uint16_t destination_port;
  uint16_t local_port;

  if (!nat_firewall_filter_enabled())
    {
      return 1;
    }

  if (!ipv4_nat_filter_ports(ipv4, &source_port, &destination_port))
    {
      return 1;
    }

  source_ip = net_ip4addr_conv32(ipv4->srcipaddr);
  destination_ip = net_ip4addr_conv32(ipv4->destipaddr);
  entry = ipv4_nat_inbound_entry_find(ipv4->proto, destination_ip,
                                      PP_HTONS(destination_port),
                                      source_ip, PP_HTONS(source_port), false);
  if (entry != NULL)
    {
      if (!entry->is_static)
        {
          return 1;
        }

      destination_ip = entry->local_ip;
      destination_port = PP_NTOHS(entry->local_port);
    }
  else if (nat_firewall_inbound_resolve(ipv4->proto, destination_port,
                                        &destination_ip, &local_port))
    {
      destination_port = local_port;
    }
  else
    {
      return 1;
    }

  return nat_firewall_packet_allowed(NAT_FIREWALL_DIR_INBOUND,
                                     ipv4->proto, source_ip, source_port,
                                     destination_ip, destination_port);
}

/****************************************************************************
 * Name: ipv4_nat_outbound_tcp
 *
 * Description:
 *   Check if we want to perform NAT with this outbound TCP packet before
 *   sending it. If so, translate the local IP/Port to external IP/Port.
 *
 * Input Parameters:
 *   dev        - The device to sent the packet (to get external IP).
 *   ipv4       - Points to the IPv4 header to translate.
 *   manip_type - Whether local IP/Port is in source or destination.
 *
 * Returned Value:
 *   True if the packet was translated.
 *
 * Assumptions:
 *   Packet will be sent on NAT device.
 *
 ****************************************************************************/

static bool
ipv4_nat_outbound_tcp(struct netif *netif,
                      struct ipv4_hdr_s *ipv4,
                      enum nat_manip_type_e manip_type)
{
  struct tcp_hdr_s      *tcp        = L4_HDR(ipv4);
  uint16_t              *local_ip   = MANIP_IPADDR(ipv4, manip_type);
  uint16_t              *local_port = MANIP_PORT(tcp, manip_type);
  uint16_t              *peer_ip    = PEER_IPADDR(ipv4, manip_type);
  uint16_t              *peer_port  = PEER_PORT(tcp, manip_type);
  struct ipv4_nat_entry *entry;

  if (IS_IPV4_FRAG(ipv4))
  {
    ipv4_nat_ip_adjust(ipv4, NULL, local_ip, IPV4_NETIF_IP_ADDR(netif), manip_type);
    
    return true;
  }

  /* Only create entry when it's the outermost packet (manip type is SRC). */

#ifndef CONFIG_NET_NAT_HASH
#if defined(DTD_TEST) && !defined(PYTHON_TEST) && !defined(TTCN_TEST)
    entry = &nat_entries[0];
#else
    entry = &nat_entries[1];
#endif
#else
  entry = ipv4_nat_outbound_entry_find(netif, IP_PROTO_TCP,
              net_ip4addr_conv32(local_ip), *local_port,
              net_ip4addr_conv32(peer_ip), *peer_port,
              manip_type == NAT_MANIP_SRC);
#endif

  // if(manip_type == NAT_MANIP_TEST)
  // {
  //   struct ipv4_nat_entry *entry = &nat_entries[2];
  //   ipv4_nat_ip_adjust(ipv4, &tcp->tcpchksum, local_ip, entry->external_ip, NAT_MANIP_SRC);
  //   return entry;
  // }

  if (!entry)
    {
      return false;
    }

  if (tcp->flags & (TCP_FIN | TCP_RST))
    {
      entry->expire_time = TICK2SEC(nat_timer64_get()) + CONFIG_NET_NAT_TCP_FIN_EXPIRE_SEC;
    }

  /* Note: Field tcpchksum is not guaranteed exists in TCP header inside
   * ICMP Error MSG, but we manually guarantee that it is inside valid memory
   * address (IOB >= IP + ICMP + IP + TCP), so we can update it safely.
   */
#ifdef CONFIG_NET_NAT_HASH
  ipv4_nat_port_adjust(&tcp->tcpchksum, local_port, entry->external_port, entry->external_ip, manip_type);
#endif
  ipv4_nat_ip_adjust(ipv4, &tcp->tcpchksum, local_ip, entry->external_ip, manip_type);

  return true;
}

/****************************************************************************
 * Name: ipv4_nat_outbound_udp
 *
 * Description:
 *   Check if we want to perform NAT with this outbound UDP packet before
 *   sending it. If so, translate the local IP/Port to external IP/Port.
 *
 * Input Parameters:
 *   dev        - The device to sent the packet (to get external IP).
 *   ipv4       - Points to the IPv4 header to translate.
 *   manip_type - Whether local IP/Port is in source or destination.
 *
 * Returned Value:
 *   True if the packet was translated.
 *
 * Assumptions:
 *   Packet will be sent on NAT device.
 *
 ****************************************************************************/

static bool
ipv4_nat_outbound_udp(struct netif *netif,
                      struct ipv4_hdr_s *ipv4,
                      enum nat_manip_type_e manip_type)
{
  struct udp_hdr_s      *udp        = L4_HDR(ipv4);
  uint16_t              *local_ip   = MANIP_IPADDR(ipv4, manip_type);
  uint16_t              *local_port = MANIP_PORT(udp, manip_type);
  uint16_t              *peer_ip    = PEER_IPADDR(ipv4, manip_type);
  uint16_t              *peer_port  = PEER_PORT(udp, manip_type);
  uint16_t              *udpchksum;
  struct ipv4_nat_entry *entry;

  if (IS_IPV4_FRAG(ipv4))
  {
    ipv4_nat_ip_adjust(ipv4, NULL, local_ip, IPV4_NETIF_IP_ADDR(netif), manip_type);

    return true;
  }

  /* Only create entry when it's the outermost packet (manip type is SRC). */

#ifndef CONFIG_NET_NAT_HASH
#if defined(DTD_TEST) && !defined(PYTHON_TEST) && !defined(TTCN_TEST)
    entry = &nat_entries[0];
#else
    entry = &nat_entries[1];
#endif
#else
  entry = ipv4_nat_outbound_entry_find(netif, IP_PROTO_UDP,
              net_ip4addr_conv32(local_ip), *local_port,
              net_ip4addr_conv32(peer_ip), *peer_port,
              manip_type == NAT_MANIP_SRC);
#endif
  if (!entry)
  {
    return false;
  }

  /* UDP checksum has special case 0 (no checksum) */
  udpchksum = udp->udpchksum != 0 ? &udp->udpchksum : NULL;
#ifdef CONFIG_NET_NAT_HASH
  ipv4_nat_port_adjust(udpchksum, local_port, entry->external_port, entry->external_ip, manip_type);
#endif
  ipv4_nat_ip_adjust(ipv4, udpchksum, local_ip, entry->external_ip, manip_type);

  return true;
}

/****************************************************************************
 * Name: ipv4_nat_outbound_icmp
 *
 * Description:
 *   Check if we want to perform NAT with this outbound ICMP packet before
 *   sending it. If so, translate the local IP/ID to external IP/ID.
 *
 * Input Parameters:
 *   dev        - The device to sent the packet (to get external IP).
 *   ipv4       - Points to the IPv4 header to translate.
 *   manip_type - Whether local IP is in source or destination.
 *
 * Returned Value:
 *   True if the packet was translated.
 *
 * Assumptions:
 *   Packet will be sent on NAT device.
 *
 ****************************************************************************/

static bool
ipv4_nat_outbound_icmp(struct netif *netif,
                       struct ipv4_hdr_s *ipv4,
                       enum nat_manip_type_e manip_type)
{
  struct icmp_hdr_s     *icmp     = L4_HDR(ipv4);
  uint16_t              *local_ip = MANIP_IPADDR(ipv4, manip_type);
  uint16_t              *peer_ip  = PEER_IPADDR(ipv4, manip_type);
  struct ipv4_nat_entry *entry;
  
  if (IS_IPV4_FRAG(ipv4))
  {
    ipv4_nat_ip_adjust(ipv4, NULL, local_ip, IPV4_NETIF_IP_ADDR(netif), manip_type);
    return true;
  }

  switch (icmp->type)
    {
      case ICMP_ECHO:
      case ICMP_ER:

        /* Note: Only create new entry when it's the outermost packet (that
         * is, manip type is SRC).
         */
#ifndef CONFIG_NET_NAT_HASH
#if defined(DTD_TEST) && !defined(PYTHON_TEST) && !defined(TTCN_TEST)
          entry = &nat_entries[0];
#else
          entry = &nat_entries[1];
#endif
#else
  entry = ipv4_nat_outbound_entry_find(netif, IP_PROTO_ICMP,
                    net_ip4addr_conv32(local_ip), icmp->id,
                    net_ip4addr_conv32(peer_ip), icmp->id,
                    manip_type == NAT_MANIP_SRC);
#endif
        if (!entry)
          {
            return false;
          }

#ifdef CONFIG_NET_NAT_HASH
        ipv4_nat_port_adjust(&icmp->icmpchksum, &icmp->id, entry->external_port, entry->external_ip, manip_type);
#endif
        ipv4_nat_ip_adjust(ipv4, NULL, local_ip, entry->external_ip, manip_type);
        return true;

      case ICMP_DUR:
      case ICMP_TE:
      case ICMP_PP:
        /* ICMP Error MSG inside another ICMP Error MSG is forbidden by
         * RFC1122, Section 3.2.2, Page 38, so we only process the outermost
         * ICMP Error MSG (manip type is SRC).
         */
          return false;

        if (manip_type == NAT_MANIP_SRC)
          {
            /* The payload in the ICMP packet is the origin packet we got. */

            struct ipv4_hdr_s *inner =
                (struct ipv4_hdr_s *)(icmp + 1);
            void *inner_l4;
            uint16_t outer_l3len = (ipv4->len[0] << 8) + ipv4->len[1];
            int16_t  inner_l4len;
            int16_t  inner_l4hdrlen;
            uint16_t inner_l4hdrbak[L4_MAXHDRLEN];

            /* Make sure we have a full inner IPv4 header. */

            if (outer_l3len < (uintptr_t)(inner + 1) - (uintptr_t)ipv4)
              {
                return false;
              }

            inner_l4 = L4_HDR(inner);
            inner_l4len = (intptr_t)ipv4 + outer_l3len - (intptr_t)inner_l4;
            inner_l4hdrlen = ipv4_nat_l4_hdrlen(inner->proto);
            inner_l4hdrlen = LWIP_MIN(inner_l4len, inner_l4hdrlen);
            if (inner_l4hdrlen < 8)
              {
                /* RFC792: The original L4 data should be at least 64 bits. */

                return false;
              }

            /* Try backup origin L4 header for later checksum update. */

            // DEBUGASSERT((intptr_t)inner_l4 - (intptr_t)ipv4 + inner_l4hdrlen
            //             <= CONFIG_IOB_BUFSIZE);
            memcpy(inner_l4hdrbak, inner_l4, inner_l4hdrlen);

            /* Find entry and translate inner. */

            if (!ipv4_nat_outbound_internal(netif, inner, NAT_MANIP_DST))
              {
                return false;
              }

            /* Adjust outer IP */

            ipv4_nat_ip_adjust(ipv4, NULL, local_ip, net_ip4addr_conv32(inner->destipaddr), manip_type);

            /* Recalculate ICMP checksum, we only need to re-calc data in L4
             * header, because the inner IPv4 header's checksum is updated,
             * and the overall checksum of IPv4 header will not change.
             */

            chksum_adjust(&icmp->icmpchksum, inner_l4hdrbak, inner_l4,
                          inner_l4hdrlen);

            return true;
          }
    }

  return false;
}

/****************************************************************************
 * Name: ipv4_nat_inbound_internal
 *
 * Description:
 *   Check if a received packet belongs to a NAT entry. If so, translate
 *   the external IP/Port to local IP/Port.
 *
 * Input Parameters:
 *   ipv4       - Points to the IPv4 header to translate.
 *   manip_type - Whether external IP/Port is in source or destination.
 *
 * Returned Value:
 *   True if the packet was translated.
 *
 * Assumptions:
 *   Packet is received on NAT device and is targeting at the address
 *   assigned to the device.
 *
 ****************************************************************************/

static bool
ipv4_nat_inbound_internal(struct ipv4_hdr_s *ipv4,
                          enum nat_manip_type_e manip_type)
{
  switch (ipv4->proto)
    {
      case IP_PROTO_TCP:
        return ipv4_nat_inbound_tcp(ipv4, manip_type);

      case IP_PROTO_UDP:
        return ipv4_nat_inbound_udp(ipv4, manip_type);

      case IP_PROTO_ICMP:
        return ipv4_nat_inbound_icmp(ipv4, manip_type);
    }

  return false;
}

/****************************************************************************
 * Name: ipv4_nat_outbound_internal
 *
 * Description:
 *   Check if we want to perform NAT with this outbound packet before
 *   sending it. If so, translate the local IP/Port to external IP/Port.
 *
 * Input Parameters:
 *   dev        - The device to sent the packet (to get external IP).
 *   ipv4       - Points to the IPv4 header to translate.
 *   manip_type - Whether local IP/Port is in source or destination.
 *
 * Returned Value:
 *   True if the packet was translated.
 *
 * Assumptions:
 *   Packet will be sent on NAT device.
 *
 ****************************************************************************/

static bool
ipv4_nat_outbound_internal(struct netif *netif,
                           struct ipv4_hdr_s *ipv4,
                           enum nat_manip_type_e manip_type)
{
  switch (ipv4->proto)
    {
      case IP_PROTO_TCP:
        return ipv4_nat_outbound_tcp(netif, ipv4, manip_type);

      case IP_PROTO_UDP:
        return ipv4_nat_outbound_udp(netif, ipv4, manip_type);

      case IP_PROTO_ICMP:
        return ipv4_nat_outbound_icmp(netif, ipv4, manip_type);
    }

  return false;
}

/****************************************************************************
 * Name: ipv4_nat_inbound
 *
 * Description:
 *   Check if a received packet belongs to a NAT entry. If so, translate it.
 *
 * Input Parameters:
 *   dev   - The device on which the packet is received.
 *   ipv4  - Points to the IPv4 header with dev->d_buf.
 *
 ****************************************************************************/

int ipv4_nat_inbound(struct netif *netif,
                     struct ipv4_hdr_s *ipv4,
                     enum   nat_manip_type_e manip_type)
{
  /* We only process packets from NAT device and targeting at the address
   * assigned to the device.
   */
    if (net_ipv4addr_hdrcmp(ipv4->destipaddr, IPV4_NETIF_IP_ADDR(netif)))
    {
        if (!ipv4_nat_inbound_filter_allowed(ipv4))
        {
          return ERR_ABRT;
        }

        if (ipv4_nat_inbound_internal(ipv4, manip_type))
        {
          /* Inbound without entry is ERR_OK (e.g. towards NuttX itself), skip. */

          return 0;
        }
		
    }

  return 1;
}

/****************************************************************************
 * Name: ipv4_nat_outbound
 *
 * Description:
 *   Check if we want to perform NAT with this outbound packet before sending
 *   it. If so, translate it.
 *
 * Input Parameters:
 *   dev   - The device on which the packet will be sent.
 *   ipv4  - Points to the IPv4 header to be filled into dev->d_buf later.
 *   manip_type - Whether local IP/Port is in source or destination.
 *
 * Returned Value:
 *   Zero is returned if NAT is successfully applied, or is not enabled for
 *   this packet;
 *   A negated errno value is returned if error occured.
 *
 ****************************************************************************/

int ipv4_nat_outbound(struct netif *netif,
                      struct ipv4_hdr_s *ipv4,
                      enum nat_manip_type_e manip_type)
{
  /* We only process packets targeting at NAT device but not targeting at the
   * address assigned to the device.
   */

  // if (netif_has_nat(netif)
      // && !net_ipv4addr_hdrcmp(ipv4->srcipaddr, netif->ip_addr.addr) 
      // && !net_ipv4addr_hdrcmp(ipv4->destipaddr, netif->ip_addr.addr)
      // )
    {
      uint32_t source_ip;
      uint32_t destination_ip;
      uint16_t source_port;
      uint16_t destination_port;

      if (ipv4_nat_filter_ports(ipv4, &source_port, &destination_port))
        {
          source_ip = net_ip4addr_conv32(ipv4->srcipaddr);
          destination_ip = net_ip4addr_conv32(ipv4->destipaddr);
          if (!nat_firewall_packet_allowed(
                NAT_FIREWALL_DIR_OUTBOUND, ipv4->proto,
                source_ip, source_port, destination_ip, destination_port))
            {
              return ERR_ABRT;
            }
        }

      /* TODO: Skip broadcast? */
      bool translated = ipv4_nat_outbound_internal(netif, ipv4, manip_type);
      if (manip_type == NAT_MANIP_SRC && !translated)
        {
          /* Outbound entry creation failed, should have entry. */

          return -ENOMEM;
        }
    }

  return ERR_OK;
}

#endif /* CONFIG_NET_NAT */

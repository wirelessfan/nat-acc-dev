/***************************************************************************
@(#)Copyright(C)2026,BlueWave Technology Co,. LTD.
File name   : ipv6_nat.c
Description : IPv6 packet address translation.
History:
***************************************************************************/

/****************************************************************************
 * Included Files
 ****************************************************************************/
#include "nat.h"
#include "utils.h"

typedef unsigned char   UCHAR;
extern UCHAR MmCtrlCom_IsTestSim();
#if LWIP_IPV6
#if defined(CONFIG_NET_NAT)
/****************************************************************************
 * Private Function Prototypes
 ****************************************************************************/
static net_ipv6addr_t iperf_test_addr =
{
  0x00FD, 0x0030, 
  0x0000, 0x0200, 
  0xC124, 0x45C5, 
  0x3964, 0x3DBD, 
};

net_ipv6addr_t iperf_pc_ip_test_addr =
{
  0x00FD, 0x0030, 
  0x0000, 0x0200, 
  0xC124, 0x45C5, 
  0x3964, 0x3DBD, 
};

static bool
ipv6_nat_inbound_internal(struct ipv6_hdr_s *ipv6,
                          enum nat_manip_type_e manip_type);

static bool
ipv6_nat_outbound_internal(struct netif *netif,
                           struct ipv6_hdr_s *ipv6,
                           enum nat_manip_type_e manip_type);

const net_ipv6addr_t g_ipv6_unspecaddr =  /* An address of all zeroes */
{
  0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000
};

#ifndef CONFIG_NET_NAT_HASH
struct ipv6_nat_entry ip6_nat_entries[NUM_NAT_ENTRY] =
{
  {
    {0x00FD, 0x0030, 0x0000, 0x0200, 0xC124, 0x45C5, 0x3964, 0x3DBD}, // local_ip
    {0x00FD, 0x0030, 0x0000, 0x0200, 0xC124, 0x45C5, 0x3964, 0x3DBD}, // external_ip
    5001,                                                             // local_port
    5001,                                                             // external_port
    24 * 60 * 60                                                      // expire_time
  },
};
#endif

#if defined(CONFIG_NET_NAT)
extern struct netif gnetif;
#endif

/****************************************************************************
 * Public Functions
 ****************************************************************************/

/****************************************************************************
 * Name: ipv6_exthdr
 *
 * Description:
 *   Check whether it is an IPv6 extension header.
 *
 * Input Parameters:
 *   The next header value extracted from an IPv6 frame.
 *
 * Returned Value:
 *   Return true if the next header value is an IPv6 extension header.
 *
 ****************************************************************************/
bool ipv6_exthdr(uint8_t nxthdr)
{
  switch (nxthdr)
    {
      case IP6_NEXTH_HOPBYHOP:    /* Hop-by-Hop Options Header */
      case IP6_NEXTH_ENCAPS:       /* Encapsulated IPv6 Header */
      case IP6_NEXTH_ROUTING:     /* Routing Header */
      case IP6_NEXTH_FRAGMENT:    /* Fragment Header */
      case IP6_NEXTH_RRSVP_EH:       /* Resource ReSerVation Protocol */
      case IP6_NEXTH_ENCAPSEC_EH:    /* Encapsulating Security Payload */
      case IP6_NEXTH_AUTH_EH:        /* Authentication Header */
      case IP6_NEXTH_DESTOPTS:     /* Destination Options Header */
      case IP6_NEXTH_MOBILITY_EH:    /* Mobility */
      case IP6_NEXTH_HOSTID_EH:      /* Host Identity Protocol */
      case IP6_NEXTH_SHIM6_EH:       /* Shim6 Protocol */
        return true;

      case IP6_NEXTH_NONE:       /* No next header */
      default:
        return false;
    }
}

typedef struct ipv6_nat_entry_cache {

  // in_addr_t outbound_tcp_ip;
  // in_addr_t outbound_udp_ip;
  // in_addr_t outbound_icmp_ip;
  net_ipv6addr_t inbound_tcp_ip;
  net_ipv6addr_t inbound_udp_ip;
  net_ipv6addr_t inbound_icmp_ip;

} ipv6_nat_entry_cache_t;

static ipv6_nat_entry_cache_t ipv6_nat_entry_cache;


#define IS_IPV6_EXTHDR_NOT_FIRST_FRAG(ipv6) \
  (((ipv6)->ipoffset != IP6_FIRST_FRAGMENT) ? 1 : 0)


/****************************************************************************
 * Name: net_ipv6_payload
 *
 * Description:
 *   Given a pointer to the IPv6 header, this function will return a pointer
 *   to the beginning of the L4 payload.
 *
 * Input Parameters:
 *   ipv6  - A pointer to the IPv6 header.
 *   proto - The location to return the protocol number in the IPv6 header.
 *
 * Returned Value:
 *   A pointer to the beginning of the payload.
 *
 ****************************************************************************/

void *net_ipv6_payload(struct ipv6_hdr_s *ipv6, uint8_t *proto)
{
  struct ipv6_extension_s *exthdr;
  uint8_t *payload = (uint8_t *)ipv6 + IP6_HLEN;
  uint8_t nxthdr = ipv6->proto;
  uint16_t extlen;

  while (ipv6_exthdr(nxthdr))
    {
      exthdr = (struct ipv6_extension_s *)payload;    
      /* Just skip over the extension header */
      if(IP6_NEXTH_FRAGMENT==nxthdr)
      {
        extlen = IP6_NEXTH_FRAGMENT_HLEN;
      }
      else
      {
        extlen = EXTHDR_LEN(exthdr->len);
      }
      payload += extlen;
      nxthdr   = exthdr->nxthdr;
    }

  *proto = nxthdr;
  return payload;
}

/****************************************************************************
 * Private Functions
 ****************************************************************************/

/****************************************************************************
 * Name: ipv6_nat_ip_adjust
 *
 * Description:
 *   Adjust address and checksum for network packet.
 *
 * Input Parameters:
 *   l4chksum   - Points to the L4 checksum to adjust, NULL for not adjust.
 *   old_ip     - The IP to be set.
 *   new_ip     - The IP to set into header.
 *
 ****************************************************************************/

static void ipv6_nat_ip_adjust(uint16_t *l4chksum,
                               uint16_t *old_ip, net_ipv6addr_t new_ip,
                               enum nat_manip_type_e manip_type)
{
  /* TODO: Maybe we can accelerate the checksum adjustment by pre-calculate a
   * difference of checksum, and apply it to each packet, instead of calling
   * chksum_adjust each time.
   */
#ifdef ETH_ENABLE
    /** eth upload and  lwip APP need checksum adjust */
    if(NAT_MANIP_DST != manip_type )
#endif
    {
      if (l4chksum != NULL)
      {
        chksum_adjust(l4chksum, old_ip, new_ip, sizeof(net_ipv6addr_t));
      }
    }
  net_ipv6addr_hdrcopy(old_ip, new_ip);
}


/****************************************************************************
 * Name: ipv6_nat_port_adjust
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

static void ipv6_nat_port_adjust(uint16_t *l4chksum,
                                 uint16_t *old_port, uint16_t new_port,
                                 net_ipv6addr_t new_ip,
                                 enum nat_manip_type_e manip_type)
{
#ifdef ETH_ENABLE
    /** eth upload and  lwip APP need checksum adjust */
    if(NAT_MANIP_DST != manip_type )
#endif
    {
    if (l4chksum != NULL)
      {
        chksum_adjust(l4chksum, old_port, &new_port, sizeof(new_port));
      }
    }
  *old_port = new_port;
}

bool ipv6_nat_inbound_for_frag(struct ipv6_hdr_s *ipv6,
                                            uint16_t *external_ip,
                                            net_ipv6addr_t new_ip,
                                            enum nat_manip_type_e manip_type)
{
  struct ipv6_extension_fragment_s *exthdr;
  
  if(ipv6->proto == IP6_NEXTH_FRAGMENT)
  {  
    exthdr = (struct ipv6_extension_fragment_s *)((uint8_t *)ipv6 + IP6_HLEN);   
    if (IS_IPV6_EXTHDR_NOT_FIRST_FRAG(exthdr))
    {
        ipv6_nat_ip_adjust(NULL, external_ip, new_ip, manip_type);
        return true;
    }
  }
  return false;
}

/****************************************************************************
 * Name: ipv6_nat_inbound_tcp
 *
 * Description:
 *   Check if a received TCP packet belongs to a NAT entry. If so, translate
 *   the external IP/Port to local IP/Port.
 *
 * Input Parameters:
 *   ipv6       - Points to the IPv6 header to translate.
 *   tcp        - Points to the TCP header to translate.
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
ipv6_nat_inbound_tcp(struct ipv6_hdr_s *ipv6, struct tcp_hdr_s *tcp,
                     enum nat_manip_type_e manip_type)
{
  uint16_t         *external_ip   = MANIP_IPADDR(ipv6, manip_type);
  uint16_t         *external_port = MANIP_PORT(tcp, manip_type);
  // uint16_t         *peer_ip       = PEER_IPADDR(ipv6, manip_type);
  // uint16_t         *peer_port     = PEER_PORT(tcp, manip_type);
  
  if ( true == ipv6_nat_inbound_for_frag(ipv6,external_ip,ipv6_nat_entry_cache.inbound_tcp_ip,manip_type) )
  {
      return true;
  }

#ifndef CONFIG_NET_NAT_HASH
  ipv6_nat_entry_t *entry = &ip6_nat_entries[0];
#else
  ipv6_nat_entry_t *entry         =
                 ipv6_nat_inbound_entry_find(IP_PROTO_TCP,
                                             external_ip, *external_port,
                                             0, 0, true);
#endif
#ifdef CONFIG_NET_NAT_HASH
  if (!entry)
    {
      /** 仪表测试环境，未经过上行，直接UDP下行到PC的某个端口，这里假设仪表分配的IP地址固定 */
      //if(net_ipv6addr_cmp(external_ip, iperf_test_addr))
      //{
        entry = ipv6_nat_entry_create(IP_PROTO_TCP, iperf_test_addr, *external_port, iperf_pc_ip_test_addr, *external_port, 0, 0);
        if(NULL==entry)
        {
            return false;
        }
    }
#else
  if(MmCtrlCom_IsTestSim())
  {
      memcpy(entry->local_ip, iperf_pc_ip_test_addr, 16);
  }
#endif

  if (tcp->flags & (TCP_FIN | TCP_RST))
    {
      entry->expire_time = TICK2SEC(nat_timer64_get()) + CONFIG_NET_NAT_TCP_FIN_EXPIRE_SEC;
    }

  /* Note: Field tcpchksum is not guaranteed exists in TCP header inside
   * ICMPv6 Error MSG, but we manually guarantee that it is inside valid
   * address (IOB >= IP + ICMPv6 + IP + TCP), so we can update it safely.
   */
  net_ipv6addr_copy(&(ipv6_nat_entry_cache.inbound_tcp_ip), entry->local_ip);
#ifdef CONFIG_NET_NAT_HASH
  ipv6_nat_port_adjust(&tcp->tcpchksum, external_port, entry->local_port, entry->local_ip, manip_type);
#endif
  ipv6_nat_ip_adjust(&tcp->tcpchksum, external_ip, entry->local_ip, manip_type);

  return true;
}

/****************************************************************************
 * Name: ipv6_nat_inbound_udp
 *
 * Description:
 *   Check if a received UDP packet belongs to a NAT entry. If so, translate
 *   the external IP/Port to local IP/Port.
 *
 * Input Parameters:
 *   ipv6       - Points to the IPv6 header to translate.
 *   udp        - Points to the UDP header to translate.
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
ipv6_nat_inbound_udp(struct ipv6_hdr_s *ipv6, struct udp_hdr_s *udp,
                     enum nat_manip_type_e manip_type)
{
  uint16_t         *external_ip   = MANIP_IPADDR(ipv6, manip_type);
  uint16_t         *external_port = MANIP_PORT(udp, manip_type);
  // uint16_t         *peer_ip       = PEER_IPADDR(ipv6, manip_type);
  // uint16_t         *peer_port     = PEER_PORT(udp, manip_type);
  uint16_t         *udpchksum;
  
  if ( true==ipv6_nat_inbound_for_frag(ipv6,external_ip,ipv6_nat_entry_cache.inbound_udp_ip,manip_type) )
  {
      return true;
  }
 
#ifndef CONFIG_NET_NAT_HASH
  ipv6_nat_entry_t *entry = &ip6_nat_entries[0];
#else
  ipv6_nat_entry_t *entry         =
                 ipv6_nat_inbound_entry_find(IP_PROTO_UDP,
                                             external_ip, *external_port,
                                             0, 0, true);
#endif
#ifdef CONFIG_NET_NAT_HASH
  if (!entry)
    {
      /** 仪表测试环境，未经过上行，直接UDP下行到PC的某个端口，这里假设仪表分配的IP地址固定 */
      //if(net_ipv6addr_cmp(external_ip, iperf_test_addr))
      //{
        entry = ipv6_nat_entry_create(IP_PROTO_UDP, iperf_test_addr, *external_port, iperf_pc_ip_test_addr, *external_port, 0, 0);
        if(NULL==entry)
        {
            return false;
        }
    }
#else
  if(MmCtrlCom_IsTestSim())
  {
      memcpy(entry->local_ip, iperf_pc_ip_test_addr, 16);
  }
#endif

  net_ipv6addr_copy(&(ipv6_nat_entry_cache.inbound_udp_ip), entry->local_ip);
  /* UDP checksum has special case 0 (no checksum) */

  udpchksum = udp->udpchksum != 0 ? &udp->udpchksum : NULL;
#ifdef CONFIG_NET_NAT_HASH
  ipv6_nat_port_adjust(udpchksum, external_port, entry->local_port, entry->local_ip, manip_type);
#endif
  ipv6_nat_ip_adjust(udpchksum, external_ip, entry->local_ip, manip_type);

  return true;
}

/****************************************************************************
 * Name: ipv6_nat_inbound_icmpv6
 *
 * Description:
 *   Check if a received ICMPv6 packet belongs to a NAT entry. If so,
 *   translate the external IP/ID to local IP/ID.
 *
 * Input Parameters:
 *   ipv6       - Points to the IPv6 header to translate.
 *   icmpv6     - Points to the ICMPv6 header to translate.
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
ipv6_nat_inbound_icmpv6(struct ipv6_hdr_s *ipv6,
                        struct icmpv6_hdr_s *icmpv6,
                        enum nat_manip_type_e manip_type)
{
  uint16_t         *external_ip = MANIP_IPADDR(ipv6, manip_type);
  // uint16_t         *peer_ip     = PEER_IPADDR(ipv6, manip_type);
  ipv6_nat_entry_t *entry;
  
  if ( true==ipv6_nat_inbound_for_frag(ipv6,external_ip,ipv6_nat_entry_cache.inbound_icmp_ip,manip_type) )
  {
      return true;
  }

  switch (icmpv6->type)
    {
      case ICMP6_TYPE_EREQ:
      case ICMP6_TYPE_EREP:
#ifndef CONFIG_NET_NAT_HASH
        entry = &ip6_nat_entries[0];
#else
        entry = ipv6_nat_inbound_entry_find(IP6_NEXTH_ICMP6,
                                            external_ip, icmpv6->data[0],
                                            0, 0, true);
#endif
#ifdef CONFIG_NET_NAT_HASH
        if (!entry)
          {
              /** 仪表测试环境，未经过上行，直接UDP下行到PC的某个端口，这里假设仪表分配的IP地址固定 */
              //if(net_ipv6addr_cmp(external_ip, iperf_test_addr))
              //{
                entry = ipv6_nat_entry_create(IP6_NEXTH_ICMP6, iperf_test_addr, icmpv6->data[0], iperf_pc_ip_test_addr, icmpv6->data[0], 0, 0);
                if(NULL==entry)
                {
                    return false;
                }
          }
#else
          if(MmCtrlCom_IsTestSim())
          {
              memcpy(entry->local_ip, iperf_pc_ip_test_addr, 16);
          }
#endif
        
        net_ipv6addr_copy(&(ipv6_nat_entry_cache.inbound_icmp_ip), entry->local_ip);
#ifdef CONFIG_NET_NAT_HASH
        ipv6_nat_port_adjust(&icmpv6->chksum, &icmpv6->data[0], entry->local_port, entry->local_ip, manip_type);
#endif
        ipv6_nat_ip_adjust(&icmpv6->chksum, external_ip, entry->local_ip, manip_type);
        return true;

      case ICMP6_TYPE_DUR:
      case ICMP6_TYPE_PTB:
      case ICMP6_TYPE_TE:
      case ICMP6_TYPE_PP:
        /* ICMPv6 Error MSG inside another ICMPv6 Error MSG is forbidden by
         * RFC4443, Section 2.4, Page 6, so we only process the outermost
         * ICMPv6 Error MSG (manip type is DST).
         */
          return false;

        if (manip_type == NAT_MANIP_DST)
          {
            /* The payload in the ICMPv6 packet is the origin packet we sent.
             * We don't need to check or backup any inner L4 data, because
             * every ICMPv6 error message (type < 128) MUST include as much
             * of the IPv6 offending (invoking) packet as possible. And the
             * inner packet will be translated by the inbound process
             * without needed to modify any outer packet checksum.
             */

            struct ipv6_hdr_s *inner =
                (struct ipv6_hdr_s *)(icmpv6 + 1);

            /* Find entry and translate inner. */

            if (!ipv6_nat_inbound_internal(inner, NAT_MANIP_SRC))
              {
                return false;
              }

            /* Adjust outer IP */

            ipv6_nat_ip_adjust(&icmpv6->chksum, external_ip,
                               inner->srcipaddr, manip_type);

            return true;
          }
    }

  return false;
}


bool ipv6_nat_outbound_for_frag(struct netif *netif,
                                              struct ipv6_hdr_s *ipv6,
                                              uint16_t *local_ip,
                                     enum nat_manip_type_e manip_type)
{
  struct ipv6_extension_fragment_s *exthdr;
  net_ipv6addr_t external_ip;   /* External IP address. */ 
  
  if(ipv6->proto == IP6_NEXTH_FRAGMENT)
  {
    exthdr = (struct ipv6_extension_fragment_s *)((uint8_t *)ipv6 + IP6_HLEN); 
    if (IS_IPV6_EXTHDR_NOT_FIRST_FRAG(exthdr))
    {
        net_ipv6addr_copy(external_ip, IPV6_NETIF_IP_ADDR(netif));
        ipv6_nat_ip_adjust(NULL, local_ip, external_ip, manip_type);   
        return true;
    }
  }
  return false;
}

/****************************************************************************
 * Name: ipv6_nat_outbound_tcp
 *
 * Description:
 *   Check if we want to perform NAT with this outbound TCP packet before
 *   sending it. If so, translate the local IP/Port to external IP/Port.
 *
 * Input Parameters:
 *   netif      - The device to sent the packet (to get external IP).
 *   ipv6       - Points to the IPv6 header to translate.
 *   tcp        - Points to the TCP header to translate.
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
ipv6_nat_outbound_tcp(struct netif *netif,
                      struct ipv6_hdr_s *ipv6, struct tcp_hdr_s *tcp,
                      enum nat_manip_type_e manip_type)
{
  uint16_t         *local_ip   = MANIP_IPADDR(ipv6, manip_type);
  uint16_t         *local_port = MANIP_PORT(tcp, manip_type);
  // uint16_t         *peer_ip    = PEER_IPADDR(ipv6, manip_type);
  // uint16_t         *peer_port  = PEER_PORT(tcp, manip_type);
  ipv6_nat_entry_t *entry;
  
  if ( true == ipv6_nat_outbound_for_frag(netif,ipv6,local_ip,manip_type) )
  {
      return true;
  }  

#ifndef CONFIG_NET_NAT_HASH
  entry = &ip6_nat_entries[0];
#else
  /* Only create entry when it's the outermost packet (manip type is SRC). */
  entry = ipv6_nat_outbound_entry_find(netif, IP_PROTO_TCP,
              local_ip, *local_port, 0, 0,
              manip_type == NAT_MANIP_SRC);
#endif

  if (!entry)
    {
      return false;
    }

  if (tcp->flags & (TCP_FIN | TCP_RST))
    {
      entry->expire_time = TICK2SEC(nat_timer64_get()) + CONFIG_NET_NAT_TCP_FIN_EXPIRE_SEC;
    }

  /* Note: Field tcpchksum is not guaranteed exists in TCP header inside
   * ICMPv6 Error MSG, but we manually guarantee that it is inside valid
   * address (IOB >= IP + ICMPv6 + IP + TCP), so we can update it safely.
   */
#ifdef CONFIG_NET_NAT_HASH
  ipv6_nat_port_adjust(&tcp->tcpchksum, local_port, entry->external_port, entry->external_ip, manip_type);
#endif
  ipv6_nat_ip_adjust(&tcp->tcpchksum, local_ip, entry->external_ip, manip_type);

  return true;
}

/****************************************************************************
 * Name: ipv6_nat_outbound_udp
 *
 * Description:
 *   Check if we want to perform NAT with this outbound UDP packet before
 *   sending it. If so, translate the local IP/Port to external IP/Port.
 *
 * Input Parameters:
 *   netif      - The device to sent the packet (to get external IP).
 *   ipv6       - Points to the IPv6 header to translate.
 *   udp        - Points to the UDP header to translate.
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
ipv6_nat_outbound_udp(struct netif *netif,
                      struct ipv6_hdr_s *ipv6, struct udp_hdr_s *udp,
                      enum nat_manip_type_e manip_type)
{
  uint16_t         *local_ip   = MANIP_IPADDR(ipv6, manip_type);
  uint16_t         *local_port = MANIP_PORT(udp, manip_type);
  // uint16_t         *peer_ip    = PEER_IPADDR(ipv6, manip_type);
  // uint16_t         *peer_port  = PEER_PORT(udp, manip_type);
  uint16_t         *udpchksum;
  ipv6_nat_entry_t *entry;

  if ( true == ipv6_nat_outbound_for_frag(netif,ipv6,local_ip,manip_type) )
  {
      return true;
  }  

#ifndef CONFIG_NET_NAT_HASH
  entry = &ip6_nat_entries[0];
#else
  /* Only create entry when it's the outermost packet (manip type is SRC). */
  entry = ipv6_nat_outbound_entry_find(netif, IP_PROTO_UDP,
              local_ip, *local_port, 0, 0,
              manip_type == NAT_MANIP_SRC);
#endif

  if (!entry)
    {
      return false;
    }

  /* UDP checksum has special case 0 (no checksum) */

  udpchksum = udp->udpchksum != 0 ? &udp->udpchksum : NULL;
#ifdef CONFIG_NET_NAT_HASH
  ipv6_nat_port_adjust(udpchksum, local_port, entry->external_port, entry->external_ip, manip_type);
#endif
  ipv6_nat_ip_adjust(udpchksum, local_ip, entry->external_ip, manip_type);

  return true;
}

/****************************************************************************
 * Name: ipv6_nat_outbound_icmpv6
 *
 * Description:
 *   Check if we want to perform NAT with this outbound ICMPv6 packet before
 *   sending it. If so, translate the local IP/ID to external IP/ID.
 *
 * Input Parameters:
 *   netif      - The device to sent the packet (to get external IP).
 *   ipv6       - Points to the IPv6 header to translate.
 *   icmpv6     - Points to the ICMPv6 header to translate.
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
ipv6_nat_outbound_icmpv6(struct netif *netif,
                         struct ipv6_hdr_s *ipv6,
                         struct icmpv6_hdr_s *icmpv6,
                         enum nat_manip_type_e manip_type)
{
  uint16_t         *local_ip = MANIP_IPADDR(ipv6, manip_type);
  // uint16_t         *peer_ip  = PEER_IPADDR(ipv6, manip_type);
  ipv6_nat_entry_t *entry;
  
  if ( true == ipv6_nat_outbound_for_frag(netif,ipv6,local_ip,manip_type) )
  {
      return true;
  }  
  switch (icmpv6->type)
    {
      case ICMP6_TYPE_EREQ:
      case ICMP6_TYPE_EREP:
#ifndef CONFIG_NET_NAT_HASH
        entry = &ip6_nat_entries[0];
#else
        /* Note: Only create new entry when it's the outermost packet (that
         * is, manip type is SRC).
         */
        entry = ipv6_nat_outbound_entry_find(netif, IP6_NEXTH_ICMP6,
                    local_ip, icmpv6->data[0], 0, 0,
                    manip_type == NAT_MANIP_SRC);
#endif

        if (!entry)
          {
            return false;
          }

#ifdef CONFIG_NET_NAT_HASH
        ipv6_nat_port_adjust(&icmpv6->chksum, &icmpv6->data[0], entry->external_port, entry->external_ip, manip_type);
#endif
        ipv6_nat_ip_adjust(&icmpv6->chksum, local_ip, entry->external_ip, manip_type);
        return true;

      case ICMP6_TYPE_DUR:
      case ICMP6_TYPE_PTB:
      case ICMP6_TYPE_TE:
      case ICMP6_TYPE_PP:
        /* ICMPv6 Error MSG inside another ICMPv6 Error MSG is forbidden by
         * RFC4443, Section 2.4, Page 6, so we only process the outermost
         * ICMPv6 Error MSG (manip type is DST).
         */
          return false;

        if (manip_type == NAT_MANIP_SRC)
          {
            /* The payload in the ICMPv6 packet is the origin packet we got.
             * We don't need to check or backup any inner L4 data, because
             * every ICMPv6 error message (type < 128) MUST include as much
             * of the IPv6 offending (invoking) packet as possible. And the
             * inner packet will be translated by the inbound process
             * without needed to modify any outer packet checksum.
             */

            struct ipv6_hdr_s *inner =
                (struct ipv6_hdr_s *)(icmpv6 + 1);

            /* Find entry and translate inner. */

            if (!ipv6_nat_outbound_internal(netif, inner, NAT_MANIP_DST))
              {
                return false;
              }

            /* Adjust outer IP */

            ipv6_nat_ip_adjust(&icmpv6->chksum, local_ip,
                               inner->destipaddr, manip_type);

            return true;
          }
    }

  return false;
}

/****************************************************************************
 * Name: ipv6_nat_inbound_internal
 *
 * Description:
 *   Check if a received packet belongs to a NAT entry. If so, translate
 *   the external IP/Port to local IP/Port.
 *
 * Input Parameters:
 *   ipv6       - Points to the IPv6 header to translate.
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
ipv6_nat_inbound_internal(struct ipv6_hdr_s *ipv6,
                          enum nat_manip_type_e manip_type)
{
  uint8_t proto;
  void *l6hdr = net_ipv6_payload(ipv6, &proto);

  switch (proto)
    {
      case IP_PROTO_TCP:
        return ipv6_nat_inbound_tcp(ipv6, l6hdr, manip_type);

      case IP_PROTO_UDP:
        return ipv6_nat_inbound_udp(ipv6, l6hdr, manip_type);

      case IP6_NEXTH_ICMP6:
        return ipv6_nat_inbound_icmpv6(ipv6, l6hdr, manip_type);
    }

  return false;
}

/****************************************************************************
 * Name: ipv6_nat_outbound_internal
 *
 * Description:
 *   Check if we want to perform NAT with this outbound packet before
 *   sending it. If so, translate the local IP/Port to external IP/Port.
 *
 * Input Parameters:
 *   netif      - The device to sent the packet (to get external IP).
 *   ipv6       - Points to the IPv6 header to translate.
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
ipv6_nat_outbound_internal(struct netif *netif,
                           struct ipv6_hdr_s *ipv6,
                           enum nat_manip_type_e manip_type)
{
  uint8_t proto;
  void *l6hdr = net_ipv6_payload(ipv6, &proto);

  switch (proto)
    {
      case IP_PROTO_TCP:
        return ipv6_nat_outbound_tcp(netif, ipv6, l6hdr, manip_type);

      case IP_PROTO_UDP:
        return ipv6_nat_outbound_udp(netif, ipv6, l6hdr, manip_type);

      case IP6_NEXTH_ICMP6:
        return ipv6_nat_outbound_icmpv6(netif, ipv6, l6hdr, manip_type);
    }

  return false;
}

/****************************************************************************
 * Public Functions
 ****************************************************************************/

/****************************************************************************
 * Name: ipv6_nat_inbound
 *
 * Description:
 *   Check if a received packet belongs to a NAT entry. If so, translate it.
 *
 * Input Parameters:
 *   netif - The device on which the packet is received.
 *   ipv6  - Points to the IPv6 header.
 *
 ****************************************************************************/

int ipv6_nat_inbound(struct netif *netif,
                      struct ipv6_hdr_s *ipv6)
{
  /* We only process packets from NAT device and targeting at the address
   * assigned to the device.
   */

  if (netif_has_nat(netif))
    {
      if (ipv6_nat_inbound_internal(ipv6, NAT_MANIP_DST))
        {
          return 0;
        }
    }

  return 1;
}

/****************************************************************************
 * Name: ipv6_nat_outbound
 *
 * Description:
 *   Check if we want to perform NAT with this outbound packet before sending
 *   it. If so, translate it.
 *
 * Input Parameters:
 *   netif - The device on which the packet will be sent.
 *   ipv6  - Points to the IPv6 header.
 *   manip_type - Whether local IP/Port is in source or destination.
 *
 * Returned Value:
 *   Zero is returned if NAT is successfully applied, or is not enabled for
 *   this packet;
 *   A negated errno value is returned if error occured.
 *
 ****************************************************************************/

int ipv6_nat_outbound(struct netif *netif,
                      struct ipv6_hdr_s *ipv6,
                      enum nat_manip_type_e manip_type)
{
  /* We only process packets targeting at NAT device but not targeting at the
   * address assigned to the device.
   */

  if (netif_has_nat(netif))
    {
      bool translated = ipv6_nat_outbound_internal(netif, ipv6, manip_type);
      if (manip_type == NAT_MANIP_SRC && !translated)
        {
          /* Outbound entry creation failed, should have entry. */

          return -ENOMEM;
        }
    }

  return ERR_OK;
}

#endif /* CONFIG_NET_NAT */
#endif /* LWIP_IPV6 */
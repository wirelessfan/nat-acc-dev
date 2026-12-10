/**
 * @file lwip_nat.c
 * @brief lwIP NAT integration layer implementation
 *
 * Adaptation layer between lwIP and the NAT implementation.
 * Handles IPv4 NAT (NAT44) and IPv6 (NAT66) translation for IP forwarding.
 */

#include "lwip/opt.h"

#include "nat.h"
#include "lwip_nat.h"
#include "lwip/inet.h"
#include "lwip/inet_chksum.h"
#include "lwip/stats.h"
#include "lwip/netif.h"

#include "FreeRTOS.h"
#include "semphr.h"

#include <string.h>
#include <stdlib.h>

#if BW_NAT_DEBUG
void ipv4_nat_debug_print(struct pbuf *p)
{
  struct ip_hdr *iphdr = (struct ip_hdr *)p->payload;

  LWIP_DEBUGF(NAT_DEBUG, ("IP header:\n"));
  LWIP_DEBUGF(NAT_DEBUG, ("+-------------------------------+\n"));
  LWIP_DEBUGF(NAT_DEBUG, ("|%2d |%2d |  0x%02x |     %5u     | (v, hl, tos, len)\n",
                         (u16_t)IPH_V(iphdr),
                         (u16_t)IPH_HL(iphdr),
                         (u16_t)IPH_TOS(iphdr),
                         lwip_ntohs(IPH_LEN(iphdr))));
  LWIP_DEBUGF(NAT_DEBUG, ("+-------------------------------+\n"));
  LWIP_DEBUGF(NAT_DEBUG, ("|    %5u      |%u%u%u|    %4u   | (id, flags, offset)\n",
                         lwip_ntohs(IPH_ID(iphdr)),
                         (u16_t)(lwip_ntohs(IPH_OFFSET(iphdr)) >> 15 & 1),
                         (u16_t)(lwip_ntohs(IPH_OFFSET(iphdr)) >> 14 & 1),
                         (u16_t)(lwip_ntohs(IPH_OFFSET(iphdr)) >> 13 & 1),
                         (u16_t)(lwip_ntohs(IPH_OFFSET(iphdr)) & IP_OFFMASK)));
  LWIP_DEBUGF(NAT_DEBUG, ("+-------------------------------+\n"));
  LWIP_DEBUGF(NAT_DEBUG, ("|  %3u  |  %3u  |    0x%04x     | (ttl, proto, chksum)\n",
                         (u16_t)IPH_TTL(iphdr),
                         (u16_t)IPH_PROTO(iphdr),
                         lwip_ntohs(IPH_CHKSUM(iphdr))));
  LWIP_DEBUGF(NAT_DEBUG, ("+-------------------------------+\n"));
  LWIP_DEBUGF(NAT_DEBUG, ("|  %3u  |  %3u  |  %3u  |  %3u  | (src)\n",
                         ip4_addr1_16_val(iphdr->src),
                         ip4_addr2_16_val(iphdr->src),
                         ip4_addr3_16_val(iphdr->src),
                         ip4_addr4_16_val(iphdr->src)));
  LWIP_DEBUGF(NAT_DEBUG, ("+-------------------------------+\n"));
  LWIP_DEBUGF(NAT_DEBUG, ("|  %3u  |  %3u  |  %3u  |  %3u  | (dest)\n",
                         ip4_addr1_16_val(iphdr->dest),
                         ip4_addr2_16_val(iphdr->dest),
                         ip4_addr3_16_val(iphdr->dest),
                         ip4_addr4_16_val(iphdr->dest)));
  
}
#endif

/**
 * NAPT for a forwarded packet. It checks weather we need NAPT and modify
 * the packet source address and port if needed.
 *
 * @param p the packet to forward (p->payload points to IP header)
 * @param iphdr the IP header of the input packet
 * @param inp the netif on which this packet was received
 * @param outp the netif on which this packet will be sent
 * @return ERR_OK if packet should be sent, or ERR_RTE if it should be dropped
 */
err_t ip4_nat_forward(struct pbuf *p, struct ipv4_hdr_s *iphdr, struct netif *inp, struct netif *outp)
{
  err_t ret;

  if (!netif_has_nat(inp)){
    return ERR_OK;
  }

//    if(iphdr->dest.addr == 0x0102a8c0)
  {
#if BW_NAT_DEBUG
    io_printf("Pre nat outbound:\n");
    ipv4_nat_debug_print(p);
#endif

    ret = ipv4_nat_outbound(outp, iphdr, NAT_MANIP_SRC);

#if BW_NAT_DEBUG
    io_printf("After nat outbound: %d\n", ret);
    ipv4_nat_debug_print(p);
#endif
  }
  return ret;
}

/**
 * NAPT for an input packet. It checks weather the destination is on NAPT
 * table and modifythe packet destination address and port if needed.
 *
 * @param p the packet to forward (p->payload points to IP header)
 * @param iphdr the IP header of the input packet
 * @param inp the netif on which this packet was received
 */
err_t ip4_nat_recv(struct netif *inp, struct pbuf *p, struct ipv4_hdr_s *iphdr)
{
    err_t ret;

#if BW_NAT_DEBUG
    io_printf("Pre nat inbound:\n");
    ipv4_nat_debug_print(p);
#endif

    ret = ipv4_nat_inbound(inp, iphdr, NAT_MANIP_DST);

#if BW_NAT_DEBUG
    io_printf("After nat inbound: %d\n", ret);
    ipv4_nat_debug_print(p);
#endif

    return ret;
}
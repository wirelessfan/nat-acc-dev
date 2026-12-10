/***************************************************************************
@(#)Copyright(C)2026,BlueWave Technology Co,. LTD.
File name   : nat.c
Description : Network address translation for lwIP.
History:
***************************************************************************/

/****************************************************************************
 * Included Files
 ****************************************************************************/
#include "nat.h"
#include "utils.h"
#include "nat_bitmap.h"
#include "nat_firewall.h"

extern void assign_netif_cfg(uint8_t *ip);
extern void dhcp_config_set(uint8_t *ip);

#if defined(CONFIG_NET_NAT)

#ifndef CONFIG_NET_NAT_HASH
extern struct ipv4_nat_entry nat_entries[NUM_NAT_ENTRY];
extern struct ipv6_nat_entry ip6_nat_entries[NUM_NAT_ENTRY];
#endif

u32_t ipv6AddrForNas[4] = {0};

static struct nat_timer_s nat_timer = 
{
  .last_rtc_value = 0,
  .overflow_count = 0
};

/****************************************************************************
 * Private Functions
 ****************************************************************************/

/****************************************************************************
 * Name: nat_port_select_without_stack
 *
 * Description:
 *   Select an available port number for TCP/UDP protocol, or id for ICMP.
 *   Used when corresponding stack is disabled.
 *
 * Input Parameters:
 *   domain     - The domain of the packet.
 *   protocol   - The L4 protocol of the packet.
 *   ip         - IPv4 address in network byte order or a pointer to an IPv6 address.
 *   local_port - The local port (in network byte order), as reference.
 *
 * Returned Value:
 *   port number on success; 0 on failure
 *
 ****************************************************************************/

static uint16_t nat_port_select_without_stack(
    uint8_t domain, uint8_t protocol, uintptr_t ip,
    uint16_t local_port,uint16_t* external_port)
{
  uint16_t portno = local_port;
  uint16_t hport = PP_HTONS(portno);
  uint32_t num = 0;  
  // printf("local_port: 0x%x\n", local_port);
  while (nat_port_inuse(domain, protocol, ip, portno))
    {
      NET_PORT_NEXT_NH(portno, hport);
      // printf("nat_port_inuse: 0x%x\n", portno);
      num++;
      if (portno == local_port)
        {
          /* We have looped back, failed. */
          io_printf("looped back  protocol:%d, ip:0x%x, portno:0x%x, count:%d PP_HTONS:0x%x\n",protocol,ip,portno,num,PP_HTONS(portno));
          return 0;
        }
    }
  // printf("portno: 0x%x\n", portno);
  *external_port = portno;
  return 1;
}

/****************************************************************************
 * Public Functions
 ****************************************************************************/

/****************************************************************************
 * Name: nat_enable
 *
 * Description:
 *   Enable NAT function on a network device.
 *
 * Input Parameters:
 *   dev   - The device on which the outbound packets will be masqueraded.
 *
 * Returned Value:
 *   Zero is returned if NAT function is successfully enabled on the device;
 *   A negated errno value is returned if failed.
 *
 ****************************************************************************/
// extern struct netif gnetif;
int nat_enable(struct netif *netif)
{
  // net_lock();

  if (netif_has_nat(netif))
    {
      io_printf("WARNING: NAT was already enabled for %s!\n", netif->name);
      // net_unlock();
      return -1;
    }

  netif_set_nat(netif);

#ifdef CONFIG_NET_NAT_HASH
  nat_init_bitmap(MAX_ENTRY_NUM);
#endif

  /** Option */
  // nat_timer.last_rtc_value = AON_rtcGetCurrCnt();

  // net_unlock();
  return ERR_OK;
}

/****************************************************************************
 * Name: nat_disable
 *
 * Description:
 *   Disable NAT function on a network device.
 *
 * Input Parameters:
 *   dev   - The device on which the NAT function will be disabled.
 *
 * Returned Value:
 *   Zero is returned if NAT function is successfully disabled on the device;
 *   A negated errno value is returned if failed.
 *
 ****************************************************************************/

// int nat_disable(struct netif *netif)
// {
//   // net_lock();

//   if (!netif_has_nat(netif))
//     {
//       printf("WARNING: NAT was not enabled for %s!\n", dev->d_ifname);
//       net_unlock();
//       return -ENODEV;
//     }

//   /* Clear entries related to dev. */

//   ipv4_nat_entry_clear(netif);

//   IFF_CLR_NAT(dev->d_flags);

//   // net_unlock();
//   return ERR_OK;
// }

void nat_idle_hook(void *arg)
{
#if defined(CONFIG_NET_NAT_HASH)
    struct netif* _netif = (struct netif*)arg;
    if (netif_has_nat(_netif))
    {
        uint64_t tick = nat_timer64_get();
        uint32_t current_time = TICK2SEC(tick);

        ipv4_nat_reclaim_entry(current_time);

#if LWIP_IPV6
        ipv6_nat_reclaim_entry(current_time);
#endif
    }
#endif
}

/****************************************************************************
 * Name: nat_port_inuse
 *
 * Description:
 *   Check whether a port is currently used by NAT.
 *
 * Input Parameters:
 *   domain        - The domain of the packet.
 *   protocol      - The L4 protocol of the packet.
 *   ip            - IPv4 address in network byte order or a pointer to an IPv6 address.
 *   port          - The port number to check (in network byte order).
 *
 * Returned Value:
 *   True if the port is already used by NAT, otherwise false.
 *
 ****************************************************************************/

bool nat_port_inuse(uint8_t domain, uint8_t protocol,
                    uintptr_t ip, uint16_t port)
{
#ifdef CONFIG_NET_NAT_HASH
  if (domain == PF_INET)
    {
      if (nat_firewall_external_port_reserved(protocol, PP_NTOHS(port)))
        {
          return true;
        }

      return !!ipv4_nat_inbound_entry_find(protocol, ip, port,
                                           IPADDR_ANY, 0, false);
    }

#if LWIP_IPV6
  if (domain == PF_INET6)
    {
      return !!ipv6_nat_inbound_entry_find(protocol, (const uint16_t *)ip, port,
                                           g_ipv6_unspecaddr, 0, false);
    }
#endif

  return false;
#endif
}

/****************************************************************************
 * Name: nat_port_select
 *
 * Description:
 *   Select an available port number for TCP/UDP protocol, or id for ICMP.
 *
 * Input Parameters:
 *   dev         - The device on which the packet will be sent.
 *   domain      - The domain of the packet.
 *   protocol    - The L4 protocol of the packet.
 *   external_ip - IPv4 address in network byte order or a pointer to an IPv6 address.
 *   local_port  - The local port of the packet, as reference.
 *
 * Returned Value:
 *   External port number on success; 0 on failure
 *
 ****************************************************************************/

uint16_t nat_port_select(struct netif *netif,
                         uint8_t domain, uint8_t protocol,
                         uintptr_t external_ip,
                         uint16_t local_port,uint16_t* external_port)
{
  switch (protocol)
    {
      case IP_PROTO_TCP:
        {
          return nat_port_select_without_stack(domain, IP_PROTO_TCP,
                                               external_ip, local_port,external_port);
        }

      case IP_PROTO_UDP:
        {
          return nat_port_select_without_stack(domain, IP_PROTO_UDP,
                                               external_ip, local_port,external_port);
        }
      case IP_PROTO_ICMP:
        {
          return nat_port_select_without_stack(domain, IP_PROTO_ICMP,
                                               external_ip, local_port,external_port);
        }
    }
   *external_port = local_port;
  /* Select original port for unsupported protocol. */
  return 1;
}

/****************************************************************************
 * Name: nat_expire_time
 *
 * Description:
 *   Get the expiration time of a specific protocol.
 *
 * Input Parameters:
 *   protocol - The L4 protocol of the packet.
 *
 * Returned Value:
 *   The expiration time of the protocol.
 *
 ****************************************************************************/

uint32_t nat_expire_time(uint8_t protocol)
{
  /* Note: May add logic here to move recent node to head side if each chain
   * in hashtable is still too long (with long expire time).
   */
  // GTime tick;
  // GTime_GetTime(&tick);
  uint64_t tick = nat_timer64_get();
  switch (protocol)
    {
      case IP_PROTO_TCP:
        /* NOTE: According to RFC2663, Section 2.6, Page 5, we can reduce the
         * time to 4min if we have received FINs from both side of one
         * connection, and keep 24h for other TCP connections. However, full
         * cone NAT may have multiple connections on one entry, so this
         * optimization may not work and we only use one expiration time.
         */

        return TICK2SEC(tick) +
               CONFIG_NET_NAT_TCP_EXPIRE_SEC;

      case IP_PROTO_UDP:
        return TICK2SEC(tick) +
               CONFIG_NET_NAT_UDP_EXPIRE_SEC;

      case IP_PROTO_ICMP:
        return TICK2SEC(tick) +
               CONFIG_NET_NAT_ICMP_EXPIRE_SEC;


#if LWIP_IPV6
      case IP6_NEXTH_ICMP6:
        return TICK2SEC(tick) +
               CONFIG_NET_NAT_ICMPv6_EXPIRE_SEC;
#endif

      default:
        printf("WARNING: Unsupported protocol %d\n", protocol);
        return 0;
  }
}

// void ipv4_SetNatEntryExtIp(u32_t ulExternal_ip)
// {
// #ifndef CONFIG_NET_NAT_HASH
//   struct ipv4_nat_entry *entry = &nat_entries[0];

//   memcpy(entry->external_ip, &ulExternal_ip, 4);
// #else

// #endif

//   return ;
// }

// void ipv4_ApiSetNatEntryExtIp(u8_t *ucExternal_ip)
// {
//   io_printf("External IPv4 addr: %d.%d.%d.%d\n", ucExternal_ip[0],ucExternal_ip[1],ucExternal_ip[2],ucExternal_ip[3]);

//   if(netif_has_nat(&gnetif))
//   {
// #ifndef CONFIG_NET_NAT_HASH
//     struct ipv4_nat_entry *entry = &nat_entries[0];
//     memcpy(&entry->external_ip, ucExternal_ip, 4);
// #endif
//     memcpy(&(gnetif.ext_ip_addr), ucExternal_ip, 4);
//   }
//   else
//   {
//     assign_netif_cfg(ucExternal_ip);
//     dhcp_config_set(ucExternal_ip);
//   }
//   return ;
// }

// #if defined(IMS_ENABLE)
// extern char  ims_ue_ip_str[39];
// #endif

// #if LWIP_IPV6
// void ipv6_ApiSetNatEntryExtIp(u8_t *ucExternal_ip, u8_t ip6_addr_part)
// {
//   if(IPV6_ADDR_INTERFACE_ID == ip6_addr_part)
//   {
//     io_printf("External IPv6 interface id: %04X:%04X:%04X:%04X\n", 
//     (uint16_t)ucExternal_ip[0] << 8 | ucExternal_ip[1], (uint16_t)ucExternal_ip[2] << 8 | ucExternal_ip[3],
//     (uint16_t)ucExternal_ip[4] << 8 | ucExternal_ip[5],(uint16_t)ucExternal_ip[6] << 8 | ucExternal_ip[7]);

// #if defined(IMS_ENABLE)
//     snprintf(ims_ue_ip_str+20,6,"%04X:", (uint16_t)ucExternal_ip[0] << 8 | ucExternal_ip[1]);
//     snprintf(ims_ue_ip_str+25,6,"%04X:", (uint16_t)ucExternal_ip[2] << 8 | ucExternal_ip[3]);
//     snprintf(ims_ue_ip_str+30,6,"%04X:", (uint16_t)ucExternal_ip[4] << 8 | ucExternal_ip[5]);
//     snprintf(ims_ue_ip_str+35,5,"%04X",  (uint16_t)ucExternal_ip[6] << 8 | ucExternal_ip[7]);
//     io_printf("%s",ims_ue_ip_str);
// #endif
//   }
//   else if(IPV6_ADDR_PREFIX == ip6_addr_part)
//   {
//     io_printf("External IPv6 prefix addr: %04X:%04X:%04X:%04X\n", 
//     (uint16_t)ucExternal_ip[0] << 8 | ucExternal_ip[1], (uint16_t)ucExternal_ip[2] << 8 | ucExternal_ip[3],
//     (uint16_t)ucExternal_ip[4] << 8 | ucExternal_ip[5],(uint16_t)ucExternal_ip[6] << 8 | ucExternal_ip[7]);
//   }
//   else{

//   }

//   if(IPV6_ADDR_PREFIX == ip6_addr_part)
//   {
//     memcpy(ipv6AddrForNas, ucExternal_ip, 8);
//   }
//   else if(IPV6_ADDR_INTERFACE_ID == ip6_addr_part)
//   {
//     memcpy(&ipv6AddrForNas[2], ucExternal_ip, 8);
//   }

//   if(netif_has_nat(&gnetif))
//   {
//     if(IPV6_ADDR_PREFIX == ip6_addr_part)
//     {
//       memcpy(&(gnetif.ext_ip6_addr.addr[0]), ucExternal_ip, 8);
// #ifndef CONFIG_NET_NAT_HASH
//       memcpy(&(ip6_nat_entries[0].external_ip[0]), ucExternal_ip, 8);
// #endif
//     }
//     else if(IPV6_ADDR_INTERFACE_ID == ip6_addr_part)
//     {
//       memcpy(&(gnetif.ext_ip6_addr.addr[2]), ucExternal_ip, 8);
// #ifndef CONFIG_NET_NAT_HASH
//       memcpy(&(ip6_nat_entries[0].external_ip[4]), ucExternal_ip, 8);
// #endif
//     }
//   }
//   else
//   {
//     assign_netif_ipv6_cfg(ucExternal_ip, ip6_addr_part);
//     // dhcp_config_set(ucExternal_ip);
//   }
//   return ;
// }

// void ipv6_ApiGetPrefixUsingIfId(u8_t *pucPrefix, u8_t *pucIfId)
// {
//     u8_t i = 0;
//     u8_t ret = 1;
//     u8_t addr[16] = {0};

//     memcpy(addr, ipv6AddrForNas, 16);

//     for(i = 0; i < 8; i++)
//     {
//         if(addr[8 + i] != pucIfId[i])
//         {
//             return;
//         }
//     }

//     for(i = 0; i < 8; i++)
//     {
//         pucPrefix[i] = addr[i];
//     }
// }
// #endif

// void ipv4_SetNatEntryLocalIp(u32_t ulLocal_ip)
// {
// #ifndef CONFIG_NET_NAT_HASH
//   struct ipv4_nat_entry *entry = &nat_entries[0];
  
//   memcpy(&entry->local_ip, &ulLocal_ip, 4);
// #else

// #endif

//   return ;
// }

uint64_t nat_timer64_get(void)
{
    // 读取当前硬件定时器值
    uint32_t current_rtc = AON_rtcGetCurrCnt();

    // 检测回环：当前值小于上次值表示发生溢出
    if ((current_rtc < nat_timer.last_rtc_value) && (nat_timer.last_rtc_value - current_rtc > 0x80000000)) 
    {
        nat_timer.overflow_count++;
        io_printf("current_rtc: 0x%x, last_rtc_value: 0x%x, overflow_count: %d\n", current_rtc, nat_timer.last_rtc_value, nat_timer.overflow_count);
    }

    // 更新上次记录值
    nat_timer.last_rtc_value = current_rtc;

    // 组合64位值：高32位是溢出计数，低32位是当前硬件值
    return ((uint64_t)nat_timer.overflow_count << 32) | current_rtc;

}

#endif

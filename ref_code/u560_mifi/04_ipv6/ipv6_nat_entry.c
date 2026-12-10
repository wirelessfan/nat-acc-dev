/***************************************************************************
@(#)Copyright(C)2026,BlueWave Technology Co,. LTD.
File name   : ipv6_nat_entry.c
Description : IPv6 NAT mapping table management.
History:
***************************************************************************/

/****************************************************************************
 * Included Files
 ****************************************************************************/

#include "hashtable.h"
#include "nat.h"
#include "nat_bitmap.h"

#if LWIP_IPV6
#if defined(CONFIG_NET_NAT) && defined(CONFIG_NET_NAT_HASH)

/****************************************************************************
 * Private Data
 ****************************************************************************/

static DECLARE_HASHTABLE(g_nat66_inbound, CONFIG_NET_NAT_HASH_BITS);
static DECLARE_HASHTABLE(g_nat66_outbound, CONFIG_NET_NAT_HASH_BITS);

/* Group NAT runtime state & statistics for NAT66 (IPv6) */
struct nat66_ctx_s
{
  uint32_t used;         /* current used entries */
  uint32_t max;          /* configured max entries */
  uint32_t static_max;   /* max static entries */
  uint32_t last_scan;    /* last scan bucket index (spread start) */

  /* runtime statistics */
  uint32_t evicted;      /* total evicted entries */
  uint32_t rejected;     /* total rejected creates when full */
  uint32_t reclaim_runs; /* reclaim invocation count */
  uint32_t alloc_attempts; /* total create attempts */
};

static struct nat66_ctx_s g_nat66_ctx =
  {
    .used = 0,
    .max = MAX_ENTRY_NUM,
    .static_max = NAT_STATIC_ENTRY_MAX,
    .last_scan = 0,
    .evicted = 0,
    .rejected = 0,
    .reclaim_runs = 0,
    .alloc_attempts = 0,
  };

/****************************************************************************
 * Private Functions
 ****************************************************************************/

/****************************************************************************
 * Name: ipv6_nat_hash_key
 *
 * Description:
 *   Create a hash key for NAT66.
 *
 ****************************************************************************/

static inline uint32_t ipv6_nat_hash_key(const net_ipv6addr_t ip,
                                         uint16_t port, uint8_t protocol)
{
  uint32_t key = (((uint32_t)ip[0] << 16) | ip[1]) ^
                 (((uint32_t)ip[2] << 16) | ip[3]) ^
                 (((uint32_t)ip[4] << 16) | ip[5]) ^
                 (((uint32_t)ip[6] << 16) | ip[7]);

  return key ^ ((uint32_t)protocol << 16) ^ port;
}

/****************************************************************************
 * Name: ipv6_nat_entry_refresh
 *
 * Description:
 *   Refresh a NAT entry, update its expiration time.
 *
 * Input Parameters:
 *   entry      - The entry to refresh.
 *
 ****************************************************************************/

static void ipv6_nat_entry_refresh(ipv6_nat_entry_t *entry)
{
  entry->expire_time = nat_expire_time(entry->protocol);
}

/****************************************************************************
 * Name: ipv6_nat_entry_create
 *
 * Description:
 *   Create a NAT entry and insert into entry list.
 *
 * Input Parameters:
 *   protocol      - The L4 protocol of the packet.
 *   external_ip   - The external ip of the packet.
 *   external_port - The external port of the packet.
 *   local_ip      - The local ip of the packet.
 *   local_port    - The local port of the packet.
 *   peer_ip       - The peer ip of the packet.
 *   peer_port     - The peer port of the packet.
 *
 * Returned Value:
 *   Pointer to entry on success; null on failure
 *
 ****************************************************************************/

ipv6_nat_entry_t *
ipv6_nat_entry_create(uint8_t protocol, const net_ipv6addr_t external_ip,
                      uint16_t external_port, const net_ipv6addr_t local_ip,
                      uint16_t local_port, const net_ipv6addr_t peer_ip,
                      uint16_t peer_port)
{
  ipv6_nat_entry_t *entry = nat_allocate_block(PF_INET6);
  if (entry == NULL)
    {
      io_printf("WARNING: Failed to allocate IPv6 NAT entry\n");
      return NULL;
    }

  g_nat66_ctx.alloc_attempts++;

  entry->protocol      = protocol;
  entry->external_port = external_port;
  entry->local_port    = local_port;
#ifdef CONFIG_NET_NAT66_SYMMETRIC
  entry->peer_port     = peer_port;
#endif
  net_ipv6addr_copy(entry->external_ip, external_ip);
  net_ipv6addr_copy(entry->local_ip, local_ip);
#ifdef CONFIG_NET_NAT66_SYMMETRIC
  net_ipv6addr_copy(entry->peer_ip, peer_ip);
#endif

  ipv6_nat_entry_refresh(entry);

  hashtable_add(g_nat66_inbound, &entry->hash_inbound,
                ipv6_nat_hash_key(external_ip, external_port, protocol));
  hashtable_add(g_nat66_outbound, &entry->hash_outbound,
                ipv6_nat_hash_key(local_ip, local_port, protocol));

#ifdef CONFIG_NETLINK_NETFILTER
  netlink_conntrack_notify(IPCTNL_MSG_CT_NEW, PF_INET6, entry);
#endif

  return entry;
}

/****************************************************************************
 * Name: ipv6_nat_entry_delete
 *
 * Description:
 *   Delete a NAT entry and remove from entry list.
 *
 * Input Parameters:
 *   entry      - The entry to remove.
 *
 ****************************************************************************/

static void ipv6_nat_entry_delete(ipv6_nat_entry_t *entry)
{
  hashtable_delete(g_nat66_inbound, &entry->hash_inbound,
                   ipv6_nat_hash_key(entry->external_ip,
                                     entry->external_port,
                                     entry->protocol));
  hashtable_delete(g_nat66_outbound, &entry->hash_outbound,
                   ipv6_nat_hash_key(entry->local_ip,
                                     entry->local_port,
                                     entry->protocol));

#ifdef CONFIG_NETLINK_NETFILTER
  netlink_conntrack_notify(IPCTNL_MSG_CT_DELETE, PF_INET6, entry);
#endif

  nat_free_block(entry);
  entry = NULL;
}

/****************************************************************************
 * Name: ipv6_nat_reclaim_entry
 *
 * Description:
 *   Try reclaim all expired NAT entries.
 *   Only works after every CONFIG_NET_NAT_ENTRY_RECLAIM_SEC (low frequency).
 *
 *   Although expired entries will be automatically reclaimed when matching
 *   inbound/outbound entries, there might be some situations that entries
 *   will be kept in memory, e.g. big hashtable with only a few connections.
 *
 * Assumptions:
 *   NAT is initialized.
 *
 ****************************************************************************/

#if CONFIG_NET_NAT_ENTRY_RECLAIM_SEC > 0
static void ipv6_nat_reclaim_entry_cb(ipv6_nat_entry_t *entry,
                                      void *arg)
{
  uint32_t current_time = *(uint32_t *)arg;

  if (entry->expire_time - current_time <= 0)
    {
      ipv6_nat_entry_delete(entry);
    }
}

void ipv6_nat_reclaim_entry(uint32_t current_time)
{
  static uint32_t next_reclaim_time = CONFIG_NET_NAT_ENTRY_RECLAIM_SEC;

  if (next_reclaim_time <= current_time)
    {
      // io_printf("INFO: Reclaiming all expired NAT66 entries.\n");
      ipv6_nat_entry_foreach(ipv6_nat_reclaim_entry_cb, &current_time);
      next_reclaim_time = current_time + CONFIG_NET_NAT_ENTRY_RECLAIM_SEC;
    }
}
#else
#  define ipv6_nat_reclaim_entry(t)
#endif

/* Try to evict up to want_count entries by scanning up to scan_buckets
 * buckets in outbound hashtable. Return number evicted.
 * This function assumes nat_lock is held by caller.
 */
static uint32_t ipv6_nat_try_bounded_evict(uint32_t want_count, uint32_t scan_buckets)
{
  hash_node_t *p;
  hash_node_t *tmp;
  uint32_t evicted = 0;
  uint32_t buckets = hashtable_size(g_nat66_outbound);
  uint32_t start = g_nat66_ctx.last_scan & (buckets - 1);
  uint32_t bidx = start;
  uint32_t scanned = 0;
  uint64_t tick = nat_timer64_get();
  uint32_t current_time = TICK2SEC(tick);

  ipv6_nat_entry_t *fallback = NULL;

  if (buckets <= 0)
    {
      return 0;
    }
  // while (scanned < scan_buckets && evicted < want_count)
  while (scanned < buckets && evicted < want_count)
    {
      ipv6_nat_entry_t *best = NULL;
      ipv6_nat_entry_t *best_udp = NULL;

      dq_for_every(&g_nat66_outbound[bidx], p)
        {
          ipv6_nat_entry_t *entry =
            container_of(p, ipv6_nat_entry_t, hash_outbound);

          /* Immediate reclaim of expired entries */
          if (entry->expire_time <= current_time)
            {
              ipv6_nat_entry_delete(entry);
              evicted++;
              g_nat66_ctx.evicted++;
              break; /* move to next bucket */
            }

          /* track best overall (earliest expire_time) */
          if (!best || entry->expire_time < best->expire_time)
            {
              best = entry;
            }

          /* track best UDP candidate separately */
          if (entry->protocol == IP_PROTO_UDP)
            {
              if (!best_udp || entry->expire_time < best_udp->expire_time)
                {
                  best_udp = entry;
                }
            }
        }

      if (evicted >= want_count)
        {
          break;
        }

      ipv6_nat_entry_t *candidate = NULL;
      if (best_udp && (!best || best_udp->expire_time <= best->expire_time))
        {
          candidate = best_udp;
        }
      else
        {
          candidate = best;
        }

      if (candidate)
        {
          if (candidate->expire_time <= current_time ||
              candidate->protocol == IP_PROTO_UDP ||
              candidate->expire_time - current_time <= CONFIG_NET_NAT_EVICT_NEAR_EXPIRE_SEC)
            {
              ipv6_nat_entry_delete(candidate);
              evicted++;
              g_nat66_ctx.evicted++;
            }
          else if (!fallback || candidate->expire_time < fallback->expire_time)
            {
              fallback = candidate;
            }
        }

      scanned++;
      bidx++;
      if (bidx >= buckets)
        {
          bidx = 0;
        }
    }

  /* TCP fallback: if no entry met the three preferred eviction conditions
   * after scanning the entire table, evict the one with the earliest
   * expire_time to prevent pool exhaustion deadlock.
   */
  if (evicted < want_count && fallback)
    {
      ipv6_nat_entry_delete(fallback);
      evicted++;
      g_nat66_ctx.evicted++;
    }

  /* advance last scan start to spread next scan */
  g_nat66_ctx.last_scan = bidx;

  return evicted;
}

/****************************************************************************
 * Name: ipv6_nat_entry_clear_cb
 *
 * Description:
 *   Clear an entry related to netif. Called when NAT will be disabled on
 *   any device.
 *
 ****************************************************************************/

static void ipv6_nat_entry_clear_cb(ipv6_nat_entry_t *entry,
                                    void *arg)
{
  struct netif *netif = arg;

  if (net_ipv6addr_cmp(entry->external_ip, IPV6_NETIF_IP_ADDR(netif)))
    {
      ipv6_nat_entry_delete(entry);
    }
}

/****************************************************************************
 * Public Functions
 ****************************************************************************/

/****************************************************************************
 * Name: ipv6_nat_entry_clear
 *
 * Description:
 *   Clear all entries related to netif. Called when NAT will be disabled on
 *   any device.
 *
 * Input Parameters:
 *   netif - The device on which NAT entries will be cleared.
 *
 * Assumptions:
 *   NAT is initialized.
 *
 ****************************************************************************/

void ipv6_nat_entry_clear(struct netif *netif)
{
  ipv6_nat_entry_foreach(ipv6_nat_entry_clear_cb, netif);
}

/****************************************************************************
 * Name: ipv6_nat_entry_foreach
 *
 * Description:
 *   Call the callback function for each NAT entry.
 *
 * Input Parameters:
 *   cb  - The callback function.
 *   arg - The argument to pass to the callback function.
 *
 ****************************************************************************/

void ipv6_nat_entry_foreach(ipv6_nat_entry_cb_t cb, void *arg)
{
  hash_node_t *p;
  hash_node_t *tmp;
  int i;

  hashtable_for_every_safe(g_nat66_inbound, p, tmp, i)
    {
      ipv6_nat_entry_t *entry =
        container_of(p, ipv6_nat_entry_t, hash_inbound);

      cb(entry, arg);
    }
}

/****************************************************************************
 * Name: ipv6_nat_inbound_entry_find
 *
 * Description:
 *   Find the inbound entry in NAT entry list.
 *
 * Input Parameters:
 *   protocol      - The L4 protocol of the packet.
 *   external_ip   - The external ip of the packet, supports INADDR_ANY.
 *   external_port - The external port of the packet.
 *   peer_ip       - The peer ip of the packet.
 *   peer_port     - The peer port of the packet.
 *   refresh       - Whether to refresh the selected entry.
 *
 * Returned Value:
 *   Pointer to entry on success; null on failure
 *
 ****************************************************************************/

ipv6_nat_entry_t *
ipv6_nat_inbound_entry_find(uint8_t protocol,
                            const net_ipv6addr_t external_ip,
                            uint16_t external_port,
                            const net_ipv6addr_t peer_ip,
                            uint16_t peer_port, bool refresh)
{
  hash_node_t *p;
  hash_node_t *tmp;
  bool skip_ip = net_ipv6addr_cmp(external_ip, g_ipv6_unspecaddr);
#ifdef CONFIG_NET_NAT66_SYMMETRIC
  bool skip_peer = net_ipv6addr_cmp(peer_ip, g_ipv6_unspecaddr);
#endif
  // GTime tick;
  // GTime_GetTime(&tick);
  uint64_t tick = nat_timer64_get();
  uint32_t current_time = TICK2SEC(tick);

  // ipv6_nat_reclaim_entry(current_time);

  hashtable_for_every_possible_safe(g_nat66_inbound, p, tmp,
                    ipv6_nat_hash_key(external_ip, external_port, protocol))
    {
      ipv6_nat_entry_t *entry =
        container_of(p, ipv6_nat_entry_t, hash_inbound);

      /* Remove expired entries. */

      if (entry->expire_time <= current_time)
        {
          ipv6_nat_entry_delete(entry);
          continue;
        }

      if (entry->protocol == protocol &&
          (skip_ip || net_ipv6addr_cmp(entry->external_ip, external_ip)) &&
          entry->external_port == external_port
#ifdef CONFIG_NET_NAT66_SYMMETRIC
          && (skip_peer || (net_ipv6addr_cmp(entry->peer_ip, peer_ip) &&
                            entry->peer_port == peer_port))
#endif
          )
        {
          if (refresh)
            {
              ipv6_nat_entry_refresh(entry);
            }

          return entry;
        }
    }

  if (refresh) /* false = a test of whether entry exists, no need to warn */
    {
      io_printf("Released IPv6 inbound NAT entry for proto=%d, external_ip=[%04x:%04x:%04x:%04x:%04x:%04x:%04x:%04x], external_ip=0x%x.\n",
            protocol, external_ip[0], external_ip[1], external_ip[2],
            external_ip[3], external_ip[4], external_ip[5], external_ip[6],
            external_ip[7], external_port);
      // DlDtd_NatConvertFailPrintf( );      
    }

  return NULL;
}

/****************************************************************************
 * Name: ipv6_nat_outbound_entry_find
 *
 * Description:
 *   Find the outbound entry in NAT entry list. Create one if corresponding
 *   entry does not exist.
 *
 * Input Parameters:
 *   netif      - The device on which the packet will be sent.
 *   protocol   - The L4 protocol of the packet.
 *   local_ip   - The local ip of the packet.
 *   local_port - The local port of the packet.
 *   peer_ip    - The peer ip of the packet.
 *   peer_port  - The peer port of the packet.
 *   try_create - Try create the entry if no entry found.
 *
 * Returned Value:
 *   Pointer to entry on success; null on failure
 *
 ****************************************************************************/

ipv6_nat_entry_t *
ipv6_nat_outbound_entry_find(struct netif *netif, uint8_t protocol,
                             net_ipv6addr_t local_ip,
                             uint16_t local_port,
                             net_ipv6addr_t peer_ip,
                             uint16_t peer_port, bool try_create)
{
  hash_node_t *p;
  hash_node_t *tmp;
  uint16_t external_port;
  net_ipv6addr_t external_ip;
  uint64_t tick = nat_timer64_get();
  uint32_t current_time = TICK2SEC(tick);

  // ipv6_nat_reclaim_entry(current_time);

  hashtable_for_every_possible_safe(g_nat66_outbound, p, tmp,
                          ipv6_nat_hash_key(local_ip, local_port, protocol))
    {
      ipv6_nat_entry_t *entry =
        container_of(p, ipv6_nat_entry_t, hash_outbound);

      /* Remove expired entries. */

      if (entry->expire_time <= current_time)
        {
          ipv6_nat_entry_delete(entry);
          continue;
        }

      if (entry->protocol == protocol &&
          net_ipv6addr_cmp(IPV6_NETIF_IP_ADDR(netif), entry->external_ip) &&
          net_ipv6addr_cmp(entry->local_ip, local_ip) &&
          entry->local_port == local_port
#ifdef CONFIG_NET_NAT66_SYMMETRIC
          && net_ipv6addr_cmp(entry->peer_ip, peer_ip) &&
          entry->peer_port == peer_port
#endif
          )
        {
          ipv6_nat_entry_refresh(entry);
          return entry;
        }
    }

  if (!try_create)
    {
      return NULL;
    }

  /* Failed to find the entry, create one. */

  /* Capacity check: if we are near capacity, try bounded eviction to free
   * a slot. We keep a small reserve to protect critical flows.
   * Caller holds nat_lock().
   */
  if (g_nat_bitmap.uesd_buf + 1 + g_nat66_ctx.static_max > g_nat66_ctx.max)
    {
      uint32_t evicted = ipv6_nat_try_bounded_evict(1, CONFIG_NET_NAT_EVICT_SCAN_BUCKETS);
      io_printf("ipv6_nat_try_bounded_evict: %d\n", evicted);

      if (evicted <= 0 && g_nat_bitmap.uesd_buf + 1 + g_nat66_ctx.static_max > g_nat66_ctx.max)
        {
          io_printf("WARNING: NAT66 entries exhausted, rejecting new mapping\n");
          g_nat66_ctx.rejected++;
          return NULL;
        }
    }

  // ninfo("INFO: Failed to find IPv6 outbound NAT entry for proto=%" PRIu8
  //       ", local=[%04x:%04x:%04x:%04x:%04x:%04x:%04x:%04x]:%" PRIu16
  //       ", try create one.\n",
  //       protocol, local_ip[0], local_ip[1], local_ip[2], local_ip[3],
  //       local_ip[4], local_ip[5], local_ip[6], local_ip[7], local_port);

  net_ipv6addr_copy(external_ip, IPV6_NETIF_IP_ADDR(netif));
  if (!nat_port_select(netif, PF_INET6, protocol,
                       (uintptr_t)external_ip, local_port, &external_port))
    {
      io_printf("WARNING: Failed to find an available port!\n");
      return NULL;
    }

  return ipv6_nat_entry_create(protocol, external_ip, external_port,
                               local_ip, local_port, peer_ip, peer_port);
}

#endif
#endif /* LWIP_IPV6 */
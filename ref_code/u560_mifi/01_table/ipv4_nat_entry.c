/***************************************************************************
@(#)Copyright(C)2026,BlueWave Technology Co,. LTD.
File name   : ipv4_nat_entry.c
Description : IPv4 NAT mapping table management.
History:
***************************************************************************/

/****************************************************************************
 * Included Files
 ****************************************************************************/

#include "hashtable.h"
#include "nat.h"
#include "nat_firewall.h"
#include "nat_bitmap.h"
#include "FreeRTOS.h"
#include "task.h"

#if defined(CONFIG_NET_NAT) && defined(CONFIG_NET_NAT_HASH)

/****************************************************************************
 * Private Data
 ****************************************************************************/

static DECLARE_HASHTABLE(g_nat_inbound, CONFIG_NET_NAT_HASH_BITS);
static DECLARE_HASHTABLE(g_nat_outbound, CONFIG_NET_NAT_HASH_BITS);

/* Group NAT runtime state & statistics in a single context structure to
 * simplify debugging and future extension. Access to this context is
 * protected by the existing NAT lock (callers must hold nat_lock()).
 */
struct nat44_ctx_s
{
  uint32_t used;         /* current used entries */
  uint32_t max;          /* configured max entries */
  uint32_t static_max;   /* max static entries */
  uint32_t static_count; /* current static entries */
  uint32_t last_scan;    /* last scan bucket index (spread start) */

  /* runtime statistics */
  uint32_t evicted;      /* total evicted entries */
  uint32_t rejected;     /* total rejected creates when full */
  uint32_t reclaim_runs; /* reclaim invocation count */
  uint32_t alloc_attempts; /* total create attempts */
};

static struct nat44_ctx_s g_nat44_ctx =
  {
    .used = 0,
    .max = MAX_ENTRY_NUM,
    .static_max = NAT_STATIC_ENTRY_MAX,
    .static_count = 0,
    .last_scan = 0,
    .evicted = 0,
    .rejected = 0,
    .reclaim_runs = 0,
    .alloc_attempts = 0,
  };

/****************************************************************************
 * Private Functions
 ****************************************************************************/

static void ipv4_nat_fast_entry_copy(const ipv4_nat_entry_t *entry,
                                     ipv4_nat_fast_entry_t *fast_entry)
{
  fast_entry->protocol = entry->protocol;
  fast_entry->local_ip = entry->local_ip;
  fast_entry->external_ip = entry->external_ip;
  fast_entry->local_port = entry->local_port;
  fast_entry->external_port = entry->external_port;
  fast_entry->expire_time = entry->expire_time;
#ifdef CONFIG_NET_NAT44_SYMMETRIC
  fast_entry->peer_ip = entry->peer_ip;
  fast_entry->peer_port = entry->peer_port;
#else
  fast_entry->peer_ip = 0;
  fast_entry->peer_port = 0;
#endif
}

/****************************************************************************
 * Name: ipv4_nat_inbound_key
 *
 * Description:
 *   Create an inbound hash key for NAT.
 *
 ****************************************************************************/

static inline uint32_t ipv4_nat_inbound_key(in_addr_t external_ip,
                                            uint16_t external_port,
                                            uint8_t protocol)
{
  return PP_HTONL(external_ip) ^ /* external ip may different in higher bits. */
         ((uint32_t)protocol << 16) ^ external_port;
}

/****************************************************************************
 * Name: ipv4_nat_outbound_key
 *
 * Description:
 *   Create an outbound hash key for NAT.
 *
 ****************************************************************************/

static inline uint32_t ipv4_nat_outbound_key(in_addr_t local_ip,
                                             uint16_t local_port,
                                             uint8_t protocol)
{
  return PP_HTONL(local_ip) ^ /* PP_HTONL makes sure difference is in lower bits. */
         ((uint32_t)protocol << 8) ^ ((uint32_t)local_port << 16);
}

static const char *ipv4_nat_inbound_miss_reason(uint32_t expired_count,
                                                uint32_t mismatch_count,
                                                uint32_t bucket_count)
{
  if (bucket_count == 0)
    {
      return "empty_bucket";
    }

  if (expired_count != 0 && mismatch_count != 0)
    {
      return "expired_and_mismatch";
    }

  if (expired_count != 0)
    {
      return "expired";
    }

  return "mismatch";
}

/* Inbound miss counters are local to the hash bucket selected for this packet:
 * bucket_count is the number of entries visited in that bucket chain,
 * expired_count is the number of visited entries deleted as expired, and
 * mismatch_count is the number of live visited entries that failed exact match.
 */
static void ipv4_nat_inbound_miss_log(uint8_t protocol,
                                      in_addr_t src_ip,
                                      uint16_t src_port,
                                      uint32_t current_time,
                                      uint32_t bucket_count,
                                      uint32_t expired_count,
                                      uint32_t mismatch_count)
{
#if CONFIG_NET_NAT_INBOUND_MISS_LOG_SEC > 0
  static uint32_t next_log_time = 0;
  static uint32_t suppressed_count = 0;
  const char *reason;

  suppressed_count++;
  if (current_time < next_log_time)
    {
      return;
    }

  reason = ipv4_nat_inbound_miss_reason(expired_count, mismatch_count,
                                        bucket_count);
  io_printf("IPv4 inbound NAT miss: proto=%d src=%u.%u.%u.%u:%u "
            "reason=%s bucket=%d expired=%d mismatch=%d used=%d/%d "
            "suppressed=%d\n",
            protocol,
            (unsigned)(src_ip & 0xFF),
            (unsigned)((src_ip >> 8) & 0xFF),
            (unsigned)((src_ip >> 16) & 0xFF),
            (unsigned)((src_ip >> 24) & 0xFF),
            (unsigned)PP_NTOHS(src_port), reason, bucket_count,
            expired_count, mismatch_count, g_nat_bitmap.uesd_buf,
            g_nat44_ctx.max,
            suppressed_count - 1);

  suppressed_count = 0;
  next_log_time = current_time + CONFIG_NET_NAT_INBOUND_MISS_LOG_SEC;
#endif
}

/****************************************************************************
 * Name: ipv4_nat_entry_refresh
 *
 * Description:
 *   Refresh a NAT entry, update its expiration time.
 *
 * Input Parameters:
 *   entry      - The entry to refresh.
 *
 ****************************************************************************/

static void ipv4_nat_entry_refresh(ipv4_nat_entry_t *entry)
{
  entry->expire_time = nat_expire_time(entry->protocol);
}

static void ipv4_nat_entry_refresh_fast_hit(ipv4_nat_entry_t *entry,
                                            uint32_t current_time)
{
  uint32_t time_left;

  if (entry == NULL)
    {
      return;
    }

  if (entry->expire_time <= current_time)
    {
      ipv4_nat_entry_refresh(entry);
      return;
    }

  time_left = entry->expire_time - current_time;
  if (time_left <= CONFIG_NET_NAT_FAST_REFRESH_GUARD_SEC)
    {
      ipv4_nat_entry_refresh(entry);
    }
}

/****************************************************************************
 * Name: ipv4_nat_entry_create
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
ipv4_nat_entry_t *
ipv4_nat_entry_create(uint8_t protocol,
                      in_addr_t external_ip, uint16_t external_port,
                      in_addr_t local_ip, uint16_t local_port,
                      in_addr_t peer_ip, uint16_t peer_port)
{
  ipv4_nat_entry_t *entry = nat_allocate_block(PF_INET);
  if (entry == NULL)
    {
      io_printf("WARNING: Failed to allocate IPv4 NAT entry, %d\n", sizeof(ipv4_nat_entry_t));
      return NULL;
    }
    else
    {
      g_nat44_ctx.alloc_attempts++;
    }

  entry->protocol      = protocol;
  entry->external_ip   = external_ip;
  entry->external_port = external_port;
  entry->local_ip      = local_ip;
  entry->local_port    = local_port;
  entry->is_static     = false;
#ifdef CONFIG_NAT_ENTRY_PEER_INFO
  entry->peer_ip       = peer_ip;
  entry->peer_port     = peer_port;
  entry->create_time   = TICK2SEC(nat_timer64_get());
#endif

#if BW_NAT_DEBUG
  io_printf("ipv4_nat_entry_create, external_ip:0x%x, local_ip: 0x%x\n", entry->external_ip, entry->local_ip);
#endif

  ipv4_nat_entry_refresh(entry);

  hashtable_add(g_nat_inbound, &entry->hash_inbound,
                ipv4_nat_inbound_key(external_ip, external_port, protocol));
  hashtable_add(g_nat_outbound, &entry->hash_outbound,
                ipv4_nat_outbound_key(local_ip, local_port, protocol));

#ifdef CONFIG_NETLINK_NETFILTER
  netlink_conntrack_notify(IPCTNL_MSG_CT_NEW, PF_INET, entry);
#endif

  return entry;
}

/****************************************************************************
 * Name: ipv4_nat_entry_delete
 *
 * Description:
 *   Delete a NAT entry and remove from entry list.
 *
 * Input Parameters:
 *   entry      - The entry to remove.
 *
 ****************************************************************************/

void ipv4_nat_entry_delete(ipv4_nat_entry_t *entry)
{
  // io_printf("INFO: Removing NAT entry proto=%d, local_ip=0x%x, local_port=%x, external_port=%x\n",
        // entry->protocol, entry->local_ip, entry->local_port,
        // entry->external_port);

  hashtable_delete(g_nat_inbound, &entry->hash_inbound,
                   ipv4_nat_inbound_key(entry->external_ip,
                                        entry->external_port,
                                        entry->protocol));
  hashtable_delete(g_nat_outbound, &entry->hash_outbound,
                   ipv4_nat_outbound_key(entry->local_ip,
                                         entry->local_port,
                                         entry->protocol));

#ifdef CONFIG_NETLINK_NETFILTER
  netlink_conntrack_notify(IPCTNL_MSG_CT_DELETE, PF_INET, entry);
#endif
  
  if (entry->is_static)
    {
      g_nat44_ctx.static_count--;
    }

  /* `nat_free_block` decrements the shared pool counter `g_nat_bitmap.uesd_buf`.
   * Keep per-protocol `used` out of sync to avoid double-counting; capacity
   * checks use the shared `g_nat_bitmap.uesd_buf`.
   */
  //io_printf("[delete]:%d, entry:0x%x,  ", entry_count, entry);
  nat_free_block(entry);
  entry = NULL;

}

void ipv4_nat_entry_flush_all(void)
{
  taskENTER_CRITICAL();
  hashtable_init(g_nat_inbound);
  hashtable_init(g_nat_outbound);
  nat_free_blocks(PF_INET);
  g_nat44_ctx.static_count = 0u;
  taskEXIT_CRITICAL();
}

/****************************************************************************
 * Name: ipv4_nat_static_entry_can_create
 *
 * Description:
 *   Check if a new static NAT entry can be created (within the limit).
 *
 * Returned Value:
 *   true if a static entry can be created; false if limit reached.
 *
 ****************************************************************************/

bool ipv4_nat_static_entry_can_create(void)
{
  return g_nat44_ctx.static_count < g_nat44_ctx.static_max;
}

/****************************************************************************
 * Name: ipv4_nat_static_entry_acquire
 *
 * Description:
 *   Mark that a static NAT entry has been created (increment counter).
 *   Must be called after ipv4_nat_entry_create for static entries.
 *
 ****************************************************************************/

void ipv4_nat_static_entry_acquire(void)
{
  g_nat44_ctx.static_count++;
}

/****************************************************************************
 * Name: ipv4_nat_reclaim_entry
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
static void ipv4_nat_reclaim_entry_cb(ipv4_nat_entry_t *entry,
                                      void *arg)
{
  uint32_t current_time = *(uint32_t *)arg;

  if (!entry->is_static && entry->expire_time <= current_time)
    {
      // io_printf("ipv4_nat_reclaim_entry_cb, expire_time:%d, current_time:%d\n", entry->expire_time, current_time);
      ipv4_nat_entry_delete(entry);
    }
}

void ipv4_nat_reclaim_entry(uint32_t current_time)
{
  static uint32_t next_reclaim_time = CONFIG_NET_NAT_ENTRY_RECLAIM_SEC;

  // io_printf("next_reclaim_time:%d, current_time:%d, delta:%d\n", next_reclaim_time, current_time, next_reclaim_time - current_time);
  if (next_reclaim_time <= current_time)
    {
      // io_printf("INFO: Reclaiming all expired IPV4 NAT entries, next_reclaim_time:%d, current_time:%d\n", next_reclaim_time, current_time);
      ipv4_nat_entry_foreach(ipv4_nat_reclaim_entry_cb, &current_time);
      next_reclaim_time = current_time + CONFIG_NET_NAT_ENTRY_RECLAIM_SEC;
    }
}
#else
#  define ipv4_nat_reclaim_entry(t)
#endif

/****************************************************************************
 * Name: ipv4_nat_entry_clear_cb
 *
 * Description:
 *   Clear an entry related to dev. Called when NAT will be disabled on
 *   any device.
 *
 ****************************************************************************/

static void ipv4_nat_entry_clear_cb(ipv4_nat_entry_t *entry,
                                    void *arg)
{
  struct netif *netif = arg;

  if (net_ipv4addr_cmp(entry->external_ip, IPV4_NETIF_IP_ADDR(netif)))
    {
      io_printf("[clear_cb], entry->external_ip:0x%x - ip_addr:0x%x\n", entry->expire_time, IPV4_NETIF_IP_ADDR(netif));
      ipv4_nat_entry_delete(entry);
    }
}

/****************************************************************************
 * Public Functions
 ****************************************************************************/

/****************************************************************************
 * Name: ipv4_nat_entry_clear
 *
 * Description:
 *   Clear all entries related to dev. Called when NAT will be disabled on
 *   any device.
 *
 * Input Parameters:
 *   dev - The device on which NAT entries will be cleared.
 *
 * Assumptions:
 *   NAT is initialized.
 *
 ****************************************************************************/

void ipv4_nat_entry_clear(struct netif *netif)
{
  ipv4_nat_entry_foreach(ipv4_nat_entry_clear_cb, netif);
}

/****************************************************************************
 * Name: ipv4_nat_entry_foreach
 *
 * Description:
 *   Call the callback function for each NAT entry.
 *
 * Input Parameters:
 *   cb  - The callback function.
 *   arg - The argument to pass to the callback function.
 *
 ****************************************************************************/

void ipv4_nat_entry_foreach(ipv4_nat_entry_cb_t cb, void *arg)
{
  hash_node_t *p;
  hash_node_t *tmp;
  int i;

  hashtable_for_every_safe(g_nat_inbound, p, tmp, i)
    {
      ipv4_nat_entry_t *entry =
        container_of(p, ipv4_nat_entry_t, hash_inbound);
      if(entry)
      {
        cb(entry, arg);
      }
      else
      {
        io_printf("[ipv4_nat_entry_foreach]-empty entry \n");
      }
    }
}

/* Try to evict up to want_count entries by scanning up to scan_buckets
 * buckets in outbound hashtable. Return number evicted.
 * This function assumes nat_lock is held by caller.
 */
static uint32_t ipv4_nat_try_bounded_evict(uint32_t want_count, uint32_t scan_buckets)
{
  hash_node_t *p;
  hash_node_t *tmp;
  uint32_t evicted = 0;
  // int bits = hashtable_bits(g_nat_outbound);
  uint32_t buckets = hashtable_size(g_nat_outbound);
  uint32_t start = g_nat44_ctx.last_scan & (buckets - 1);
  uint32_t bidx = start;
  uint32_t scanned = 0;
  // int current_time = TICK2SEC(clock_systime_ticks());
  uint64_t tick = nat_timer64_get();
  uint32_t current_time = TICK2SEC(tick);

  ipv4_nat_entry_t *fallback = NULL;

  if (buckets <= 0)
    {
      return 0;
    }
  // while (scanned < scan_buckets && evicted < want_count)
  while (scanned < buckets && evicted < want_count)
    {
      /* For each bucket pick the best candidate: the entry with smallest
       * expire_time (earliest to expire). Prefer UDP entries when expire
       * times are similar. This chooses the least valuable (oldest)
       * entry in the bucket for eviction rather than the first seen.
       */
      ipv4_nat_entry_t *best = NULL;
      ipv4_nat_entry_t *best_udp = NULL;

      /* scan bucket to find candidates */
      dq_for_every(&g_nat_outbound[bidx], p)
        {
          ipv4_nat_entry_t *entry =
            container_of(p, ipv4_nat_entry_t, hash_outbound);

          /* Immediate reclaim of expired entries */
          if (!entry->is_static && entry->expire_time <= current_time)
            {
              ipv4_nat_entry_delete(entry);
              evicted++;
              g_nat44_ctx.evicted++;
              break; /* move to next bucket */
            }

          /* Static entries are never evicted */
          if (entry->is_static)
            {
              continue;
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

      /* If we already evicted inside the inner loop, move to next bucket. */
      if (evicted >= want_count)
        {
          break;
        }

      /* Choose candidate: prefer UDP if it expires earlier or at same time,
       * otherwise pick the entry with earliest expire_time.
       */
      ipv4_nat_entry_t *candidate = NULL;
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
              ipv4_nat_entry_delete(candidate);
              evicted++;
              g_nat44_ctx.evicted++;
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
      ipv4_nat_entry_delete(fallback);
      evicted++;
      g_nat44_ctx.evicted++;
    }

  /* advance last scan start to spread next scan */
  g_nat44_ctx.last_scan = bidx;

  /* update used count may have been decreased by deletes above; caller
   * will check g_nat44_used as necessary. Note: ipv4_nat_entry_delete
   * decrements g_nat44_used itself.
   */
  return evicted;
}

/****************************************************************************
 * Name: ipv4_nat_inbound_entry_find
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

ipv4_nat_entry_t *
ipv4_nat_inbound_entry_find(uint8_t protocol, in_addr_t external_ip,
                            uint16_t external_port, in_addr_t peer_ip,
                            uint16_t peer_port, bool refresh)
{
  hash_node_t *p;
  hash_node_t *tmp;
  bool skip_ip = net_ipv4addr_cmp(external_ip, IPADDR_ANY);
#ifdef CONFIG_NET_NAT44_SYMMETRIC
  bool skip_peer = net_ipv4addr_cmp(peer_ip, IPADDR_ANY);
#endif
  // GTime tick;
  // GTime_GetTime(&tick);
  uint64_t tick = nat_timer64_get();
  uint32_t current_time = TICK2SEC(tick);
  // io_printf("inbound current_time: %d\n", current_time);
  uint32_t bucket_count = 0;
  uint32_t expired_count = 0;
  uint32_t mismatch_count = 0;
  // ipv4_nat_reclaim_entry(current_time);

  hashtable_for_every_possible_safe(g_nat_inbound, p, tmp,
                  ipv4_nat_inbound_key(external_ip, external_port, protocol))
    {
      ipv4_nat_entry_t *entry = container_of(p, ipv4_nat_entry_t, hash_inbound);
      bucket_count++;

      /* Remove expired entries. */
      if (!entry->is_static && entry->expire_time <= current_time)
        {
          // io_printf("[inbound], entry->expire_time:%d - current_time:%d\n", entry->expire_time, current_time);
          ipv4_nat_entry_delete(entry);
          expired_count++;
          continue;
        }

      if (entry->protocol == protocol &&
          (skip_ip || net_ipv4addr_cmp(entry->external_ip, external_ip)) &&
          entry->external_port == external_port
#ifdef CONFIG_NET_NAT44_SYMMETRIC
          && (skip_peer || (net_ipv4addr_cmp(entry->peer_ip, peer_ip) &&
                            entry->peer_port == peer_port))
#endif
          )
        {
          if (refresh)
            {
              ipv4_nat_entry_refresh(entry);
            }

          return entry;
        }
        else
        {
           mismatch_count++;
        }
    }

  if (refresh) /* false = a test of whether entry exists, no need to warn */
    {
      uint32_t destination_ip;
      uint16_t destination_port;

      if (nat_firewall_inbound_resolve(protocol, PP_NTOHS(external_port),
                                       &destination_ip,
                                       &destination_port))
        {
          return ipv4_nat_entry_create(protocol, external_ip, external_port,
                                       destination_ip,
                                       PP_HTONS(destination_port),
                                       peer_ip, peer_port);
        }

      ipv4_nat_inbound_miss_log(protocol, peer_ip, peer_port, current_time,
                                bucket_count, expired_count,
                                mismatch_count);
    }

  return NULL;
}

int ipv4_nat_inbound_lookup_fast(uint8_t protocol,
                                 in_addr_t external_ip,
                                 uint16_t external_port,
                                 in_addr_t peer_ip,
                                 uint16_t peer_port,
                                 ipv4_nat_fast_entry_t *fast_entry)
{
  hash_node_t *p;
  bool skip_ip = net_ipv4addr_cmp(external_ip, IPADDR_ANY);
#ifdef CONFIG_NET_NAT44_SYMMETRIC
  bool skip_peer = net_ipv4addr_cmp(peer_ip, IPADDR_ANY);
#endif
  uint32_t current_time = TICK2SEC(nat_timer64_get());
  int found = 0;

  if (fast_entry == NULL)
    {
      return -1;
    }

  taskENTER_CRITICAL();
  hashtable_for_every_possible(g_nat_inbound, p,
                  ipv4_nat_inbound_key(external_ip, external_port, protocol))
    {
      ipv4_nat_entry_t *entry = container_of(p, ipv4_nat_entry_t, hash_inbound);
      if (entry->expire_time <= current_time)
        {
          continue;
        }

      if (entry->protocol == protocol &&
          (skip_ip || net_ipv4addr_cmp(entry->external_ip, external_ip)) &&
          entry->external_port == external_port
#ifdef CONFIG_NET_NAT44_SYMMETRIC
          && (skip_peer || (net_ipv4addr_cmp(entry->peer_ip, peer_ip) &&
                            entry->peer_port == peer_port))
#endif
          )
        {
          ipv4_nat_entry_refresh_fast_hit(entry, current_time);
          ipv4_nat_fast_entry_copy(entry, fast_entry);
          found = 1;
          break;
        }
    }
  taskEXIT_CRITICAL();

  return found ? 0 : -1;
}

/****************************************************************************
 * Name: ipv4_nat_outbound_entry_find
 *
 * Description:
 *   Find the outbound entry in NAT entry list. Create one if corresponding
 *   entry does not exist.
 *
 * Input Parameters:
 *   dev        - The device on which the packet will be sent.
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

ipv4_nat_entry_t *
ipv4_nat_outbound_entry_find(struct netif *netif, uint8_t protocol,
                             in_addr_t local_ip, uint16_t local_port,
                             in_addr_t peer_ip, uint16_t peer_port,
                             bool try_create)
{
  hash_node_t *p;
  hash_node_t *tmp;
  uint16_t external_port;
  // GTime tick;
  // GTime_GetTime(&tick);
  uint64_t tick = nat_timer64_get();
  uint32_t current_time = TICK2SEC(tick);
  // io_printf("outbound current_time: %d\n", current_time);
  // ipv4_nat_reclaim_entry(current_time);

  hashtable_for_every_possible_safe(g_nat_outbound, p, tmp,
                      ipv4_nat_outbound_key(local_ip, local_port, protocol))
    {
      ipv4_nat_entry_t *entry =
        container_of(p, ipv4_nat_entry_t, hash_outbound);

      /* Remove expired entries. */

      if (!entry->is_static && entry->expire_time <= current_time)
        {
          // io_printf("[outbound-delete], entry->expire_time:%d - current_time:%d\n", entry->expire_time, current_time);
          ipv4_nat_entry_delete(entry);
          continue;
        }

      if (entry->protocol == protocol &&
          net_ipv4addr_cmp(entry->external_ip, IPV4_NETIF_IP_ADDR(netif)) &&
          net_ipv4addr_cmp(entry->local_ip, local_ip) &&
          entry->local_port == local_port
#ifdef CONFIG_NET_NAT44_SYMMETRIC
          && net_ipv4addr_cmp(entry->peer_ip, peer_ip) &&
          entry->peer_port == peer_port
#endif
          )
        {
          ipv4_nat_entry_refresh(entry);

          return entry;
        }
    }

  if (!try_create)
    {
      return NULL;
    }

  /* Failed to find the entry, create one. */

  // ninfo("INFO: Failed to find IPv4 outbound NAT entry for "
  //       "proto=%" PRIu8 ", local=%" PRIx32 ":%" PRIu16 ", try create one.\n",
  //       protocol, local_ip, local_port);

   /* Capacity check: if we are near capacity, try bounded eviction to free
   * a slot. We keep a small reserve to protect critical flows.
   * Caller holds nat_lock().
   */
  if (g_nat_bitmap.uesd_buf + 1 + g_nat44_ctx.static_max > g_nat44_ctx.max)
    {
      uint32_t evicted = ipv4_nat_try_bounded_evict(1, CONFIG_NET_NAT_EVICT_SCAN_BUCKETS);
      io_printf("ipv4_nat_try_bounded_evict: %d\n", evicted);

      if (evicted <= 0 && g_nat_bitmap.uesd_buf + 1 + g_nat44_ctx.static_max > g_nat44_ctx.max)
        {
          io_printf("WARNING: NAT entries exhausted, rejecting new mapping\n");
          g_nat44_ctx.rejected++;
          return NULL;
        }
    }

  //external_port = nat_port_select(netif, PF_INET, protocol,netif->ip_addr, local_port, &external_port);
  if (!nat_port_select(netif, PF_INET, protocol, IPV4_NETIF_IP_ADDR(netif), local_port, &external_port))
    {
      io_printf("WARNING: Failed to find an available port! protocol:%d ext_ip:0x%x, local_port:0x%x ,local_ip:0x%x\n",protocol,IPV4_NETIF_IP_ADDR(netif),local_port,local_ip);
      return NULL;
    }

  return ipv4_nat_entry_create(protocol, IPV4_NETIF_IP_ADDR(netif), external_port,
                               local_ip, local_port, peer_ip, peer_port);
}

int ipv4_nat_outbound_lookup_fast(struct netif *netif,
                                  uint8_t protocol,
                                  in_addr_t local_ip,
                                  uint16_t local_port,
                                  in_addr_t peer_ip,
                                  uint16_t peer_port,
                                  ipv4_nat_fast_entry_t *fast_entry)
{
  hash_node_t *p;
  uint32_t current_time = TICK2SEC(nat_timer64_get());
  int found = 0;

  if ((netif == NULL) || (fast_entry == NULL))
    {
      return -1;
    }

  taskENTER_CRITICAL();
  hashtable_for_every_possible(g_nat_outbound, p,
                      ipv4_nat_outbound_key(local_ip, local_port, protocol))
    {
      ipv4_nat_entry_t *entry =
        container_of(p, ipv4_nat_entry_t, hash_outbound);

      if (entry->expire_time <= current_time)
        {
          continue;
        }

      if (entry->protocol == protocol &&
          net_ipv4addr_cmp(entry->external_ip, IPV4_NETIF_IP_ADDR(netif)) &&
          net_ipv4addr_cmp(entry->local_ip, local_ip) &&
          entry->local_port == local_port
#ifdef CONFIG_NET_NAT44_SYMMETRIC
          && net_ipv4addr_cmp(entry->peer_ip, peer_ip) &&
          entry->peer_port == peer_port
#endif
          )
        {
          ipv4_nat_entry_refresh_fast_hit(entry, current_time);
          ipv4_nat_fast_entry_copy(entry, fast_entry);
          found = 1;
          break;
        }
    }
  taskEXIT_CRITICAL();

  return found ? 0 : -1;
}

#endif

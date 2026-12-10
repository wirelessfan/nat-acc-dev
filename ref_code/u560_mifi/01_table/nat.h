/***************************************************************************
@(#)Copyright(C)2026,BlueWave Technology Co,. LTD.
File name   : nat.h
Description : Network address translation for lwIP.
History:
***************************************************************************/

#ifndef NAT_H
#define NAT_H

/****************************************************************************
 * Included Files
 ****************************************************************************/

#include <stdbool.h>
#include <string.h>
#include "hashtable.h"
#include "lwip/netif.h"
#include "lwip/prot/ip.h"
#include "lwip/prot/tcp.h"
#include "lwip/prot/icmp.h"
#include "lwip/sockets.h"
#include "rtc.h"

#if LWIP_IPV6
#include "lwip/prot/icmp6.h"
#include "ip6.h"
#endif

#if defined(CONFIG_NET_NAT)

#define CONFIG_NET_NAT_HASH_BITS             10    // 2^10
#define CONFIG_NET_NAT_EVICT_SCAN_BUCKETS    64
#define CONFIG_NET_NAT_EVICT_NEAR_EXPIRE_SEC 10

#define CONFIG_NET_NAT_TCP_EXPIRE_SEC      (120)  // 3min
#define CONFIG_NET_NAT_UDP_EXPIRE_SEC      (120)  // 5~10min
#define CONFIG_NET_NAT_ICMP_EXPIRE_SEC     (120)  // 5~10min
#define CONFIG_NET_NAT_ICMPv6_EXPIRE_SEC   (120)  // 5~10min
#define CONFIG_NET_NAT_TCP_FIN_EXPIRE_SEC  (30)   // TCP FIN/RST early expiry
#define CONFIG_NET_NAT_FAST_REFRESH_GUARD_SEC (30)

#define CONFIG_NAT_ENTRY_PEER_INFO

#define CONFIG_NET_NAT_ENTRY_RECLAIM_SEC   (60)
#define CONFIG_NET_NAT_INBOUND_MISS_LOG_SEC (60)

#define CONFIG_NET_DEFAULT_MAX_PORT      (65535)
#define CONFIG_NET_DEFAULT_MIN_PORT      (49152)

#define NUM_NAT_ENTRY                       3

#if LWIP_IPV6
#define IPV4_NETIF_IP_ADDR(netif)                ((netif)->ip_addr.u_addr.ip4.addr)
#define IPV6_NETIF_IP_ADDR(netif)                ((netif)->ip6_addr[0].u_addr.ip6.addr)
#else
#define IPV4_NETIF_IP_ADDR(netif)                ((netif)->ip_addr.addr)
#endif

typedef uint32_t in_addr_t;

#define net_ipv4addr_copy(dest, src) \
   do \
     { \
       (dest) = (in_addr_t)(src); \
     } \
   while (0)
#define net_ipv4addr_hdrcopy(dest, src) \
   ((void)memcpy((dest), (src), sizeof(in_addr_t)))

// litte endian
#define net_ip4addr_conv32(addr) \
    (((in_addr_t)((uint16_t *)addr)[1] << 16) | \
     (in_addr_t)((uint16_t *)addr)[0])

#define net_ipv4addr_cmp(addr1, addr2)         ((uint32_t)addr1 == (uint32_t)addr2)
#define net_ipv4addr_hdrcmp(addr1, addr2)      net_ipv4addr_cmp(net_ip4addr_conv32(addr1), (addr2))

#if LWIP_IPV6
typedef uint16_t net_ipv6addr_t[8];
extern const net_ipv6addr_t g_ipv6_unspecaddr;

#define net_ipv6addr_cmp(addr1, addr2)         (memcmp(addr1, addr2, 16) == 0)
#define net_ipv6addr_hdrcmp(addr1, addr2)      net_ipv6addr_cmp(addr1, addr2)

#define net_ipv6addr_copy(dest,src)          memcpy(dest, src, sizeof(net_ipv6addr_t))
#define net_ipv6addr_hdrcopy(dest,src)       net_ipv6addr_copy(dest, src)

/* Size of the extension header */
#define EXTHDR_LEN(hdrlen)     ((hdrlen + 1) << 3)

#endif

#define IFF_IS_NAT(f)         (((f) & (NETIF_FLAG_NAT)) != 0)
#define netif_set_nat(netif)      do { ((netif)->flags) |= (NETIF_FLAG_NAT); } while (0)
#define netif_has_nat(netif) (((netif)->flags & (NETIF_FLAG_NAT)) ? (u8_t)1 : (u8_t)0)

#define container_of(ptr, type, member) ((type *)((char *)ptr - offsetof(type,member)))

/* Adjust checksums in headers. */
#define chksum_adjust(chksum,optr,nptr,len) \
  net_chksum_adjust((uint16_t *)(chksum), (uint16_t *)(optr), len, \
                    (uint16_t *)(nptr), len)

/* Getting IP & Port to manipulate from L3/L4 header. */
#define MANIP_IPADDR(iphdr,manip_type) \
  ((manip_type) == NAT_MANIP_SRC ? (iphdr)->srcipaddr : (iphdr)->destipaddr)

#define MANIP_PORT(l4hdr,manip_type) \
  ((manip_type) == NAT_MANIP_SRC ? &(l4hdr)->srcport : &(l4hdr)->destport)

#define PEER_IPADDR(iphdr,manip_type) \
  ((manip_type) != NAT_MANIP_SRC ? (iphdr)->srcipaddr : (iphdr)->destipaddr)

#define PEER_PORT(l4hdr,manip_type) \
  ((manip_type) != NAT_MANIP_SRC ? &(l4hdr)->srcport : &(l4hdr)->destport)

#define TCP_HDRLEN     20
#define UDP_HDRLEN     8
#define ICMP_HDRLEN    8

#define IPv4_HLMASK     0x0f  /* Isolates headler length in VHL field */

/* Use GTime */
/*
#define TICK_PER_SEC   (10000000)  // 10^7
#define div_const_roundnearest(n, base) (((n) + ((base) / 2)) / (base))
// #define TICK2SEC(tick)        div_const_roundnearest(tick, TICK_PER_SEC)
#define TICK2SEC(tick)        (tick >> 23)  // 2^23 与 10^7 最接近 10^7 / 2^23 ≈ 1.192, 即设定时间是实际时间的1.192倍
*/

/* Use RTC */
#define CNT_PER_SEC   (32768)   // 2^15
#define CNT_SEC_MAX   (131071)  // 0XFFFFFFFF / 32768
#define div_const_roundnearest(n, base) (((n) + ((base) / 2)) / (base))
// #define TICK2SEC(tick)        div_const_roundnearest(tick, TICK_PER_SEC)
#define TICK2SEC(tick)        (tick >> 15)  // 2^15

/****************************************************************************
 * Public Types
 ****************************************************************************/
struct ipv4_hdr_s
{
  uint8_t  vhl;              /*  8-bit Version (4) and header length (5 or 6) */
  uint8_t  tos;              /*  8-bit Type of service (e.g., 6=TCP) */
  uint8_t  len[2];           /* 16-bit Total length */
  uint8_t  ipid[2];          /* 16-bit Identification */
  uint8_t  ipoffset[2];      /* 16-bit IP flags + fragment offset */
  uint8_t  ttl;              /*  8-bit Time to Live */
  uint8_t  proto;            /*  8-bit Protocol */
  uint16_t ipchksum;         /* 16-bit Header checksum */
  uint16_t srcipaddr[2];     /* 32-bit Source IP address */
  uint16_t destipaddr[2];    /* 32-bit Destination IP address */
};

/* TCP header */
struct tcp_hdr_s
{
  uint16_t srcport;
  uint16_t destport;
  uint8_t  seqno[4];
  uint8_t  ackno[4];
  uint8_t  tcpoffset;
  uint8_t  flags;
  uint8_t  wnd[2];
  uint16_t tcpchksum;
  uint8_t  urgp[2];
  uint8_t  optdata[0];
};

/* The UDP header */
struct udp_hdr_s
{
  uint16_t srcport;
  uint16_t destport;
  uint16_t udplen;
  uint16_t udpchksum;
};

/* ICMP header */
struct icmp_hdr_s
{
  uint8_t  type;            /* Defines the format of the ICMP message */
  uint8_t  icode;           /* Further qualifies the ICMP message */
  uint16_t icmpchksum;      /* Checksum of ICMP header and data */

  /* All ICMP packets have an 8-byte header and variable-sized data section.
   * The first 4 bytes of the header have fixed format, while the last
   * 4 bytes depend on the type/code of that ICMP packet.
   */

  /* ICMP_ECHO_REQUEST and ICMP_ECHO_REPLY data */

  union
    {
      struct
        {
          uint16_t id;      /* Used to match requests with replies */
          uint16_t seqno;   /* "  " "" "   " "      " "  " "     " */
        };

      uint16_t data[2];
    };
};

struct ipv4_nat_entry
{

#ifdef CONFIG_NET_NAT_HASH
  hash_node_t hash_inbound;
  hash_node_t hash_outbound;

  /*  Local Network                             External Network
   *                |----------------|
   *   <local IP,   |                | <external IP,             <peer IP,
   *     -----------|                |-----------------------------
   *    local port> |                |  external port>            peer port>
   *                |----------------|
   *
   * Full cone NAT only need to save local ip:port and external ip:port.
   * Symmetric NAT need to save peer ip:port as well.
   * For ICMP, save id in port field.
   */
  uint8_t    protocol;       /* L4 protocol (TCP, UDP etc). */
#endif
  in_addr_t  local_ip;       /* IP address of the local (private) host. */
  in_addr_t  external_ip;    /* External IP address. */
  uint16_t   local_port;     /* Port of the local (private) host. */
  uint16_t   external_port;  /* The external port of local (private) host. */
#ifdef CONFIG_NAT_ENTRY_PEER_INFO
  in_addr_t  peer_ip;        /* Peer (destination) IP address. */
  uint16_t   peer_port;      /* Peer (destination) port. */
  uint32_t   create_time;    /* Absolute timestamp when entry was created. */
#endif
  uint32_t   expire_time;    /* The expiration time of this entry. */
  bool       is_static;      /* Static entry, never expires. */

};

typedef struct ipv4_nat_entry ipv4_nat_entry_t;

typedef void (*ipv4_nat_entry_cb_t)(ipv4_nat_entry_t *entry, void *arg);

typedef struct ipv4_nat_fast_entry
{
  uint8_t protocol;
  in_addr_t local_ip;
  in_addr_t external_ip;
  in_addr_t peer_ip;
  uint16_t local_port;
  uint16_t external_port;
  uint16_t peer_port;
  uint32_t expire_time;
} ipv4_nat_fast_entry_t;

#if LWIP_IPV6
struct ipv6_hdr_s
{
  uint8_t  vtc;              /* Bits 0-3: version, bits 4-7: traffic class (MS) */
  uint8_t  tcf;              /* Bits 0-3: traffic class (LS), 4-bits: flow label (MS) */
  uint16_t flow;             /* 16-bit flow label (LS) */
  uint8_t  len[2];           /* 16-bit Payload length */
  uint8_t  proto;            /*  8-bit Next header (same as IPv4 protocol field) */
  uint8_t  ttl;              /*  8-bit Hop limit (like IPv4 TTL field) */
  net_ipv6addr_t srcipaddr;  /* 128-bit Source address */
  net_ipv6addr_t destipaddr; /* 128-bit Destination address */
};

/* "Generic" extension option header.  Actual size is a multiple of 8 bytes */
struct ipv6_extension_s
{
  uint8_t  nxthdr;      /* Next header */
  uint8_t  len;         /* Extension header length */
  uint8_t  pad[6];      /* Pad to a multiple of 8 bytes */
};



struct ipv6_extension_fragment_s
{
  uint8_t  nxthdr;          /* Next header */
  uint8_t  reserved;        /* reserved */
  uint16_t ipoffset;        /* 16-bit IP flags + fragment offset */ 
  uint32_t identification;  /* identification */  
};


/* The ICMPv6 header */
struct icmpv6_hdr_s
{
  uint8_t  type;             /* Defines the format of the ICMP message */
  uint8_t  code;             /* Further qualifies the ICMP messages */
  uint16_t chksum;           /* Checksum of ICMP header and data */

  /* Data following the ICMP header contains the data specific to the
   * message type indicated by the Type and Code fields.
   */
  uint16_t data[2];
};

struct ipv6_nat_entry
{
#ifdef CONFIG_NET_NAT_HASH
  hash_node_t    hash_inbound;
  hash_node_t    hash_outbound;
  uint8_t        protocol;      /* L4 protocol (TCP, UDP etc). */
#endif

  net_ipv6addr_t local_ip;      /* IP address of the local host. */
  net_ipv6addr_t external_ip;   /* External IP address. */

  uint16_t       local_port;    /* Port of the local host. */
  uint16_t       external_port; /* The external port of local host. */

  uint32_t        expire_time;   /* The expiration time of this entry. */
};

typedef struct ipv6_nat_entry ipv6_nat_entry_t;

typedef void (*ipv6_nat_entry_cb_t)(ipv6_nat_entry_t *entry, void *arg);
#endif

/* NAT IP/Port manipulate type, to indicate whether to manipulate source or
 * destination IP/Port in a packet.
 */

enum nat_manip_type_e
{
  NAT_MANIP_SRC,
  NAT_MANIP_DST,
  NAT_MANIP_TEST
};

/****************************************************************************
 * Public Function Prototypes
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

int nat_enable(struct netif *netif);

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

int nat_disable(struct netif *netif);

/****************************************************************************
 * Name: nat_set_iperf_test_mode
 *
 * Description:
 *   Enable or disable the temporary iperf test fallback path used by IPv4
 *   inbound NAT miss handling.
 *
 * Input Parameters:
 *   enabled - true to enable the test fallback path; false to disable it.
 *
 ****************************************************************************/

void nat_set_iperf_test_mode(bool enabled);

/****************************************************************************
 * Name: nat_get_iperf_test_mode
 *
 * Description:
 *   Query whether the temporary iperf test fallback path is enabled.
 *
 * Returned Value:
 *   true if enabled; otherwise false.
 *
 ****************************************************************************/

bool nat_get_iperf_test_mode(void);

/****************************************************************************
 * Name: ipv4/ipv6_nat_inbound
 *
 * Description:
 *   Check if a received packet belongs to a NAT entry. If so, translate it.
 *
 * Input Parameters:
 *   dev       - The device on which the packet is received.
 *   ipv4/ipv6 - Points to the IP header with dev->d_buf.
 *
 ****************************************************************************/

int ipv4_nat_inbound(struct netif *netif,
                     struct ipv4_hdr_s *ipv4,
                     enum   nat_manip_type_e manip_type);
#if LWIP_IPV6
int ipv6_nat_inbound(struct netif *netif,
                      struct ipv6_hdr_s *ipv6);
#endif

/****************************************************************************
 * Name: ipv4/ipv6_nat_outbound
 *
 * Description:
 *   Check if we want to perform NAT with this outbound packet before sending
 *   it. If so, translate it.
 *
 * Input Parameters:
 *   dev        - The device on which the packet will be sent.
 *   ipv4/ipv6  - Points to the IP header to be filled into dev->d_buf later.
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
                      enum nat_manip_type_e manip_type);
#if LWIP_IPV6
int ipv6_nat_outbound(struct netif *netif,
                      struct ipv6_hdr_s *ipv6,
                      enum nat_manip_type_e manip_type);
#endif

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
                    uintptr_t ip, uint16_t port);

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
 *   external_port -The External port number
 * Returned Value:
 *   true on success; false on failure
 *
 ****************************************************************************/

uint16_t nat_port_select(struct netif *netif,
                         uint8_t domain, uint8_t protocol,
                         uintptr_t external_ip, uint16_t local_port, uint16_t* external_port);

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

uint32_t nat_expire_time(uint8_t protocol);

/****************************************************************************
 * Name: ipv4/ipv6_nat_entry_foreach
 *
 * Description:
 *   Call the callback function for each NAT entry.
 *
 * Input Parameters:
 *   cb  - The callback function.
 *   arg - The argument to pass to the callback function.
 *
 ****************************************************************************/

void ipv4_nat_entry_foreach(ipv4_nat_entry_cb_t cb, void *arg);

#if LWIP_IPV6
void ipv6_nat_entry_foreach(ipv6_nat_entry_cb_t cb, void *arg);
#endif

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
                      in_addr_t peer_ip, uint16_t peer_port);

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

void ipv4_nat_entry_delete(ipv4_nat_entry_t *entry);

void ipv4_nat_entry_flush_all(void);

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

bool ipv4_nat_static_entry_can_create(void);

/****************************************************************************
 * Name: ipv4_nat_static_entry_acquire
 *
 * Description:
 *   Mark that a static NAT entry has been created (increment counter).
 *   Must be called after ipv4_nat_entry_create for static entries.
 *
 ****************************************************************************/

void ipv4_nat_static_entry_acquire(void);

/****************************************************************************
 * Name: ipv4/ipv6_nat_entry_clear
 *
 * Description:
 *   Clear all entries related to dev. Called when NAT will be disabled on
 *   any device.
 *
 * Input Parameters:
 *   dev        - The device on which NAT entries will be cleared.
 *
 * Assumptions:
 *   NAT is initialized.
 *
 ****************************************************************************/

void ipv4_nat_entry_clear(struct netif *netif);
#if LWIP_IPV6
void ipv6_nat_entry_clear(struct netif *netif);
#endif

/****************************************************************************
 * Name: ipv4/ipv6_nat_inbound_entry_find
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
                            uint16_t peer_port, bool refresh);

int ipv4_nat_inbound_lookup_fast(uint8_t protocol,
                                 in_addr_t external_ip,
                                 uint16_t external_port,
                                 in_addr_t peer_ip,
                                 uint16_t peer_port,
                                 ipv4_nat_fast_entry_t *fast_entry);

#if LWIP_IPV6
ipv6_nat_entry_t *
ipv6_nat_entry_create(uint8_t protocol, const net_ipv6addr_t external_ip,
                      uint16_t external_port, const net_ipv6addr_t local_ip,
                      uint16_t local_port, const net_ipv6addr_t peer_ip,
                      uint16_t peer_port);

ipv6_nat_entry_t *
ipv6_nat_inbound_entry_find(uint8_t protocol,
                            const net_ipv6addr_t external_ip,
                            uint16_t external_port,
                            const net_ipv6addr_t peer_ip,
                            uint16_t peer_port, bool refresh);
#endif

/****************************************************************************
 * Name: ipv4/ipv6_nat_outbound_entry_find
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
                             bool try_create);

int ipv4_nat_outbound_lookup_fast(struct netif *netif,
                                  uint8_t protocol,
                                  in_addr_t local_ip,
                                  uint16_t local_port,
                                  in_addr_t peer_ip,
                                  uint16_t peer_port,
                                  ipv4_nat_fast_entry_t *fast_entry);

#if LWIP_IPV6
ipv6_nat_entry_t *
ipv6_nat_outbound_entry_find(struct netif *netif, uint8_t protocol,
                             net_ipv6addr_t local_ip,
                             uint16_t local_port,
                             net_ipv6addr_t peer_ip,
                             uint16_t peer_port, bool try_create);
#endif

#ifdef CONFIG_NET_NAT_HASH
void ipv4_nat_reclaim_entry(uint32_t current_time);
#if LWIP_IPV6
void ipv6_nat_reclaim_entry(uint32_t current_time);
#endif
#endif

#if LWIP_IPV6
void *net_ipv6_payload(struct ipv6_hdr_s *ipv6, uint8_t *proto);
#endif

uint64_t nat_timer64_get(void);

void nat_idle_hook(void *arg);

#endif /* CONFIG_NET_NAT */
#endif /* __NET_NAT_NAT_H */

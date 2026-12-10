/**
 * @file lwip_nat.h
 * @brief lwIP NAT integration layer
 *
 * Adaptation layer between lwIP and the NAT implementation.
 * Provides a clean interface for IP forwarding with NAT translation.
 */

#ifndef LWIP_NAT_H
#define LWIP_NAT_H

#include "lwip/opt.h"
#include <stdint.h>
#include <stdbool.h>

#include "lwip/ip_addr.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/ip4.h"
#include "lwip/ip6.h"
#include "lwip/tcp.h"
#include "lwip/udp.h"

struct ipv4_hdr_s;

void ipv4_nat_debug_print(struct pbuf *p);

err_t ip4_nat_forward(struct pbuf *p, struct ipv4_hdr_s *iphdr, struct netif *inp, struct netif *outp);
err_t ip4_nat_recv(struct netif *inp, struct pbuf *p, struct ipv4_hdr_s *iphdr);

#endif
/***************************************************************************
@(#)Copyright(C)2026,BlueWave Technology Co,. LTD.
File name   : nat_firewall.h
Description : NAT firewall configuration and packet filtering.
History:
***************************************************************************/

#ifndef NAT_FIREWALL_H
#define NAT_FIREWALL_H

#include <stdint.h>

#define NAT_FIREWALL_CFG_MAGIC        0x46574E54u
#define NAT_FIREWALL_CFG_VERSION      1u
#define NAT_FIREWALL_RULE_MAX         10u
#define NAT_FIREWALL_COMMENT_LEN      32u

#define NAT_FIREWALL_PROTO_ANY        0u
#define NAT_FIREWALL_PROTO_TCP        6u
#define NAT_FIREWALL_PROTO_UDP        17u
#define NAT_FIREWALL_PROTO_TCP_UDP    255u

#define NAT_FIREWALL_ACTION_ALLOW     0u
#define NAT_FIREWALL_ACTION_DROP      1u

#define NAT_FIREWALL_DIR_INBOUND      0u
#define NAT_FIREWALL_DIR_OUTBOUND     1u

typedef struct
{
  uint8_t mac[6];
  uint8_t protocol;
  uint8_t action;
  uint32_t source_ip;
  uint32_t destination_ip;
  uint16_t source_port_start;
  uint16_t source_port_end;
  uint16_t destination_port_start;
  uint16_t destination_port_end;
  char comment[NAT_FIREWALL_COMMENT_LEN];
} nat_firewall_filter_rule_t;

typedef struct
{
  uint32_t destination_ip;
  uint16_t external_port;
  uint16_t destination_port;
  uint8_t protocol;
  uint8_t reserved[3];
  char comment[NAT_FIREWALL_COMMENT_LEN];
} nat_firewall_mapping_rule_t;

typedef struct
{
  uint32_t destination_ip;
  uint16_t port_start;
  uint16_t port_end;
  uint8_t protocol;
  uint8_t reserved[3];
  char comment[NAT_FIREWALL_COMMENT_LEN];
} nat_firewall_forward_rule_t;

typedef struct
{
  uint32_t magic;
  uint16_t version;
  uint8_t filter_enabled;
  uint8_t filter_default_action;
  uint8_t filter_count;
  uint8_t mapping_enabled;
  uint8_t mapping_count;
  uint8_t forward_enabled;
  uint8_t forward_count;
  uint8_t dmz_enabled;
  uint8_t reserved[2];
  uint32_t dmz_ip;
  nat_firewall_filter_rule_t filter_rules[NAT_FIREWALL_RULE_MAX];
  nat_firewall_mapping_rule_t mapping_rules[NAT_FIREWALL_RULE_MAX];
  nat_firewall_forward_rule_t forward_rules[NAT_FIREWALL_RULE_MAX];
} nat_firewall_config_t;

void nat_firewall_config_defaults(nat_firewall_config_t *config);
int nat_firewall_config_validate(const nat_firewall_config_t *config);
int nat_firewall_translation_changed(const nat_firewall_config_t *left,
                                     const nat_firewall_config_t *right);
/* The caller must validate config before applying it. */
int nat_firewall_config_apply(const nat_firewall_config_t *config);
void nat_firewall_config_get(nat_firewall_config_t *config);
int nat_firewall_filter_enabled(void);

int nat_firewall_packet_allowed(uint8_t direction,
                                uint8_t protocol,
                                uint32_t source_ip,
                                uint16_t source_port,
                                uint32_t destination_ip,
                                uint16_t destination_port);

int nat_firewall_inbound_resolve(uint8_t protocol,
                                 uint16_t external_port,
                                 uint32_t *destination_ip,
                                 uint16_t *destination_port);

int nat_firewall_external_port_reserved(uint8_t protocol,
                                        uint16_t external_port);

int nat_firewall_mac_resolve(uint32_t local_ip, uint8_t mac[6]);

#endif /* NAT_FIREWALL_H */

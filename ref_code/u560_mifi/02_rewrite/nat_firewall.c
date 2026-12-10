/***************************************************************************
@(#)Copyright(C)2026,BlueWave Technology Co,. LTD.
File name   : nat_firewall.c
Description : NAT firewall configuration and packet filtering.
History:
***************************************************************************/

#include "nat_firewall.h"
#include "nat.h"

#include "FreeRTOS.h"
#include "task.h"

#include "lwip/opt.h"
#include "lwip/udp.h"
#include "lwip/priv/tcp_priv.h"

#include <string.h>

extern int io_printf(const char *fmt, ...);

static nat_firewall_config_t g_nat_firewall_config =
{
  .magic = NAT_FIREWALL_CFG_MAGIC,
  .version = NAT_FIREWALL_CFG_VERSION,
  .filter_default_action = NAT_FIREWALL_ACTION_ALLOW
};

static int nat_firewall_protocol_valid(uint8_t protocol, int allow_any)
{
  return protocol == NAT_FIREWALL_PROTO_TCP ||
         protocol == NAT_FIREWALL_PROTO_UDP ||
         protocol == NAT_FIREWALL_PROTO_TCP_UDP ||
         (allow_any && protocol == NAT_FIREWALL_PROTO_ANY);
}

static int nat_firewall_protocol_match(uint8_t rule_protocol,
                                       uint8_t packet_protocol)
{
  return rule_protocol == NAT_FIREWALL_PROTO_ANY ||
         rule_protocol == packet_protocol ||
         (rule_protocol == NAT_FIREWALL_PROTO_TCP_UDP &&
          (packet_protocol == NAT_FIREWALL_PROTO_TCP ||
           packet_protocol == NAT_FIREWALL_PROTO_UDP));
}

static int nat_firewall_local_port_inuse(uint8_t protocol, uint16_t port)
{
#if LWIP_UDP
  struct udp_pcb *udp_pcb;
#endif
#if LWIP_TCP
  struct tcp_pcb *tcp_pcb;
  uint32_t index;
#endif

#if LWIP_UDP
  if (protocol == NAT_FIREWALL_PROTO_UDP)
    {
      for (udp_pcb = udp_pcbs; udp_pcb != NULL; udp_pcb = udp_pcb->next)
        {
          if (udp_pcb->local_port == port)
            {
              return 1;
            }
        }
    }
#endif

#if LWIP_TCP
  if (protocol == NAT_FIREWALL_PROTO_TCP)
    {
      for (index = 0u; index < NUM_TCP_PCB_LISTS; index++)
        {
          for (tcp_pcb = *tcp_pcb_lists[index]; tcp_pcb != NULL;
               tcp_pcb = tcp_pcb->next)
            {
              if (tcp_pcb->local_port == port)
                {
                  return 1;
                }
            }
        }
    }
#endif

  return 0;
}

static int nat_firewall_port_range_valid(uint16_t start, uint16_t end,
                                         int allow_empty)
{
  if (allow_empty && start == 0u && end == 0u)
    {
      return 1;
    }

  return start != 0u && start <= end;
}

static int nat_firewall_port_match(uint16_t port, uint16_t start,
                                   uint16_t end)
{
  return (start == 0u && end == 0u) || (port >= start && port <= end);
}

static int nat_firewall_mac_is_empty(const uint8_t mac[6])
{
  uint32_t index;

  for (index = 0u; index < 6u; index++)
    {
      if (mac[index] != 0u)
        {
          return 0;
        }
    }

  return 1;
}

static int nat_firewall_filter_fields_match(
  const nat_firewall_filter_rule_t *rule,
  uint8_t protocol,
  uint32_t source_ip,
  uint16_t source_port,
  uint32_t destination_ip,
  uint16_t destination_port)
{
  if (!nat_firewall_protocol_match(rule->protocol, protocol) ||
      (rule->source_ip != 0u && rule->source_ip != source_ip) ||
      (rule->destination_ip != 0u &&
       rule->destination_ip != destination_ip) ||
      !nat_firewall_port_match(source_port, rule->source_port_start,
                               rule->source_port_end) ||
      !nat_firewall_port_match(destination_port,
                               rule->destination_port_start,
                               rule->destination_port_end))
    {
      return 0;
    }

  return 1;
}

void nat_firewall_config_defaults(nat_firewall_config_t *config)
{
  if (config == NULL)
    {
      return;
    }

  memset(config, 0, sizeof(*config));
  config->magic = NAT_FIREWALL_CFG_MAGIC;
  config->version = NAT_FIREWALL_CFG_VERSION;
  config->filter_default_action = NAT_FIREWALL_ACTION_ALLOW;
}

int nat_firewall_config_validate(const nat_firewall_config_t *config)
{
  uint32_t index;

  if (config == NULL || config->magic != NAT_FIREWALL_CFG_MAGIC ||
      config->version != NAT_FIREWALL_CFG_VERSION ||
      config->filter_enabled > 1u || config->mapping_enabled > 1u ||
      config->forward_enabled > 1u || config->dmz_enabled > 1u ||
      config->filter_default_action > NAT_FIREWALL_ACTION_DROP ||
      config->filter_count > NAT_FIREWALL_RULE_MAX ||
      config->mapping_count > NAT_FIREWALL_RULE_MAX ||
      config->forward_count > NAT_FIREWALL_RULE_MAX ||
      config->reserved[0] != 0u || config->reserved[1] != 0u ||
      (config->dmz_enabled != 0u && config->dmz_ip == 0u))
    {
      io_printf("[nat_firewall] config validate failed: header\r\n");
      return -1;
    }

  for (index = 0u; index < config->filter_count; index++)
    {
      const nat_firewall_filter_rule_t *rule =
        &config->filter_rules[index];

      if (!nat_firewall_protocol_valid(rule->protocol, 1) ||
          rule->action > NAT_FIREWALL_ACTION_DROP ||
          !nat_firewall_port_range_valid(rule->source_port_start,
                                         rule->source_port_end, 1) ||
          !nat_firewall_port_range_valid(rule->destination_port_start,
                                         rule->destination_port_end, 1) ||
          rule->comment[NAT_FIREWALL_COMMENT_LEN - 1u] != '\0')
        {
          io_printf("[nat_firewall] config validate failed: filter[%lu]\r\n",
                    (unsigned long)index);
          return -1;
        }
    }

  for (index = 0u; index < config->mapping_count; index++)
    {
      const nat_firewall_mapping_rule_t *rule =
        &config->mapping_rules[index];

      if (rule->destination_ip == 0u || rule->external_port == 0u ||
          rule->destination_port == 0u ||
          !nat_firewall_protocol_valid(rule->protocol, 0) ||
          rule->reserved[0] != 0u || rule->reserved[1] != 0u ||
          rule->reserved[2] != 0u ||
          rule->comment[NAT_FIREWALL_COMMENT_LEN - 1u] != '\0')
        {
          io_printf("[nat_firewall] config validate failed: mapping[%lu]\r\n",
                    (unsigned long)index);
          return -1;
        }
    }

  for (index = 0u; index < config->forward_count; index++)
    {
      const nat_firewall_forward_rule_t *rule =
        &config->forward_rules[index];

      if (rule->destination_ip == 0u ||
          !nat_firewall_port_range_valid(rule->port_start,
                                         rule->port_end, 0) ||
          !nat_firewall_protocol_valid(rule->protocol, 0) ||
          rule->reserved[0] != 0u || rule->reserved[1] != 0u ||
          rule->reserved[2] != 0u ||
          rule->comment[NAT_FIREWALL_COMMENT_LEN - 1u] != '\0')
        {
          io_printf("[nat_firewall] config validate failed: forward[%lu]\r\n",
                    (unsigned long)index);
          return -1;
        }
    }

  return 0;
}

int nat_firewall_translation_changed(const nat_firewall_config_t *left,
                                     const nat_firewall_config_t *right)
{
  if (left == NULL || right == NULL)
    {
      return 0;
    }

  return left->mapping_enabled != right->mapping_enabled ||
         left->mapping_count != right->mapping_count ||
         left->forward_enabled != right->forward_enabled ||
         left->forward_count != right->forward_count ||
         left->dmz_enabled != right->dmz_enabled ||
         left->dmz_ip != right->dmz_ip ||
         memcmp(left->mapping_rules, right->mapping_rules,
                sizeof(left->mapping_rules)) != 0 ||
         memcmp(left->forward_rules, right->forward_rules,
                sizeof(left->forward_rules)) != 0;
}

int nat_firewall_config_apply(const nat_firewall_config_t *config)
{
  int translation_changed;

  if (config == NULL)
    {
      return -1;
    }

  taskENTER_CRITICAL();
  if (memcmp(&g_nat_firewall_config, config, sizeof(*config)) == 0)
    {
      taskEXIT_CRITICAL();
      return 0;
    }

  translation_changed = nat_firewall_translation_changed(
    &g_nat_firewall_config, config);
  memcpy(&g_nat_firewall_config, config, sizeof(g_nat_firewall_config));
  taskEXIT_CRITICAL();

  if (translation_changed)
    {
      ipv4_nat_entry_flush_all();
    }

  return 0;
}

void nat_firewall_config_get(nat_firewall_config_t *config)
{
  if (config == NULL)
    {
      return;
    }

  taskENTER_CRITICAL();
  memcpy(config, &g_nat_firewall_config, sizeof(*config));
  taskEXIT_CRITICAL();
}

int nat_firewall_filter_enabled(void)
{
  int enabled;

  taskENTER_CRITICAL();
  enabled = g_nat_firewall_config.filter_enabled != 0u;
  taskEXIT_CRITICAL();
  return enabled;
}

int nat_firewall_packet_allowed(uint8_t direction,
                                uint8_t protocol,
                                uint32_t source_ip,
                                uint16_t source_port,
                                uint32_t destination_ip,
                                uint16_t destination_port)
{
  struct
  {
    uint8_t mac[6];
    uint8_t action;
  } candidates[NAT_FIREWALL_RULE_MAX];
  uint8_t resolved_mac[6];
  uint8_t candidate_count = 0u;
  uint8_t enabled;
  uint8_t default_action;
  int mac_resolve_attempted = 0;
  int mac_resolved = 0;
  uint32_t index;
  uint32_t local_ip;

  taskENTER_CRITICAL();
  enabled = g_nat_firewall_config.filter_enabled;
  default_action = g_nat_firewall_config.filter_default_action;
  if (enabled != 0u)
    {
      for (index = 0u; index < g_nat_firewall_config.filter_count; index++)
        {
          const nat_firewall_filter_rule_t *rule =
            &g_nat_firewall_config.filter_rules[index];

          if (nat_firewall_filter_fields_match(
                rule, protocol, source_ip, source_port,
                destination_ip, destination_port))
            {
              memcpy(candidates[candidate_count].mac, rule->mac,
                     sizeof(rule->mac));
              candidates[candidate_count].action = rule->action;
              candidate_count++;
            }
        }
    }
  taskEXIT_CRITICAL();

  if (enabled == 0u)
    {
      return 1;
    }

  local_ip = direction == NAT_FIREWALL_DIR_OUTBOUND ?
             source_ip : destination_ip;
  for (index = 0u; index < candidate_count; index++)
    {
      if (nat_firewall_mac_is_empty(candidates[index].mac))
        {
          return candidates[index].action == NAT_FIREWALL_ACTION_ALLOW;
        }

      if (!mac_resolve_attempted)
        {
          mac_resolve_attempted = 1;
          mac_resolved = nat_firewall_mac_resolve(local_ip, resolved_mac) == 0;
        }

      if (mac_resolved &&
          memcmp(resolved_mac, candidates[index].mac,
                 sizeof(resolved_mac)) == 0)
        {
          return candidates[index].action == NAT_FIREWALL_ACTION_ALLOW;
        }
    }

  return default_action == NAT_FIREWALL_ACTION_ALLOW;
}

int nat_firewall_inbound_resolve(uint8_t protocol,
                                 uint16_t external_port,
                                 uint32_t *destination_ip,
                                 uint16_t *destination_port)
{
  int resolved = 0;
  uint32_t index;

  if (destination_ip == NULL || destination_port == NULL ||
      (protocol != NAT_FIREWALL_PROTO_TCP &&
       protocol != NAT_FIREWALL_PROTO_UDP))
    {
      return 0;
    }

  taskENTER_CRITICAL();
  if (g_nat_firewall_config.mapping_enabled != 0u)
    {
      for (index = 0u; index < g_nat_firewall_config.mapping_count; index++)
        {
          const nat_firewall_mapping_rule_t *mapping =
            &g_nat_firewall_config.mapping_rules[index];

          if (mapping->external_port == external_port &&
              nat_firewall_protocol_match(mapping->protocol, protocol))
            {
              *destination_ip = mapping->destination_ip;
              *destination_port = mapping->destination_port;
              resolved = 1;
              break;
            }
        }
    }

  if (!resolved && g_nat_firewall_config.forward_enabled != 0u)
    {
      for (index = 0u; index < g_nat_firewall_config.forward_count; index++)
        {
          const nat_firewall_forward_rule_t *forward =
            &g_nat_firewall_config.forward_rules[index];

          if (external_port >= forward->port_start &&
              external_port <= forward->port_end &&
              nat_firewall_protocol_match(forward->protocol, protocol))
            {
              *destination_ip = forward->destination_ip;
              *destination_port = external_port;
              resolved = 1;
              break;
            }
        }
    }

  if (!resolved && g_nat_firewall_config.dmz_enabled != 0u &&
      !nat_firewall_local_port_inuse(protocol, external_port))
    {
      *destination_ip = g_nat_firewall_config.dmz_ip;
      *destination_port = external_port;
      resolved = 1;
    }
  taskEXIT_CRITICAL();

  return resolved;
}

int nat_firewall_external_port_reserved(uint8_t protocol,
                                        uint16_t external_port)
{
  int reserved = 0;
  uint32_t index;

  taskENTER_CRITICAL();
  if (g_nat_firewall_config.mapping_enabled != 0u)
    {
      for (index = 0u; index < g_nat_firewall_config.mapping_count; index++)
        {
          const nat_firewall_mapping_rule_t *mapping =
            &g_nat_firewall_config.mapping_rules[index];

          if (mapping->external_port == external_port &&
              nat_firewall_protocol_match(mapping->protocol, protocol))
            {
              reserved = 1;
              break;
            }
        }
    }

  if (!reserved && g_nat_firewall_config.forward_enabled != 0u)
    {
      for (index = 0u; index < g_nat_firewall_config.forward_count; index++)
        {
          const nat_firewall_forward_rule_t *forward =
            &g_nat_firewall_config.forward_rules[index];

          if (external_port >= forward->port_start &&
              external_port <= forward->port_end &&
              nat_firewall_protocol_match(forward->protocol, protocol))
            {
              reserved = 1;
              break;
            }
        }
    }
  taskEXIT_CRITICAL();

  return reserved;
}

__attribute__((weak)) int nat_firewall_mac_resolve(uint32_t local_ip,
                                                    uint8_t mac[6])
{
  (void)local_ip;
  (void)mac;
  return -1;
}

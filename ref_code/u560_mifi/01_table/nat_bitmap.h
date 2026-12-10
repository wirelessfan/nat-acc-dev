/***************************************************************************
@(#)Copyright(C)2026,BlueWave Technology Co,. LTD.
File name   : nat_bitmap.h
Description : Bitmap allocator for NAT resources.
History:
***************************************************************************/

#include "nat.h"

#if defined(CONFIG_NET_NAT) && defined(CONFIG_NET_NAT_HASH)

/*
 * NAT Entry Capacity Scaling Guide
 * ================================
 * MAX_ENTRY_NUM controls total concurrent connections.
 * CONFIG_NET_NAT_HASH_BITS (in nat.h) controls hash bucket count = 2^bits.
 *
 * Keep avg chain length = MAX_ENTRY_NUM / (1 << HASH_BITS) <= 4.
 *
 *   MAX_ENTRY_NUM | HASH_BITS | Buckets | Avg Chain | Memory Delta
 *   --------------|-----------|---------|-----------|-------------
 *        2048     |    10     |   1024  |     2     |   current
 *        4096     |    10     |   1024  |     4     |   +110 KB
 *        4096     |    11     |   2048  |     2     |   +126 KB  (recommended)
 *        8192     |    12     |   4096  |     2     |   +362 KB
 */
#define MAX_ENTRY_NUM            4096
// #define NAT_ENTRY_RESERVE        32    /* TODO: Reserve for important entry when nat block not enough*/
#define NAT_STATIC_ENTRY_MAX     16
#define ENTRY_PER_UINT32_BITS    5
#define NUM_BITMAP               (MAX_ENTRY_NUM >> ENTRY_PER_UINT32_BITS)

// 定义位图结构体
typedef struct {
    uint32_t bitmap[NUM_BITMAP];
    uint32_t num_buf;
    uint32_t uesd_buf;
} Bitmap;

extern Bitmap g_nat_bitmap;

void nat_init_bitmap(uint32_t num_buf);

// 分配内存块
void *nat_allocate_block(uint32_t ip_type);

// 释放内存块
void nat_free_block(void *buf_addr);
void nat_free_blocks(uint32_t ip_type);

// 销毁位图
void nat_deinit_bitmap();


#endif

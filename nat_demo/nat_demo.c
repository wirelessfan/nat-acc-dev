/*
 * nat_demo.c -- U380 NAT 数据面「数据结构 + 算法」最小可运行演示
 *
 * 数据结构与算法严格对齐以下资料（截至 master cb4c58f）：
 *   - arch/nat_dataplane_spec_v06_3.h        （冻结头文件，当前最新 nat_hot_entry_t 定义）
 *   - arch/U380_VP_Architecture_Specification_v0.5.md
 *   - u380_vp/docs/guides/01_nat_table_存储优化重构详解.md
 *
 * 说明：仓库已演进到 V0.9.8，但「NAT 表项/索引/缓存/Client」这套数据结构
 *       最新版本仍是 nat_dataplane_spec_v06_3.h（V0.9.8 改的是固件/DMA/调度，
 *       没有再改这些结构）。本 demo 逐字段照抄该头文件。
 *
 * 编译 (mingw-w64 gcc)：
 *     gcc -std=c11 -Wall -Wextra -O2 nat_demo.c -o nat_demo.exe
 * 运行：
 *     nat_demo.exe      然后敲 help / demo / show flows / ul ... / dl ...
 *
 * 这是教学模型：校验和只示意、规模缩小（缓存 8x4），不产生真实网卡报文。
 */

#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <stdarg.h>
#include <stddef.h>

/* ------------------------------------------------------------------ */
/* 1. 常量（逐字对齐 nat_dataplane_spec_v06_3.h）                      */
/* ------------------------------------------------------------------ */
#define NAT_MAX_FLOWS        8192u   /* 13-bit entry_idx */
#define NAT_ENTRY_IDX_MASK   0x1FFFu
#define NAT_MAX_CLIENTS      16u
#define NAT_UL_BUCKETS       4096u
#define NAT_UL_BUCKET_MASK   0x0FFFu
#define NAT_UL_BUCKET_WAYS   2u
#define NAT_WAN_PORT_BASE    32768u
#define NAT_PERM13_A         2653u
#define NAT_PERM13_A_INV     6645u   /* 2653*6645 ≡ 1 (mod 8192) */
#define NAT_PERM13_B         0x15A3u

/* flags 位定义 */
#define NAT_FLAG_VALID        (1u << 0)
#define NAT_FLAG_ESTABLISHED  (1u << 1)
#define NAT_FLAG_PROTO_SHIFT  2u
#define NAT_FLAG_PROTO_MASK   (0x3u << NAT_FLAG_PROTO_SHIFT)
#define NAT_PROTO_TCP         1u     /* 头文件编码：1=TCP */
#define NAT_PROTO_UDP         2u     /* 头文件编码：2=UDP */

/* UL slot 位域 */
#define UL_SLOT_FLAG_VALID    (1u << 0)
#define UL_SLOT_FLAG_OVERFLOW (1u << 1)
#define UL_SLOT_IDX_SHIFT     3u
#define UL_SLOT_TAG_SHIFT     16u

#define CACHE_SETS           8u     /* 演示用 8 组（量产 64） */
#define CACHE_WAYS           4u
#define WAN_IP               0x0A000005u /* 10.0.0.5 */

/* ------------------------------------------------------------------ */
/* 2. 数据结构（逐字段照抄 v06_3 头文件）                              */
/* ------------------------------------------------------------------ */

/* 32B 热表项（HyperRAM，8192 x 32B = 256KB） */
typedef struct __attribute__((packed, aligned(32))) {
    uint8_t  flags;       /* 0x00 bit0=Valid bit1=Est bit[3:2]=Proto bit[5:4]=pdn_id */
    uint8_t  client_idx;  /* 0x01 */
    uint8_t  client_gen;  /* 0x02 */
    uint8_t  port_gen;    /* 0x03 bit[1:0]=端口代次 */
    uint16_t lan_port;    /* 0x04 客户端原始端口 */
    uint16_t remote_port; /* 0x06 对端端口 */
    uint32_t remote_ip;   /* 0x08 对端 IP */
    uint32_t rsvd0;       /* 0x0C csum delta 已删除(D3) */
    uint32_t ul_hash_key; /* 0x10 */
    uint16_t next_idx;    /* 0x14 溢出链, 0xFFFF=链尾 */
    uint16_t rsvd1;       /* 0x16 */
    uint32_t rsvd2[2];    /* 0x18..0x1F */
} nat_hot_entry_t;
_Static_assert(sizeof(nat_hot_entry_t) == 32, "hot entry must be 32B");
_Static_assert(offsetof(nat_hot_entry_t, port_gen) == 0x03, "port_gen @ 0x03");
_Static_assert(offsetof(nat_hot_entry_t, ul_hash_key) == 0x10, "ul_hash_key @ 0x10");

/* 4B 上行索引槽（uint32_t，位域与头文件一致） */
typedef uint32_t ul_hash_slot_t;
static inline ul_hash_slot_t ul_slot_pack(uint16_t tag16, uint16_t idx, uint8_t flags) {
    return ((uint32_t)tag16 << UL_SLOT_TAG_SHIFT) |
           (((uint32_t)(idx & NAT_ENTRY_IDX_MASK)) << UL_SLOT_IDX_SHIFT) |
           ((uint32_t)(flags & 0x3u));
}
static inline uint16_t ul_slot_idx(ul_hash_slot_t s) {
    return (uint16_t)((s >> UL_SLOT_IDX_SHIFT) & NAT_ENTRY_IDX_MASK);
}
static inline uint16_t ul_slot_tag(ul_hash_slot_t s) { return (uint16_t)(s >> UL_SLOT_TAG_SHIFT); }
static inline int ul_slot_valid(ul_hash_slot_t s) { return (s & UL_SLOT_FLAG_VALID) != 0; }

/* Client 表项 16B（Shared SRAM 0xC000） */
typedef struct __attribute__((packed, aligned(16))) {
    uint32_t lan_ip;     /* 0x00 */
    uint8_t  lan_mac[6]; /* 0x04 */
    uint8_t  client_gen; /* 0x0A */
    uint8_t  flags;      /* 0x0B bit0=Valid */
    uint8_t  dst_port;   /* 0x0C 出口类型 */
    uint8_t  rsvd[3];    /* 0x0D..0x0F */
} nat_client_entry_t;
_Static_assert(sizeof(nat_client_entry_t) == 16, "client entry must be 16B");
_Static_assert(offsetof(nat_client_entry_t, flags) == 0x0B, "client flags @ 0x0B");

/* SoA 软件大象流缓存（演示用 8x4） */
typedef struct {
    uint16_t tag[CACHE_SETS][CACHE_WAYS];
    uint32_t cached_gen[CACHE_SETS][CACHE_WAYS];
    uint8_t  valid_mask[CACHE_SETS];
    uint8_t  ref_mask[CACHE_SETS];
} sw_cache_t;

/* ------------------------------------------------------------------ */
/* 3. 全局状态                                                         */
/* ------------------------------------------------------------------ */
static nat_hot_entry_t g_hot[NAT_MAX_FLOWS];
static ul_hash_slot_t  g_ul[NAT_UL_BUCKETS][NAT_UL_BUCKET_WAYS];
static sw_cache_t      g_cache;
static nat_client_entry_t g_clients[NAT_MAX_CLIENTS];
static uint16_t        g_flt[NAT_MAX_FLOWS];   /* FLT, 16KB */
static uint32_t        g_set_inv_gen[CACHE_SETS];
static uint32_t        g_tick = 1000u;
static uint32_t        g_pktno = 0u;
static int             g_step;

/* ------------------------------------------------------------------ */
/* 4. 工具函数                                                         */
/* ------------------------------------------------------------------ */
static uint32_t ip2u(const char *s) {
    uint32_t a, b, c, d;
    if (sscanf(s, "%u.%u.%u.%u", &a, &b, &c, &d) != 4) return 0;
    return (a << 24) | (b << 16) | (c << 8) | d;
}
static const char *u2ip(uint32_t ip) {
    static char buf[4][16]; static int k = 0;
    char *p = buf[k++ & 3];
    snprintf(p, 16, "%u.%u.%u.%u", (ip >> 24) & 255, (ip >> 16) & 255,
             (ip >> 8) & 255, ip & 255);
    return p;
}
/* nat_perm13 / 逆元 / 端口编解码：照抄头文件公式 */
static uint16_t nat_perm13(uint16_t idx) {
    return (uint16_t)((((uint32_t)idx * NAT_PERM13_A) & NAT_ENTRY_IDX_MASK) ^ NAT_PERM13_B);
}
static uint16_t nat_perm13_inv(uint16_t val) {
    return (uint16_t)(((((uint32_t)val ^ NAT_PERM13_B) * NAT_PERM13_A_INV)
                       & NAT_ENTRY_IDX_MASK));
}
static uint16_t nat_encode_wan_port(uint16_t idx, uint8_t gen) {
    return (uint16_t)(NAT_WAN_PORT_BASE +
        ((nat_perm13(idx & NAT_ENTRY_IDX_MASK) << 2) | (gen & 0x3u)));
}
static uint8_t proto_of(uint8_t flags) { return (flags & NAT_FLAG_PROTO_MASK) >> NAT_FLAG_PROTO_SHIFT; }
static const char *proto_name(uint8_t p) {
    return p == NAT_PROTO_TCP ? "TCP" : (p == NAT_PROTO_UDP ? "UDP" : "OTHER");
}
static uint16_t ones_sum(uint16_t a, uint16_t b) {
    uint32_t s = (uint32_t)a + b;
    s = (s & 0xFFFFu) + (s >> 16);
    return (uint16_t)s;
}
static void step(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    printf("  [%d] ", ++g_step); vprintf(fmt, ap); printf("\n"); va_end(ap);
}

/* FNV-1a 五元组哈希 -> 两个候选桶 */
static void ul_hash(uint32_t sip, uint16_t sp, uint32_t dip, uint16_t dp,
                    uint8_t proto, uint32_t *h0, uint32_t *h1) {
    uint32_t h = 2166136261u;
    uint8_t arr[14]; int i, n = 0;
    arr[n++] = (uint8_t)sip;        arr[n++] = (uint8_t)(sip >> 8);
    arr[n++] = (uint8_t)(sip >> 16);arr[n++] = (uint8_t)(sip >> 24);
    arr[n++] = (uint8_t)sp;         arr[n++] = (uint8_t)(sp >> 8);
    arr[n++] = (uint8_t)dip;        arr[n++] = (uint8_t)(dip >> 8);
    arr[n++] = (uint8_t)(dip >> 16);arr[n++] = (uint8_t)(dip >> 24);
    arr[n++] = (uint8_t)dp;         arr[n++] = (uint8_t)(dp >> 8);
    arr[n++] = proto;
    for (i = 0; i < n; i++) { h ^= arr[i]; h *= 16777619u; }
    *h0 = h & NAT_UL_BUCKET_MASK;
    *h1 = ((h >> 13) ^ 0x5A5Au) & NAT_UL_BUCKET_MASK;
}

/* ------------------------------------------------------------------ */
/* 5. 初始化：预置 client / 流 / 索引 / 缓存 / FLT                     */
/* ------------------------------------------------------------------ */
static void add_flow(uint16_t idx, uint8_t cli, uint32_t rip, uint16_t rport,
                     uint16_t lport, uint8_t proto, uint8_t pgen, int warm) {
    nat_hot_entry_t *e = &g_hot[idx];
    uint32_t h0, h1;
    e->flags = (uint8_t)(NAT_FLAG_VALID | NAT_FLAG_ESTABLISHED |
                         ((uint32_t)proto << NAT_FLAG_PROTO_SHIFT));
    e->client_idx = cli;
    e->client_gen = g_clients[cli].client_gen;
    e->port_gen = pgen;
    e->lan_port = lport;
    e->remote_port = rport;
    e->remote_ip = rip;
    e->rsvd0 = 0;
    e->ul_hash_key = rip ^ ((uint32_t)rport << 16) ^ proto;
    e->next_idx = 0xFFFFu;
    e->rsvd1 = 0; e->rsvd2[0] = 0; e->rsvd2[1] = 0;
    g_flt[idx] = (uint16_t)g_tick;

    /* UL 2-Choice 索引：tag16 = remote_ip 高 16 位，index 放 entry_idx
     * 两桶各 2 槽（共 4 槽）；4 槽全满则挂到 h0[0]（对齐头文件 V0.6.3 的 b1.slot[0]）
     * 的 next_idx 溢出链，并置 OVERFLOW 标志 */
    ul_hash(g_clients[cli].lan_ip, lport, rip, rport, proto, &h0, &h1);
    {
        ul_hash_slot_t *s0 = g_ul[h0], *s1 = g_ul[h1];
        ul_hash_slot_t *dst = NULL;
        if (!ul_slot_valid(s0[0])) dst = &s0[0];
        else if (!ul_slot_valid(s1[0])) dst = &s1[0];
        else if (!ul_slot_valid(s0[1])) dst = &s0[1];
        else if (!ul_slot_valid(s1[1])) dst = &s1[1];
        if (dst) {
            *dst = ul_slot_pack((uint16_t)(rip >> 16), idx, UL_SLOT_FLAG_VALID);
        } else {
            /* 4 槽满：挂到 h0.slot[0] (头文件 b1.slot[0]) 链尾 */
            uint16_t head = ul_slot_idx(s0[0]);
            uint16_t cur = head;
            while (g_hot[cur].next_idx != 0xFFFFu) cur = g_hot[cur].next_idx;
            g_hot[cur].next_idx = idx;
            s0[0] = ul_slot_pack(ul_slot_tag(s0[0]), head,
                                 UL_SLOT_FLAG_VALID | UL_SLOT_FLAG_OVERFLOW);
        }
    }
    if (warm) {
        uint32_t set = idx & (CACHE_SETS - 1);
        g_cache.tag[set][0] = idx;
        g_cache.cached_gen[set][0] = g_set_inv_gen[set];
        g_cache.valid_mask[set] |= 1u;
        g_cache.ref_mask[set]   |= 1u;
    }
}

static void init_state(void) {
    unsigned i;
    uint32_t lan[4] = { ip2u("192.168.100.10"), ip2u("192.168.100.20"),
                        ip2u("192.168.100.30"), ip2u("192.168.100.40") };
    memset(g_hot, 0, sizeof(g_hot)); memset(g_ul, 0, sizeof(g_ul));
    memset(&g_cache, 0, sizeof(g_cache)); memset(g_clients, 0, sizeof(g_clients));
    memset(g_flt, 0, sizeof(g_flt));
    for (i = 0; i < CACHE_SETS; i++) g_set_inv_gen[i] = 7u;
    for (i = 0; i < 4; i++) {
        g_clients[i].lan_ip = lan[i];
        g_clients[i].client_gen = 1;
        g_clients[i].flags = 1u;
        g_clients[i].lan_mac[5] = (uint8_t)(0x50 + i);
    }
    /* 7 条普通流（哈希分散） */
    add_flow(3,   0, ip2u("8.8.8.8"),         53, 49152, NAT_PROTO_UDP, 0, 1);
    add_flow(17,  1, ip2u("1.1.1.1"),        443, 52000, NAT_PROTO_TCP, 0, 1);
    add_flow(42,  2, ip2u("114.114.114.114"), 80, 51000, NAT_PROTO_TCP, 0, 0);
    add_flow(100, 0, ip2u("8.8.4.4"),          53, 49153, NAT_PROTO_UDP, 0, 1);
    add_flow(777, 3, ip2u("203.0.113.9"),    8080, 53000, NAT_PROTO_TCP, 0, 0);
    add_flow(512, 1, ip2u("9.9.9.9"),         53, 52100, NAT_PROTO_UDP, 0, 1);
    add_flow(900, 2, ip2u("151.101.1.1"),    443, 51100, NAT_PROTO_TCP, 0, 0);

    /* 5 条碰撞流：client0 TCP:443，五元组全部哈希到同一桶对 (h0=2607,h1=3840)。
     * 前 4 条填满 2-Choice 的 4 个槽；第 5 条(idx=204)触发 OVERFLOW -> next_idx 链 */
    add_flow(200, 0, ip2u("198.18.5.254"),   443, 1242, NAT_PROTO_TCP, 0, 0);
    add_flow(201, 0, ip2u("198.18.13.179"),  443, 1545, NAT_PROTO_TCP, 0, 0);
    add_flow(202, 0, ip2u("198.18.2.223"),   443, 2537, NAT_PROTO_TCP, 0, 0);
    add_flow(203, 0, ip2u("198.18.9.218"),   443, 2863, NAT_PROTO_TCP, 0, 0);
    add_flow(204, 0, ip2u("198.18.1.221"),   443, 3643, NAT_PROTO_TCP, 0, 0); /* 挂链 */
}

/* ------------------------------------------------------------------ */
/* 6. 查表辅助                                                         */
/* ------------------------------------------------------------------ */
static int client_find(uint32_t lan_ip, uint8_t *idx) {
    unsigned i;
    for (i = 0; i < NAT_MAX_CLIENTS; i++)
        if ((g_clients[i].flags & 1u) && g_clients[i].lan_ip == lan_ip) {
            *idx = (uint8_t)i; return 1;
        }
    return 0;
}
/* UL 索引查找：两桶各 2 槽，先做 tag16 预过滤，再核验完整五元组 (client_idx/lan_port/remote_ip/remote_port/proto)；
 * 4 槽未命中且 h0.slot[0]（头文件 b1.slot[0]）带 OVERFLOW 时，沿 next_idx 片外链查找（<=4 跳） */
static int ul_lookup(uint8_t cli, uint32_t sip, uint16_t sp, uint32_t dip, uint16_t dp,
                     uint8_t proto, uint16_t *idx, uint32_t *bucket, unsigned *way,
                     unsigned *chain_hops) {
    uint32_t h0, h1, b; unsigned k, w;
    uint16_t tag16 = (uint16_t)(dip >> 16);
    uint32_t cands[2];
    if (chain_hops) *chain_hops = 0;
    ul_hash(sip, sp, dip, dp, proto, &h0, &h1);
    cands[0] = h0; cands[1] = h1;
    for (k = 0; k < 2; k++) {
        b = cands[k];
        for (w = 0; w < NAT_UL_BUCKET_WAYS; w++) {
            ul_hash_slot_t s = g_ul[b][w];
            if (ul_slot_valid(s) && ul_slot_tag(s) == tag16) {
                nat_hot_entry_t *e = &g_hot[ul_slot_idx(s)];
                if (e->client_idx == cli && e->lan_port == sp &&
                    e->remote_ip == dip && e->remote_port == dp &&
                    proto_of(e->flags) == proto) {
                    *idx = ul_slot_idx(s); *bucket = b; *way = w; return 1;
                }
            }
        }
    }
    /* 溢出链：从 h0.slot[0]（头文件 b1.slot[0]）的 head 沿 next_idx 追 */
    {
        ul_hash_slot_t hslot = g_ul[h0][0];
        if (ul_slot_valid(hslot) && (hslot & UL_SLOT_FLAG_OVERFLOW)) {
            uint16_t cur = ul_slot_idx(hslot); unsigned hops = 0;
            while (hops < 4 && cur != 0xFFFFu) {
                nat_hot_entry_t *e = &g_hot[cur];
                hops++;
                if (e->client_idx == cli && e->lan_port == sp &&
                    e->remote_ip == dip && e->remote_port == dp &&
                    proto_of(e->flags) == proto) {
                    *idx = cur; *bucket = h0; *way = 0;
                    if (chain_hops) *chain_hops = hops;
                    return 1;
                }
                cur = e->next_idx;
            }
        }
    }
    return 0;
}
static int cache_lookup(uint16_t idx, unsigned *set, int *way) {
    uint32_t s = idx & (CACHE_SETS - 1); unsigned w;
    for (w = 0; w < CACHE_WAYS; w++)
        if ((g_cache.valid_mask[s] & (1u << w)) &&
            g_cache.tag[s][w] == idx &&
            g_cache.cached_gen[s][w] == g_set_inv_gen[s]) {
            *set = (unsigned)s; *way = (int)w; return 1;
        }
    *set = (unsigned)s; *way = -1; return 0;
}
static void cache_insert(uint16_t idx) {
    uint32_t s = idx & (CACHE_SETS - 1); unsigned w = 0;
    g_cache.tag[s][w] = idx;
    g_cache.cached_gen[s][w] = g_set_inv_gen[s];
    g_cache.valid_mask[s] |= (uint8_t)(1u << w);
    g_cache.ref_mask[s]   |= (uint8_t)(1u << w);
}

/* ------------------------------------------------------------------ */
/* 7. 包处理：上行 LAN -> WAN                                          */
/* ------------------------------------------------------------------ */
static void process_ul(uint32_t sip, uint16_t sp, uint32_t dip, uint16_t dp, uint8_t proto) {
    uint8_t cli = 0; uint16_t idx = 0, wp; uint32_t bucket = 0; unsigned way = 0, s = 0;
    unsigned hops = 0;
    int w = 0, hit; nat_hot_entry_t *e; uint16_t oldcsum = 0x1234, newcsum;

    g_step = 0;
    printf("\n===== PACKET #%u  UL  %s:%u -> %s:%u %s =====\n",
           ++g_pktno, u2ip(sip), sp, u2ip(dip), dp, proto_name(proto));
    step("解析五元组 sip=%s sp=%u dip=%s dp=%u proto=%s(flags编码=%u)",
         u2ip(sip), sp, u2ip(dip), dp, proto_name(proto), proto);

    if (!client_find(sip, &cli)) {
        step("Client 表 [SRAM 0xC000] : LAN %s 未命中 -> PUNT 控制面", u2ip(sip));
        return;
    }
    step("Client 表 [SRAM 0xC000] idx=%u : LAN=%s gen=%u flags=Valid  HIT",
         cli, u2ip(g_clients[cli].lan_ip), g_clients[cli].client_gen);

    hit = ul_lookup(cli, sip, sp, dip, dp, proto, &idx, &bucket, &way, &hops);
    if (hops) {
        step("UL 2-Choice [SRAM 0x4000] : 4 槽全满 -> h0.slot[0] OVERFLOW 置位，沿 next_idx 片外链追 %u 跳 -> entry_idx=%u  HIT",
             hops, idx);
    } else if (hit) {
        step("UL 2-Choice 索引 [SRAM 0x4000] : bucket%u.way%u (tag16=0x%04X) -> HIT (entry_idx=%u)",
             bucket, way, (unsigned)(dip >> 16), idx);
    } else {
        step("UL 2-Choice 索引 [SRAM 0x4000] : 2 桶 4 槽均未命中 (tag16=0x%04X) -> MISS",
             (unsigned)(dip >> 16));
    }
    if (!hit) {
        step("新流 -> PUNT Core0 建表（32B热表 + 2-Choice 槽/溢出链 + set_inv_gen++）");
        for (idx = 0; idx < NAT_MAX_FLOWS; idx++)
            if (!(g_hot[idx].flags & NAT_FLAG_VALID)) break;
        add_flow(idx, cli, dip, dp, sp, proto, 0, 0);
        /* 模拟 Core0 release barrier 后递增 set_inv_gen，使 DLM 旧镜像自然失效 */
        g_set_inv_gen[idx & (CACHE_SETS - 1)]++;
        step("建流完成 idx=%u, 分配外网端口 %u", idx, nat_encode_wan_port(idx, 0));
    }
    e = &g_hot[idx];
    hit = cache_lookup(idx, &s, &w);
    if (hit) {
        step("SoA 软件缓存 [DLM 0x200] : set%u way%d tag=%u gen=%u  HIT (1-cycle)",
             s, w, g_cache.tag[s][w], g_cache.cached_gen[s][w]);
        step("热表读取 : 命中缓存，无需 DMA1 访问 HyperRAM");
    } else {
        step("SoA 软件缓存 [DLM 0x200] : set%u MISS", s);
        step("DMA1 CMD COPY [QoS=12] : 读 HyperRAM[0x40000000 + %u*32] -> DLM 结果槽", idx);
        step("DMA1 RSP 回收 : 32B 表项落 DLM，回填 SoA 缓存");
        cache_insert(idx);
    }
    step("校验 : flags=0x%02X(Valid=%u Est=%u Proto=%s) client_gen=%u/%u port_gen=%u set_inv_gen[%u]=%u",
         e->flags, (e->flags&NAT_FLAG_VALID)?1:0, (e->flags&NAT_FLAG_ESTABLISHED)?1:0,
         proto_name(proto_of(e->flags)), e->client_gen, g_clients[e->client_idx].client_gen,
         e->port_gen, s, g_set_inv_gen[s]);

    wp = nat_encode_wan_port(idx, e->port_gen);
    newcsum = ones_sum(oldcsum, (uint16_t)(WAN_IP ^ dip));
    step("改写 : src_ip %s -> %s (WAN)", u2ip(sip), u2ip(WAN_IP));
    step("改写 : src_port %u -> %u = 32768 + (perm13(%u)=%u <<2 | gen%u)",
         sp, wp, idx, nat_perm13(idx), e->port_gen);
    step("校验和 : IP.csum 0x%04X -> 0x%04X (RFC1624 增量示意，TTL-1 折叠)", oldcsum, newcsum);

    step("影响的表 : hot[%u].lan_port=%u(保持) FLT[%u]=%u cache.ref_mask[%u]=0x%02X",
         idx, e->lan_port, idx, g_tick, s, g_cache.ref_mask[s]);
    printf("  --> 出口：蜂窝 DTD（纯 L3 载荷）\n");
}

/* ------------------------------------------------------------------ */
/* 8. 包处理：下行 WAN -> LAN                                          */
/* ------------------------------------------------------------------ */
static void process_dl(uint16_t wp, uint32_t rip, uint16_t rport, uint8_t proto) {
    uint16_t off, idx, gen; uint32_t enc; unsigned s = 0; int w = 0, hit;
    nat_hot_entry_t *e; uint8_t cli;

    g_step = 0;
    printf("\n===== PACKET #%u  DL  %s:%u -> WAN:%u  %s =====\n",
           ++g_pktno, u2ip(rip), rport, wp, proto_name(proto));
    step("解析 : wan_port=%u remote=%s:%u", wp, u2ip(rip), rport);
    if (wp < NAT_WAN_PORT_BASE) {
        step("wan_port < 32768 : 静态规则/慢路径，不进置换快路径"); return;
    }
    off = (uint16_t)(wp - NAT_WAN_PORT_BASE);
    gen = (uint8_t)(off & 3u);
    enc = off >> 2;
    idx = nat_perm13_inv((uint16_t)enc);
    step("0-哈希反解 : off=%u -> gen=%u, enc=%u -> perm13_inv(%u) -> idx=%u",
         off, gen, enc, enc, idx);

    e = &g_hot[idx];
    hit = cache_lookup(idx, &s, &w);
    if (hit) step("SoA 软件缓存 [DLM 0x200] : set%u way%d  HIT (1-cycle)", s, w);
    else {
        step("SoA 软件缓存 [DLM 0x200] : set%u MISS", s);
        step("DMA1 CMD COPY : 读 HyperRAM 32B -> DLM 结果槽；回填缓存");
        cache_insert(idx);
    }
    step("校验 : Valid=%u port_gen %u/%u client_gen %u/%u remote %s:%u %s",
         (e->flags&NAT_FLAG_VALID)?1:0, gen, e->port_gen, e->client_gen,
         g_clients[e->client_idx].client_gen, u2ip(e->remote_ip), e->remote_port,
         proto_name(proto_of(e->flags)));
    if (!(e->flags & NAT_FLAG_VALID) || gen != e->port_gen ||
        e->client_gen != g_clients[e->client_idx].client_gen ||
        e->remote_ip != rip || e->remote_port != rport || proto_of(e->flags) != proto) {
        step("校验失败 : 按 Miss/丢弃处理（防端口复用串流）"); return;
    }
    cli = e->client_idx;
    step("Client 表 [SRAM 0xC000] idx=%u : LAN=%s dst_port=%u", cli,
         u2ip(g_clients[cli].lan_ip), g_clients[cli].dst_port);
    step("改写 : dst_ip %s -> %s (LAN), dst_port %u -> %u (hot.lan_port)",
         u2ip(WAN_IP), u2ip(g_clients[cli].lan_ip), wp, e->lan_port);
    step("影响的表 : hot[%u] FLT[%u]=%u cache.ref_mask[%u]=0x%02X",
         idx, idx, g_tick, s, g_cache.ref_mask[s]);
    printf("  --> 出口：USB RNDIS / SDIO Wi-Fi\n");
}

/* ------------------------------------------------------------------ */
/* 9. 展示与 CLI                                                       */
/* ------------------------------------------------------------------ */
static void show_flows(void) {
    uint16_t i;
    printf("\n--- 32B 热表（HyperRAM, 仅列有效项）---\n");
    printf(" idx  wan_port  client/gen  remote            lan_port proto ul_hash_key next\n");
    for (i = 0; i < NAT_MAX_FLOWS; i++) if (g_hot[i].flags & NAT_FLAG_VALID) {
        printf(" %4u %8u   c%u/g%-2u  %s:%-5u %5u %-4s 0x%08X %u\n",
               i, nat_encode_wan_port(i, g_hot[i].port_gen),
               g_hot[i].client_idx, g_hot[i].client_gen,
               u2ip(g_hot[i].remote_ip), g_hot[i].remote_port,
               g_hot[i].lan_port, proto_name(proto_of(g_hot[i].flags)),
               g_hot[i].ul_hash_key, g_hot[i].next_idx);
    }
}
static void show_clients(void) {
    unsigned i;
    printf("\n--- Client 表（Shared SRAM 0xC000, 16B/项）---\n");
    for (i = 0; i < 4; i++)
        printf(" c%u  LAN=%-15s gen=%u flags=0x%02X MAC=%02X:%02X:%02X:%02X:%02X:%02X\n",
               i, u2ip(g_clients[i].lan_ip), g_clients[i].client_gen,
               g_clients[i].flags, g_clients[i].lan_mac[0], g_clients[i].lan_mac[1],
               g_clients[i].lan_mac[2], g_clients[i].lan_mac[3],
               g_clients[i].lan_mac[4], g_clients[i].lan_mac[5]);
}
static void show_cache(void) {
    unsigned s, w;
    printf("\n--- SoA 软件缓存（DLM, %ux%u）---\n", CACHE_SETS, CACHE_WAYS);
    for (s = 0; s < CACHE_SETS; s++) {
        printf(" set%u gen=%u ref=0x%02X :", s, g_set_inv_gen[s], g_cache.ref_mask[s]);
        for (w = 0; w < CACHE_WAYS; w++)
            if (g_cache.valid_mask[s] & (1u << w))
                printf("  way%u=idx%u(g%u)", w, g_cache.tag[s][w], g_cache.cached_gen[s][w]);
        printf("\n");
    }
}
static void help(void) {
    printf("\n命令：\n"
           "  demo                       自动演示 3 个包（UL命中 / DL命中 / UL新流）\n"
           "  ul <sip> <sp> <dip> <dp> <tcp|udp>      上行包\n"
           "  dl <wan_port> <rip> <rport> <tcp|udp>   下行包（目的 IP 为 WAN 10.0.0.5）\n"
           "  show flows | clients | cache            查看表\n"
           "  help | quit\n"
           "示例：\n"
           "  ul 192.168.100.10 49152 8.8.8.8 53 udp\n"
           "  dl 32771 8.8.8.8 53 udp\n");
}
static void run_demo(void) {
    printf("\n********** 自动演示开始 **********\n");
    printf("* 场景 1：上行命中（缓存预热，client0 访问 8.8.8.8:53）\n");
    process_ul(ip2u("192.168.100.10"), 49152, ip2u("8.8.8.8"), 53, NAT_PROTO_UDP);
    printf("\n* 场景 2：下行命中（目的端口为上一步分配的外网端口）\n");
    process_dl(nat_encode_wan_port(3, 0), ip2u("8.8.8.8"), 53, NAT_PROTO_UDP);
    printf("\n* 场景 3：上行新流（client0 访问 1.1.1.1:443，触发建流）\n");
    process_ul(ip2u("192.168.100.10"), 60000, ip2u("1.1.1.1"), 443, NAT_PROTO_TCP);
    printf("\n* 场景 4：上行缓存未命中（client2 访问 114.114.114.114:80，set2 MISS -> DMA1 COPY/REFILL）\n");
    process_ul(ip2u("192.168.100.30"), 51000, ip2u("114.114.114.114"), 80, NAT_PROTO_TCP);
    printf("\n* 场景 5：下行缓存未命中（idx=777，set1 MISS -> DMA1 COPY/REFILL）\n");
    process_dl(34712, ip2u("203.0.113.9"), 8080, NAT_PROTO_TCP);
    printf("\n********** 自动演示结束 **********\n");
}

int main(void) {
    char line[256];
    init_state();
    printf("U380 NAT 数据面演示（数据结构对齐 nat_dataplane_spec_v06_3.h）\n");
    printf("预置 4 客户端 / 12 条流(含 5 条同桶溢出链) / 缓存预热 4 条 | 输入 help 查看命令\n");
    show_flows();
    while (1) {
        char *tok, *save = NULL;
        printf("\nnat> "); fflush(stdout);
        if (!fgets(line, sizeof(line), stdin)) break;
        tok = strtok_r(line, " \t\r\n", &save);
        if (!tok) continue;
        if (!strcmp(tok, "quit") || !strcmp(tok, "exit")) break;
        if (!strcmp(tok, "help")) { help(); continue; }
        if (!strcmp(tok, "demo")) { run_demo(); continue; }
        if (!strcmp(tok, "show")) {
            char *w = strtok_r(NULL, " \t\r\n", &save);
            if (w && !strcmp(w, "flows")) show_flows();
            else if (w && !strcmp(w, "clients")) show_clients();
            else if (w && !strcmp(w, "cache")) show_cache();
            else printf("  用法: show flows|clients|cache\n");
            continue;
        }
        if (!strcmp(tok, "ul")) {
            char *a=strtok_r(NULL," \t\r\n",&save),*b=strtok_r(NULL," \t\r\n",&save);
            char *c=strtok_r(NULL," \t\r\n",&save),*d=strtok_r(NULL," \t\r\n",&save);
            char *e=strtok_r(NULL," \t\r\n",&save); uint8_t pr;
            if (!a||!b||!c||!d||!e){printf("  用法: ul <sip> <sp> <dip> <dp> <tcp|udp>\n");continue;}
            pr = (!strcmp(e,"tcp")) ? NAT_PROTO_TCP : NAT_PROTO_UDP;
            process_ul(ip2u(a),(uint16_t)atoi(b),ip2u(c),(uint16_t)atoi(d),pr); continue;
        }
        if (!strcmp(tok, "dl")) {
            char *a=strtok_r(NULL," \t\r\n",&save),*b=strtok_r(NULL," \t\r\n",&save);
            char *c=strtok_r(NULL," \t\r\n",&save),*d=strtok_r(NULL," \t\r\n",&save); uint8_t pr;
            if (!a||!b||!c||!d){printf("  用法: dl <wan_port> <rip> <rport> <tcp|udp>\n");continue;}
            pr = (!strcmp(d,"tcp")) ? NAT_PROTO_TCP : NAT_PROTO_UDP;
            process_dl((uint16_t)atoi(a),ip2u(b),(uint16_t)atoi(c),pr); continue;
        }
        printf("  未知命令: %s（输入 help）\n", tok);
    }
    printf("bye.\n");
    return 0;
}

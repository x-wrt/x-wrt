// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <arpa/inet.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
#define ETH_P_8021Q 0x8100
#define ETH_P_8021AD 0x88a8
#define VLAN_VID_MASK 4095
#define U16_MAX UINT16_MAX
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define BIT(i) (1U << (i))
/* ABI */
#define CONFIG_NET_MEDIATEK_SOC_WED 1
#define IS_ENABLED(value) (value)
#define rcu_read_lock() ((void)0)
#define rcu_read_unlock() ((void)0)
#define MTK_DSA_USER_PORT_MAX 32
#define MTK_GMAC3_ID 2
#define MTK_PPE_PKT_TYPE_IPV4_HNAPT 0
#define MTK_PPE_PKT_TYPE_IPV6_ROUTE_5T 5
enum { DEV_PATH_MTK_WDMA };
enum dsa_tag_protocol { DSA_TAG_PROTO_NONE, DSA_TAG_PROTO_MTK };
enum {
	PSE_ADMA_PORT, PSE_GDM1_PORT, PSE_GDM2_PORT, PSE_GDM3_PORT,
	PSE_WDMA0_PORT, PSE_WDMA1_PORT, PSE_WDMA2_PORT, PSE_PPE0_PORT,
};
struct mtk_mac { int ppe_idx, dsa_queue_base, dsa_port_rank[32]; };
struct net_device_ops { bool ndo_flow_offload, ndo_fill_forward_path; };
struct net_device {
	const struct net_device_ops *netdev_ops;
	int rx_index, tx_index;
	u16 wcid;
	struct mtk_mac mac;
};
struct net_device_path {
	int type;
	struct { u8 wdma_idx, queue, bss, amsdu; u16 wcid; } mtk_wdma;
};
struct net_device_path_stack { int num_paths; struct net_device_path path[1]; };
struct net_device_path_ctx { struct net_device *dev; u8 daddr[6]; bool mtk_wdma_rx; };
struct mtk_wdma_info { u8 wdma_idx, queue, bss, amsdu; u16 wcid; };
struct mtk_soc_data { int ppe_num, version; };
struct mtk_ppe { bool slots[8]; int commit_error; };
struct mtk_eth {
	const struct mtk_soc_data *soc;
	struct net_device_ops netdev_ops;
	struct net_device *netdev[3];
	struct mtk_ppe *ppe[3];
	void *flow_func;
};
struct mtk_foe_entry { int type, vlan, port, wdma_index, wcid, bss, queue, amsdu; };
struct mtk_ppe_wed_flow { int tx_index, rx_index; u16 tx_wcid, rx_wcid; };
typedef struct {
	int l3proto, l4proto;
	struct { u32 s_addr; } src_v4, dst_v4;
	struct in6_addr src_v6, dst_v6;
	u16 src_port, dst_port;
} flow_offload_tuple_t;
typedef enum { FLOW_OFFLOAD_ADD, FLOW_OFFLOAD_DEL } flow_offload_type_t;
enum { FLOW_OFFLOAD_DIR_ORIGINAL, FLOW_OFFLOAD_DIR_REPLY };
typedef struct {
	struct { flow_offload_tuple_t tuple; } tuplehash[2];
	u32 flags, timeout;
	void *priv;
} flow_offload_t;
typedef struct {
	struct net_device *dev;
	u32 flags;
	u8 eth_src[6], eth_dest[6];
	u16 vlan_proto, vlan_id, pppoe_sid;
} flow_offload_hw_path_t;
static int rx_queries, tx_queries, enabled_wed;
static bool is_valid_ether_addr(const u8 *addr) { return addr[0] == 2; }
static bool ipv6_addr_equal(const struct in6_addr *a, const struct in6_addr *b)
{
	return !memcmp(a, b, sizeof(*a));
}
static flow_offload_hw_path_t path_to(struct net_device *dev)
{
	return (flow_offload_hw_path_t) {
		.dev = dev, .flags = FLOW_OFFLOAD_PATH_ETHERNET,
		.eth_src = { 2, 0, 0, 0, 0, 1 }, .eth_dest = { 2, 0, 0, 0, 0, 2 },
	};
}
static void ether_addr_copy(u8 *dest, const u8 *src) { memcpy(dest, src, 6); }
static void *netdev_priv(struct net_device *dev) { return &dev->mac; }
static bool mtk_is_netsys_v2_or_greater(struct mtk_eth *eth)
{
	return eth->soc->version >= 2;
}
static int dev_fill_forward_path(struct net_device_path_ctx *ctx,
				 struct net_device_path_stack *stack)
{
	struct net_device *dev = ctx->dev;
	int index;

	if (ctx->mtk_wdma_rx) {
		rx_queries++;
		index = dev->rx_index;
	} else {
		tx_queries++;
		index = dev->tx_index;
	}
	if (index == -2) {
		stack->num_paths = 0;
		return 0;
	}
	if (index < 0)
		return -ENODEV;
	stack->num_paths = 1;
	stack->path[0] = (struct net_device_path) {
		.type = DEV_PATH_MTK_WDMA,
		.mtk_wdma = { .wdma_idx = index, .wcid = dev->wcid,
			      .bss = 9, .queue = 0, .amsdu = 1 },
	};
	ctx->dev = NULL;
	return 0;
}
static int mtk_offload_get_dsa_info(flow_offload_hw_path_t *path, u16 *port,
				    u16 *vid, enum dsa_tag_protocol *proto)
{
	*port = 0xffff;
	*vid = 0;
	*proto = DSA_TAG_PROTO_NONE;
	return 0;
}
static bool mtk_offload_dsa_uses_vlan(enum dsa_tag_protocol proto) { return false; }
static int mtk_wed_flow_add_nolock(int index) { enabled_wed = index; return 0; }
static void mtk_foe_entry_prepare(struct mtk_eth *eth, struct mtk_foe_entry *entry,
				  int type, int proto, int port, u8 *src, u8 *dest)
{
	*entry = (struct mtk_foe_entry) { .type = type, .port = port, .wdma_index = -1 };
}
static void mtk_foe_entry_set_wdma(struct mtk_eth *eth, struct mtk_foe_entry *entry,
				   int index, int queue, int bss, int wcid, bool amsdu)
{
	entry->wdma_index = index;
	entry->queue = queue;
	entry->bss = bss;
	entry->wcid = wcid;
	entry->amsdu = amsdu;
}
static int mtk_foe_entry_set_pse_port(struct mtk_eth *eth,
				       struct mtk_foe_entry *entry, int port)
{
	entry->port = port;
	return 0;
}
static void mtk_foe_entry_set_queue(struct mtk_eth *eth,
				    struct mtk_foe_entry *entry, int queue)
{
	entry->queue = queue;
}
#define mtk_foe_entry_set_ipv4_tuple(...) ((void)0)
#define mtk_foe_entry_set_ipv6_tuple(...) ((void)0)
#define mtk_foe_entry_clear_queue(...) ((void)0)
static int mtk_foe_entry_set_vlan(struct mtk_eth *eth, struct mtk_foe_entry *entry, u16 tci)
{
	entry->vlan = tci;
	return 0;
}
#define mtk_foe_entry_set_dsa(...) ((void)0)
#define mtk_foe_entry_set_pppoe(...) ((void)0)
#define mtk_foe_entry_clear_ttl(...) ((void)0)
#define MTK_PPE_ENTRIES 16384
#define MTK_RXD4_FOE_ENTRY 0x3fff
#define rcu_assign_pointer(p, v) ((p) = (v))
#define mtk_is_netsys_v3_or_greater(eth) ((eth)->soc->version >= 3)
#define mtk_r32(eth, reg) 0
#define mtk_get_ib1_ts_mask(eth) 0xffff

static int mtk_foe_entry_commit(struct mtk_ppe *ppe, struct mtk_foe_entry *entry,
				u16 timestamp, u32 hash, struct mtk_ppe_wed_flow *wed)
{
	assert(hash < ARRAY_SIZE(ppe->slots));
	if (ppe->commit_error)
		return ppe->commit_error;
	if (ppe->slots[hash])
		return -ENOSPC;
	ppe->slots[hash] = true;
	return hash;
}

static void mtk_foe_entry_clear(struct mtk_ppe *ppe, u16 hash)
{
	assert(hash < ARRAY_SIZE(ppe->slots));
	ppe->slots[hash] = false;
}

/* PRODUCTION */

static int checks;
#define CHECK(value) do { assert(value); checks++; } while (0)
static void test_flow_pair(struct mtk_eth *eth)
{
	flow_offload_hw_path_t src = path_to(eth->netdev[0]), dest = path_to(eth->netdev[2]);
	flow_offload_t flow = { .timeout = (1U << 16) | 2, .priv = eth };
	flow_offload_tuple_t tuple = { .l3proto = AF_INET, .l4proto = IPPROTO_UDP };

	flow.tuplehash[0].tuple = flow.tuplehash[1].tuple = tuple;
	eth->ppe[2]->commit_error = -ETIMEDOUT;
	CHECK(mtk_flow_offload_add(eth, FLOW_OFFLOAD_ADD, &flow, &src, &dest) == -ETIMEDOUT);
	CHECK(!eth->ppe[0]->slots[1] && !eth->ppe[2]->slots[2] && !eth->flow_func);
	eth->ppe[2]->commit_error = 0;
	flow.tuplehash[1].tuple.l4proto = IPPROTO_TCP;
	CHECK(mtk_flow_offload_add(eth, FLOW_OFFLOAD_ADD, &flow, &src, &dest) == -EINVAL);
	flow.tuplehash[1].tuple = tuple;
	CHECK(!mtk_flow_offload_add(eth, FLOW_OFFLOAD_ADD, &flow, &src, &dest));
	CHECK(eth->ppe[0]->slots[1] && eth->ppe[2]->slots[2] && eth->flow_func == eth);
	CHECK(mtk_flow_offload_add(eth, FLOW_OFFLOAD_ADD, &flow, &src, &dest) == -ENOSPC);
	CHECK(!mtk_flow_offload_add(eth, FLOW_OFFLOAD_DEL, &flow, &src, &dest));
	CHECK(!eth->ppe[0]->slots[1] && !eth->ppe[2]->slots[2]);
}

int main(void)
{
	const struct net_device_ops gmac_ops = { .ndo_flow_offload = true };
	const struct net_device_ops wlan_ops = { .ndo_fill_forward_path = true };
	const struct net_device_ops ext_ops = {};
	struct net_device lan = {}, lan_v2 = {}, lan_v1 = {};
	struct net_device switch_lan = { .mac.ppe_idx = 1 };
	struct net_device wan = { .mac.ppe_idx = 2 };
	struct net_device wlan = { .netdev_ops = &wlan_ops, .wcid = 73 };
	struct net_device other = { .netdev_ops = &wlan_ops, .wcid = 81,
		.rx_index = 2, .tx_index = 2 };
	struct net_device unattached = { .netdev_ops = &wlan_ops,
		.rx_index = -1, .tx_index = -1 };
	struct net_device ext = { .netdev_ops = &ext_ops };
	struct mtk_soc_data soc = { .ppe_num = 3, .version = 3 };
	struct mtk_ppe banks[3] = {};
	struct mtk_eth eth = { .soc = &soc, .netdev_ops = gmac_ops,
		.netdev = { &lan, &switch_lan, &wan }, .ppe = { &banks[0], &banks[1], &banks[2] } };
	struct mtk_soc_data mt7981 = { .ppe_num = 2, .version = 2 };
	struct mtk_eth eth_v2 = { .soc = &mt7981, .netdev_ops = gmac_ops,
		.netdev = { &lan_v2 }, .ppe = { &banks[0], &banks[1] } };
	struct mtk_soc_data mt7622 = { .ppe_num = 1, .version = 1 };
	struct mtk_eth eth_v1 = { .soc = &mt7622, .netdev_ops = gmac_ops,
		.netdev = { &lan_v1 }, .ppe = { &banks[0] } };
	flow_offload_tuple_t tuple = { .l4proto = 6 };
	int ports[] = { PSE_WDMA0_PORT, PSE_WDMA1_PORT, PSE_WDMA2_PORT };
	int family, rx, tx;

	lan.netdev_ops = switch_lan.netdev_ops = wan.netdev_ops = &eth.netdev_ops;
	lan_v2.netdev_ops = &eth_v2.netdev_ops;
	lan_v1.netdev_ops = &eth_v1.netdev_ops;
	test_flow_pair(&eth);

	for (family = 0; family < 2; family++) {
		tuple.l3proto = family ? AF_INET6 : AF_INET;
		/* Include different physical WED assignments; RX is not always WED0. */
		for (rx = 0; rx < 3; rx++) for (tx = 0; tx < 3; tx++) {
			flow_offload_hw_path_t src = path_to(&wlan), dest = path_to(&wan);
			struct mtk_ppe_wed_flow wed = { .tx_index = -1, .rx_index = -1 };
			struct mtk_foe_entry entry;
			int ppe;

			wlan.rx_index = rx;
			wlan.tx_index = tx;
			rx_queries = tx_queries = 0;
			enabled_wed = -1;
			CHECK(!mtk_offload_prepare(&eth, &entry, &tuple, &tuple, &src, &dest, &ppe, &wed));
			CHECK(ppe == rx && wed.rx_index == rx && wed.rx_wcid == wlan.wcid);
			CHECK(wed.tx_index == -1 && entry.port == PSE_GDM3_PORT);
			CHECK(rx_queries == 1 && !tx_queries && enabled_wed == -1);
			wed = (struct mtk_ppe_wed_flow) { .tx_index = -1, .rx_index = -1 };
			rx_queries = tx_queries = 0;
			CHECK(!mtk_offload_prepare(&eth, &entry, &tuple, &tuple, &dest, &src, &ppe, &wed));
			CHECK(ppe == 2 && wed.tx_index == tx && wed.tx_wcid == wlan.wcid);
			CHECK(wed.rx_index == -1 && entry.port == ports[tx] && entry.wdma_index == tx);
			CHECK(entry.wcid == wlan.wcid && entry.bss == 9 && entry.amsdu == 1);
			CHECK(!rx_queries && tx_queries == 1 && enabled_wed == tx);
		}
		{
			flow_offload_hw_path_t src = path_to(&wlan), dest = path_to(&other);
			struct mtk_ppe_wed_flow wed = { .tx_index = -1, .rx_index = -1 };
			struct mtk_foe_entry entry;
			int ppe;

			wlan.rx_index = 0;
			wlan.tx_index = 1;
			CHECK(!mtk_offload_prepare(&eth, &entry, &tuple, &tuple, &src, &dest, &ppe, &wed));
			CHECK(ppe == 0 && wed.rx_index == 0 && wed.tx_index == 2);
			CHECK(wed.rx_wcid == wlan.wcid && wed.tx_wcid == other.wcid);
			dest.dev = &ext;
			CHECK(mtk_offload_prepare(&eth, &entry, &tuple, &tuple, &src, &dest, &ppe, &wed) == -EOPNOTSUPP);
			dest.dev = &wan;
			wlan.rx_index = 3;
			CHECK(mtk_offload_prepare(&eth, &entry, &tuple, &tuple, &src, &dest, &ppe, &wed) == -EOPNOTSUPP);
			dest = path_to(&lan_v1);
			CHECK(mtk_offload_prepare(&eth_v1, &entry, &tuple, &tuple, &src, &dest, &ppe, &wed) == -EOPNOTSUPP);
			dest = path_to(&wan);
			src.flags = FLOW_OFFLOAD_PATH_ETHERNET | FLOW_OFFLOAD_PATH_WED_DIS;
			wed = (struct mtk_ppe_wed_flow) { .tx_index = -1, .rx_index = -1 };
			rx_queries = tx_queries = 0;
			CHECK(!mtk_offload_prepare(&eth, &entry, &tuple, &tuple, &src, &dest, &ppe, &wed));
			CHECK(!rx_queries && !tx_queries && wed.rx_index == -1);
		}
		{
			flow_offload_hw_path_t src = path_to(&unattached);
			flow_offload_hw_path_t dest = path_to(&unattached);
			struct mtk_ppe_wed_flow wed = { .tx_index = -1, .rx_index = -1 };
			struct mtk_foe_entry entry;
			int ppe;

			/* Both stations are on the same AP which booted without WED. */
			CHECK(mtk_offload_prepare(&eth_v2, &entry, &tuple, &tuple, &src, &dest, &ppe, &wed) == -EOPNOTSUPP);
			src.flags = dest.flags = FLOW_OFFLOAD_PATH_ETHERNET | FLOW_OFFLOAD_PATH_WED_DIS;
			CHECK(mtk_offload_prepare(&eth_v2, &entry, &tuple, &tuple, &src, &dest, &ppe, &wed) == -EOPNOTSUPP);

			dest = path_to(&lan_v2);
			CHECK(!mtk_offload_prepare(&eth_v2, &entry, &tuple, &tuple, &src, &dest, &ppe, &wed));
			CHECK(entry.port == PSE_GDM1_PORT && wed.rx_index == -1);
			CHECK(!mtk_offload_prepare(&eth_v2, &entry, &tuple, &tuple, &dest, &src, &ppe, &wed));
			CHECK(entry.port == PSE_ADMA_PORT && wed.tx_index == -1);
			/* A foreign GMAC is neither a port on this PPE nor an extdev. */
			dest = path_to(&wan);
			CHECK(mtk_offload_prepare(&eth_v2, &entry, &tuple, &tuple, &src,
						  &dest, &ppe, &wed) == -EOPNOTSUPP);
			dest = path_to(&lan_v2);
			dest.flags |= FLOW_OFFLOAD_PATH_VLAN;
			dest.vlan_id = 123;
			dest.vlan_proto = htons(ETH_P_8021AD);
			CHECK(mtk_offload_prepare(&eth_v2, &entry, &tuple, &tuple, &src,
						  &dest, &ppe, &wed) == -EOPNOTSUPP);
			dest.vlan_proto = htons(ETH_P_8021Q);
			CHECK(!mtk_offload_prepare(&eth_v2, &entry, &tuple, &tuple, &src,
						   &dest, &ppe, &wed) && entry.vlan == 123);
			CHECK(entry.type == (family ? MTK_PPE_PKT_TYPE_IPV6_ROUTE_5T :
						 MTK_PPE_PKT_TYPE_IPV4_HNAPT));
			dest.vlan_id = VLAN_VID_MASK;
			CHECK(mtk_offload_prepare(&eth_v2, &entry, &tuple, &tuple, &src,
						  &dest, &ppe, &wed) == -EOPNOTSUPP);
			dest.vlan_id = 123;
			dest.flags |= FLOW_OFFLOAD_PATH_PPPOE;
			dest.pppoe_sid = U16_MAX;
			CHECK(mtk_offload_prepare(&eth_v2, &entry, &tuple, &tuple, &src,
						  &dest, &ppe, &wed) == -EOPNOTSUPP);
			/* MT7622 CPU handoff carries the complete software hash in TCI. */
			dest = path_to(&unattached);
			dest.flags |= FLOW_OFFLOAD_PATH_VLAN | FLOW_OFFLOAD_PATH_WED_DIS;
			dest.vlan_proto = htons(ETH_P_8021Q);
			dest.vlan_id = 0x1fff;
			src = path_to(&lan_v1);
			CHECK(!mtk_offload_prepare(&eth_v1, &entry, &tuple, &tuple, &src,
						   &dest, &ppe, &wed) && entry.vlan == 0x1fff);
			src = path_to(&lan_v2);
			unattached.rx_index = unattached.tx_index = -2;
			dest.flags = FLOW_OFFLOAD_PATH_ETHERNET;
			CHECK(!mtk_offload_prepare(&eth_v2, &entry, &tuple, &tuple, &src,
						   &dest, &ppe, &wed) && entry.port == PSE_ADMA_PORT);
			if (family) {
				flow_offload_tuple_t translated = tuple;

				translated.dst_port = htons(80);
				CHECK(mtk_offload_prepare(&eth_v2, &entry, &tuple, &translated, &src,
							  &dest, &ppe, &wed) == -EOPNOTSUPP);
			}
		}
	}
	printf("NATflow WED paths: %d checks passed\n", checks);
	return 0;
}

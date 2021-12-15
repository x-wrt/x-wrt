// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (C) 2020 Felix Fietkau <nbd@nbd.name> */

#include <linux/kernel.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/etherdevice.h>
#include <linux/platform_device.h>
#include <linux/if_ether.h>
#include <linux/if_vlan.h>
#include <net/dsa.h>
#include <net/cfg80211.h>
#include <linux/unaligned.h>
#include "mtk_wed.h"
#include "mtk_eth_soc.h"
#include "mtk_ppe.h"
#include "mtk_ppe_regs.h"

/* NETSYS v1 group counters clear on read. Group zero is the untracked pool. */
void mtk_ppe_account_group_read(struct mtk_ppe *ppe, u32 id,
				struct mtk_foe_accounting *diff)
{
	u32 reg = 0x2000 + id * 16;

	diff->bytes = mtk_r32(ppe->eth, reg);
	diff->bytes |= (u64)mtk_r32(ppe->eth, reg + 4) << 32;
	diff->packets = mtk_r32(ppe->eth, reg + 8);
}

static u32 mtk_ppe_account_group_alloc(struct mtk_ppe *ppe, u16 hash)
{
	struct mtk_foe_accounting stale;
	u32 i;

	lockdep_assert_held(&ppe->mib_lock);
	if (!ppe->account_groups)
		return 0;
	for (i = 1; i < MTK_PPE_ACCOUNT_GROUPS; i++) {
		struct mtk_ppe_account_group *ag = &ppe->account_groups[i];

		if (ag->generation)
			continue;
		mtk_ppe_account_group_read(ppe, i, &stale);
		ppe->ag_generation++;
		if (!ppe->ag_generation)
			ppe->ag_generation = 1;
		*ag = (struct mtk_ppe_account_group) {
			.hash = hash,
			.generation = ppe->ag_generation,
		};
		return i;
	}
	return 0;
}

static void ppe_w32(struct mtk_ppe *ppe, u32 reg, u32 val)
{
	writel(val, ppe->base + reg);
}

static u32 ppe_r32(struct mtk_ppe *ppe, u32 reg)
{
	return readl(ppe->base + reg);
}

static u32 ppe_m32(struct mtk_ppe *ppe, u32 reg, u32 mask, u32 set)
{
	u32 val;

	val = ppe_r32(ppe, reg);
	val &= ~mask;
	val |= set;
	ppe_w32(ppe, reg, val);

	return val;
}

static u32 ppe_set(struct mtk_ppe *ppe, u32 reg, u32 val)
{
	return ppe_m32(ppe, reg, 0, val);
}

static u32 ppe_clear(struct mtk_ppe *ppe, u32 reg, u32 val)
{
	return ppe_m32(ppe, reg, val, 0);
}

static int mtk_ppe_wait_busy(struct mtk_ppe *ppe)
{
	int ret;
	u32 val;

	ret = readl_poll_timeout(ppe->base + MTK_PPE_GLO_CFG, val,
	                         !(val & MTK_PPE_GLO_CFG_BUSY),
	                         20, MTK_PPE_WAIT_TIMEOUT_US);

	if (ret)
		dev_err(ppe->dev, "PPE table busy");

	return ret;
}

static void mtk_ppe_cache_clear(struct mtk_ppe *ppe)
{
	ppe_set(ppe, MTK_PPE_CACHE_CTL, MTK_PPE_CACHE_CTL_CLEAR);
	ppe_clear(ppe, MTK_PPE_CACHE_CTL, MTK_PPE_CACHE_CTL_CLEAR);
}

static void mtk_ppe_cache_enable(struct mtk_ppe *ppe, bool enable)
{
	mtk_ppe_cache_clear(ppe);

	ppe_m32(ppe, MTK_PPE_CACHE_CTL, MTK_PPE_CACHE_CTL_EN,
	        enable * MTK_PPE_CACHE_CTL_EN);
}

static inline u32 mtk_ppe_hash_entry(struct mtk_eth *eth, struct mtk_foe_entry *e)
{
	u32 hv1, hv2, hv3;
	u32 hash;

	switch (FIELD_GET(MTK_FOE_IB1_PACKET_TYPE, e->ib1)) {
	case MTK_PPE_PKT_TYPE_BRIDGE:
		hv1 = e->bridge.src_mac_lo;
		hv1 ^= ((e->bridge.src_mac_hi & 0xffff) << 16);
		hv2 = e->bridge.src_mac_hi >> 16;
		hv2 ^= e->bridge.dest_mac_lo;
		hv3 = e->bridge.dest_mac_hi;
		break;
	case MTK_PPE_PKT_TYPE_IPV4_ROUTE:
	case MTK_PPE_PKT_TYPE_IPV4_HNAPT:
		hv1 = e->ipv4.orig.ports;
		hv2 = e->ipv4.orig.dest_ip;
		hv3 = e->ipv4.orig.src_ip;
		break;
	case MTK_PPE_PKT_TYPE_IPV6_ROUTE_3T:
	case MTK_PPE_PKT_TYPE_IPV6_ROUTE_5T:
		hv1 = e->ipv6.src_ip[3] ^ e->ipv6.dest_ip[3];
		hv1 ^= e->ipv6.ports;

		hv2 = e->ipv6.src_ip[2] ^ e->ipv6.dest_ip[2];
		hv2 ^= e->ipv6.dest_ip[0];

		hv3 = e->ipv6.src_ip[1] ^ e->ipv6.dest_ip[1];
		hv3 ^= e->ipv6.src_ip[0];
		break;
	case MTK_PPE_PKT_TYPE_IPV4_DSLITE:
	case MTK_PPE_PKT_TYPE_IPV6_6RD:
	default:
		WARN_ON_ONCE(1);
		return MTK_PPE_HASH_MASK;
	}

	hash = (hv1 & hv2) | ((~hv1) & hv3);
	hash = (hash >> 24) | ((hash & 0xffffff) << 8);
	hash ^= hv1 ^ hv2 ^ hv3;
	hash ^= hash >> 16;
	hash <<= (ffs(eth->soc->hash_offset) - 1);
	hash &= MTK_PPE_ENTRIES - 1;

	return hash;
}

static inline struct mtk_foe_mac_info *
mtk_foe_entry_l2(struct mtk_eth *eth, struct mtk_foe_entry *entry)
{
	int type = mtk_get_ib1_pkt_type(eth, entry->ib1);

	if (type == MTK_PPE_PKT_TYPE_BRIDGE)
		return &entry->bridge.l2;

	if (type >= MTK_PPE_PKT_TYPE_IPV4_DSLITE)
		return &entry->ipv6.l2;

	return &entry->ipv4.l2;
}

u32 *
mtk_foe_entry_ib2(struct mtk_eth *eth, struct mtk_foe_entry *entry)
{
	int type = mtk_get_ib1_pkt_type(eth, entry->ib1);

	if (type == MTK_PPE_PKT_TYPE_BRIDGE)
		return &entry->bridge.ib2;

	if (type >= MTK_PPE_PKT_TYPE_IPV4_DSLITE)
		return &entry->ipv6.ib2;

	return &entry->ipv4.ib2;
}

int mtk_foe_entry_prepare(struct mtk_eth *eth, struct mtk_foe_entry *entry, int type, int l4proto,
                          u8 pse_port, u8 *src_mac, u8 *dest_mac)
{
	struct mtk_foe_mac_info *l2;
	u32 ports_pad, val;

	memset(entry, 0, sizeof(*entry));

	if (mtk_is_netsys_v2_or_greater(eth)) {
		val = FIELD_PREP(MTK_FOE_IB1_STATE, MTK_FOE_STATE_BIND) |
		      FIELD_PREP(MTK_FOE_IB1_PACKET_TYPE_V2, type) |
		      FIELD_PREP(MTK_FOE_IB1_UDP, l4proto == IPPROTO_UDP) |
		      MTK_FOE_IB1_BIND_CACHE_V2 | MTK_FOE_IB1_BIND_TTL_V2 |
		      MTK_FOE_IB1_BIND_KEEPALIVE_V2;
		entry->ib1 = val;

		val = FIELD_PREP(MTK_FOE_IB2_DEST_PORT_V2, pse_port) |
		      FIELD_PREP(MTK_FOE_IB2_PORT_AG_V2, 0xf);
	} else {
		int port_mg = eth->soc->offload_version > 1 ? 0 : 0x3f;

		val = FIELD_PREP(MTK_FOE_IB1_STATE, MTK_FOE_STATE_BIND) |
		      FIELD_PREP(MTK_FOE_IB1_PACKET_TYPE, type) |
		      FIELD_PREP(MTK_FOE_IB1_UDP, l4proto == IPPROTO_UDP) |
		      MTK_FOE_IB1_BIND_TTL |
		      MTK_FOE_IB1_BIND_CACHE |
		      MTK_FOE_IB1_BIND_KEEPALIVE;
		entry->ib1 = val;

		val = FIELD_PREP(MTK_FOE_IB2_PORT_MG, port_mg) |
		      FIELD_PREP(MTK_FOE_IB2_DEST_PORT, pse_port);
	}

	if (is_multicast_ether_addr(dest_mac))
		val |= mtk_get_ib2_multicast_mask(eth);

	if (eth->soc->has_accounting)
		val |= mtk_get_ib2_mib_counter_mask(eth);

	ports_pad = 0xa5a5a500 | (l4proto & 0xff);
	if (type == MTK_PPE_PKT_TYPE_IPV4_ROUTE)
		entry->ipv4.orig.ports = ports_pad;
	if (type == MTK_PPE_PKT_TYPE_IPV6_ROUTE_3T)
		entry->ipv6.ports = ports_pad;

	if (type >= MTK_PPE_PKT_TYPE_IPV4_DSLITE) {
		entry->ipv6.ib2 = val;
		l2 = &entry->ipv6.l2;
	} else {
		entry->ipv4.ib2 = val;
		l2 = &entry->ipv4.l2;
	}

	l2->dest_mac_hi = get_unaligned_be32(dest_mac);
	l2->dest_mac_lo = get_unaligned_be16(dest_mac + 4);
	l2->src_mac_hi = get_unaligned_be32(src_mac);
	l2->src_mac_lo = get_unaligned_be16(src_mac + 4);

	if (type >= MTK_PPE_PKT_TYPE_IPV6_ROUTE_3T)
		l2->etype = ETH_P_IPV6;
	else
		l2->etype = ETH_P_IP;

	return 0;
}

int mtk_foe_entry_clear_ttl(struct mtk_eth *eth, struct mtk_foe_entry *entry)
{
	if (mtk_is_netsys_v2_or_greater(eth)) {
		entry->ib1 &= ~MTK_FOE_IB1_BIND_TTL_V2;
	} else {
		entry->ib1 &= ~MTK_FOE_IB1_BIND_TTL;
	}

	return 0;
}

int mtk_foe_entry_set_pse_port(struct mtk_eth *eth,
                               struct mtk_foe_entry *entry, u8 port)
{
	u32 *ib2 = mtk_foe_entry_ib2(eth, entry);
	u32 val = *ib2;

	if (mtk_is_netsys_v2_or_greater(eth)) {
		val &= ~MTK_FOE_IB2_DEST_PORT_V2;
		val |= FIELD_PREP(MTK_FOE_IB2_DEST_PORT_V2, port);
	} else {
		val &= ~MTK_FOE_IB2_DEST_PORT;
		val |= FIELD_PREP(MTK_FOE_IB2_DEST_PORT, port);
	}
	*ib2 = val;

	return 0;
}

int mtk_foe_entry_set_ipv4_tuple(struct mtk_eth *eth,
                                 struct mtk_foe_entry *entry, bool egress,
                                 __be32 src_addr, __be16 src_port,
                                 __be32 dest_addr, __be16 dest_port)
{
	int type = mtk_get_ib1_pkt_type(eth, entry->ib1);
	struct mtk_ipv4_tuple *t;

	switch (type) {
	case MTK_PPE_PKT_TYPE_IPV4_HNAPT:
		if (egress) {
			t = &entry->ipv4.new;
			break;
		}
		fallthrough;
	case MTK_PPE_PKT_TYPE_IPV4_DSLITE:
	case MTK_PPE_PKT_TYPE_IPV4_ROUTE:
		t = &entry->ipv4.orig;
		break;
	case MTK_PPE_PKT_TYPE_IPV6_6RD:
		entry->ipv6_6rd.tunnel_src_ip = be32_to_cpu(src_addr);
		entry->ipv6_6rd.tunnel_dest_ip = be32_to_cpu(dest_addr);
		return 0;
	default:
		WARN_ON_ONCE(1);
		return -EINVAL;
	}

	t->src_ip = be32_to_cpu(src_addr);
	t->dest_ip = be32_to_cpu(dest_addr);

	if (type == MTK_PPE_PKT_TYPE_IPV4_ROUTE)
		return 0;

	t->src_port = be16_to_cpu(src_port);
	t->dest_port = be16_to_cpu(dest_port);

	return 0;
}

int mtk_foe_entry_set_ipv6_tuple(struct mtk_eth *eth,
                                 struct mtk_foe_entry *entry,
                                 __be32 *src_addr, __be16 src_port,
                                 __be32 *dest_addr, __be16 dest_port)
{
	int type = mtk_get_ib1_pkt_type(eth, entry->ib1);
	u32 *src, *dest;
	int i;

	switch (type) {
	case MTK_PPE_PKT_TYPE_IPV4_DSLITE:
		src = entry->dslite.tunnel_src_ip;
		dest = entry->dslite.tunnel_dest_ip;
		break;
	case MTK_PPE_PKT_TYPE_IPV6_ROUTE_5T:
	case MTK_PPE_PKT_TYPE_IPV6_6RD:
		entry->ipv6.src_port = be16_to_cpu(src_port);
		entry->ipv6.dest_port = be16_to_cpu(dest_port);
		fallthrough;
	case MTK_PPE_PKT_TYPE_IPV6_ROUTE_3T:
		src = entry->ipv6.src_ip;
		dest = entry->ipv6.dest_ip;
		break;
	default:
		WARN_ON_ONCE(1);
		return -EINVAL;
	};

	for (i = 0; i < 4; i++)
		src[i] = be32_to_cpu(src_addr[i]);
	for (i = 0; i < 4; i++)
		dest[i] = be32_to_cpu(dest_addr[i]);

	return 0;
}

int mtk_foe_entry_set_dsa(struct mtk_eth *eth, struct mtk_foe_entry *entry, int port)
{
	struct mtk_foe_mac_info *l2 = mtk_foe_entry_l2(eth, entry);

	l2->etype = BIT(port);

	if (!(entry->ib1 & mtk_get_ib1_vlan_layer_mask(eth)))
		entry->ib1 |= mtk_prep_ib1_vlan_layer(eth, 1);
	else
		l2->etype |= BIT(8);

	entry->ib1 &= ~mtk_get_ib1_vlan_tag_mask(eth);

	return 0;
}

int mtk_foe_entry_set_vlan(struct mtk_eth *eth, struct mtk_foe_entry *entry, int vid)
{
	struct mtk_foe_mac_info *l2 = mtk_foe_entry_l2(eth, entry);

	switch (mtk_get_ib1_vlan_layer(eth, entry->ib1)) {
	case 0:
		entry->ib1 |= mtk_get_ib1_vlan_tag_mask(eth) |
		              mtk_prep_ib1_vlan_layer(eth, 1);
		l2->vlan1 = vid;
		return 0;
	case 1:
		if (!(entry->ib1 & mtk_get_ib1_vlan_tag_mask(eth))) {
			l2->vlan1 = vid;
			l2->etype |= BIT(8);
		} else {
			l2->vlan2 = vid;
			entry->ib1 += mtk_prep_ib1_vlan_layer(eth, 1);
		}
		return 0;
	default:
		return -ENOSPC;
	}
}

int mtk_foe_entry_set_pppoe(struct mtk_eth *eth, struct mtk_foe_entry *entry, int sid)
{
	struct mtk_foe_mac_info *l2 = mtk_foe_entry_l2(eth, entry);

	if (!(entry->ib1 & mtk_get_ib1_vlan_layer_mask(eth)) ||
	        (entry->ib1 & mtk_get_ib1_vlan_tag_mask(eth)))
		l2->etype = ETH_P_PPP_SES;

	entry->ib1 |= mtk_get_ib1_ppoe_mask(eth);
	l2->pppoe_id = sid;

	return 0;
}

int mtk_foe_entry_set_wdma(struct mtk_eth *eth, struct mtk_foe_entry *entry,
                           int wdma_idx, int txq, int bss, int wcid,
                           bool amsdu_en)
{
	struct mtk_foe_mac_info *l2 = mtk_foe_entry_l2(eth, entry);
	u32 *ib2 = mtk_foe_entry_ib2(eth, entry);

	switch (eth->soc->version) {
	case 3:
		*ib2 &= ~MTK_FOE_IB2_PORT_MG_V2;
		*ib2 |=  FIELD_PREP(MTK_FOE_IB2_RX_IDX, txq) |
		         MTK_FOE_IB2_WDMA_WINFO_V2;
		l2->w3info = FIELD_PREP(MTK_FOE_WINFO_WCID_V3, wcid) |
		             FIELD_PREP(MTK_FOE_WINFO_BSS_V3, bss);
		l2->amsdu = FIELD_PREP(MTK_FOE_WINFO_AMSDU_EN, amsdu_en);
		break;
	case 2:
		*ib2 &= ~MTK_FOE_IB2_PORT_MG_V2;
		*ib2 |=  FIELD_PREP(MTK_FOE_IB2_RX_IDX, txq) |
		         MTK_FOE_IB2_WDMA_WINFO_V2;
		l2->winfo = FIELD_PREP(MTK_FOE_WINFO_WCID, wcid) |
		            FIELD_PREP(MTK_FOE_WINFO_BSS, bss);
		break;
	default:
		*ib2 &= ~MTK_FOE_IB2_PORT_MG;
		*ib2 |= MTK_FOE_IB2_WDMA_WINFO;
		if (wdma_idx)
			*ib2 |= MTK_FOE_IB2_WDMA_DEVIDX;
		l2->vlan2 = FIELD_PREP(MTK_FOE_VLAN2_WINFO_BSS, bss) |
		            FIELD_PREP(MTK_FOE_VLAN2_WINFO_WCID, wcid) |
		            FIELD_PREP(MTK_FOE_VLAN2_WINFO_RING, txq);
		break;
	}

	return 0;
}

static inline bool mtk_foe_entry_usable(struct mtk_foe_entry *entry)
{
	return !(entry->ib1 & MTK_FOE_IB1_STATIC) &&
	       FIELD_GET(MTK_FOE_IB1_STATE, entry->ib1) != MTK_FOE_STATE_BIND;
}

int mtk_foe_entry_set_queue(struct mtk_eth *eth, struct mtk_foe_entry *entry,
                            unsigned int queue)
{
	u32 *ib2 = mtk_foe_entry_ib2(eth, entry);
	struct mtk_foe_mac_info *l2;

	if (mtk_is_netsys_v2_or_greater(eth)) {
		*ib2 &= ~MTK_FOE_IB2_QID_V2;
		*ib2 |= FIELD_PREP(MTK_FOE_IB2_QID_V2, queue);
		*ib2 |= MTK_FOE_IB2_PSE_QOS_V2;
	} else {
		*ib2 &= ~MTK_FOE_IB2_QID;
		*ib2 |= FIELD_PREP(MTK_FOE_IB2_QID, queue);
		*ib2 |= MTK_FOE_IB2_PSE_QOS;
	}

	if (mtk_is_netsys_v3_or_greater(eth)) {
		l2 = mtk_foe_entry_l2(eth, entry);
		l2->tport &= ~MTK_FOE_TPORT_IDX;
		l2->tport |= FIELD_PREP(MTK_FOE_TPORT_IDX, 1);
	}

	return 0;
}

int mtk_foe_entry_clear_queue(struct mtk_eth *eth, struct mtk_foe_entry *entry)
{
	u32 *ib2 = mtk_foe_entry_ib2(eth, entry);
	struct mtk_foe_mac_info *l2;

	if (mtk_is_netsys_v2_or_greater(eth)) {
		*ib2 &= ~MTK_FOE_IB2_QID_V2;
		*ib2 &= ~MTK_FOE_IB2_PSE_QOS_V2;
	} else {
		*ib2 &= ~MTK_FOE_IB2_QID;
		*ib2 &= ~MTK_FOE_IB2_PSE_QOS;
	}

	if (mtk_is_netsys_v3_or_greater(eth)) {
		l2 = mtk_foe_entry_l2(eth, entry);
		l2->tport &= ~MTK_FOE_TPORT_IDX;
	}

	return 0;
}

static int __mtk_ppe_read_mib(struct mtk_ppe *ppe, unsigned int hash,
			      struct mtk_foe_accounting *diff);

static void
mtk_foe_entry_get_flow(struct mtk_eth *eth, struct mtk_foe_entry *entry,
		       bool rx, struct cfg80211_flow_info *info)
{
	int type = mtk_get_ib1_pkt_type(eth, entry->ib1);
	struct mtk_foe_mac_info *l2;
	struct mtk_ipv4_tuple *t;
	int i;

	memset(info, 0, sizeof(*info));
	info->key.proto = entry->ib1 & MTK_FOE_IB1_UDP ? IPPROTO_UDP
						       : IPPROTO_TCP;

	l2 = mtk_foe_entry_l2(eth, entry);
	put_unaligned_be32(l2->dest_mac_hi, info->key.da);
	put_unaligned_be16(l2->dest_mac_lo, info->key.da + 4);
	put_unaligned_be32(l2->src_mac_hi, info->key.sa);
	put_unaligned_be16(l2->src_mac_lo, info->key.sa + 4);
	info->present = BIT(CFG80211_FLOW_F_ETH_DA) |
			BIT(CFG80211_FLOW_F_ETH_SA);

	switch (type) {
	case MTK_PPE_PKT_TYPE_IPV4_HNAPT:
	case MTK_PPE_PKT_TYPE_IPV4_ROUTE:
		if (type == MTK_PPE_PKT_TYPE_IPV4_HNAPT && !rx)
			t = &entry->ipv4.new;
		else
			t = &entry->ipv4.orig;
		info->key.eth_type = htons(ETH_P_IP);
		info->key.ip_version = 4;
		info->key.src.s6_addr32[0] = cpu_to_be32(t->src_ip);
		info->key.dst.s6_addr32[0] = cpu_to_be32(t->dest_ip);

		if (type == MTK_PPE_PKT_TYPE_IPV4_ROUTE) {
			info->key.proto = t->protocol;
			break;
		}

		info->key.src_port = cpu_to_be16(t->src_port);
		info->key.dst_port = cpu_to_be16(t->dest_port);
		info->present |= BIT(CFG80211_FLOW_F_SRC_PORT) |
				 BIT(CFG80211_FLOW_F_DST_PORT);
		break;
	case MTK_PPE_PKT_TYPE_IPV6_ROUTE_3T:
	case MTK_PPE_PKT_TYPE_IPV6_ROUTE_5T:
		info->key.eth_type = htons(ETH_P_IPV6);
		info->key.ip_version = 6;
		for (i = 0; i < 4; i++) {
			info->key.src.s6_addr32[i] =
				cpu_to_be32(entry->ipv6.src_ip[i]);
			info->key.dst.s6_addr32[i] =
				cpu_to_be32(entry->ipv6.dest_ip[i]);
		}

		if (type == MTK_PPE_PKT_TYPE_IPV6_ROUTE_3T) {
			info->key.proto = entry->ipv6.protocol;
			break;
		}

		info->key.src_port = cpu_to_be16(entry->ipv6.src_port);
		info->key.dst_port = cpu_to_be16(entry->ipv6.dest_port);
		info->present |= BIT(CFG80211_FLOW_F_SRC_PORT) |
				 BIT(CFG80211_FLOW_F_DST_PORT);
		break;
	default:
		info->key.proto = 0;
		return;
	}

	info->present |= BIT(CFG80211_FLOW_F_ETH_TYPE) |
			 BIT(CFG80211_FLOW_F_IP_VERSION) |
			 BIT(CFG80211_FLOW_F_IP_SRC) |
			 BIT(CFG80211_FLOW_F_IP_DST) |
			 BIT(CFG80211_FLOW_F_PROTO);
}

static void
mtk_foe_entry_set_tid(struct mtk_eth *eth, struct mtk_foe_entry *entry, u8 tid)
{
	struct mtk_foe_mac_info *l2 = mtk_foe_entry_l2(eth, entry);

	l2->amsdu &= ~MTK_FOE_WINFO_AMSDU_TID;
	l2->amsdu |= FIELD_PREP(MTK_FOE_WINFO_AMSDU_TID, tid);
}

int mtk_foe_entry_commit(struct mtk_ppe *ppe, struct mtk_foe_entry *entry,
                         u16 timestamp, u32 orig_hash,
                         const struct mtk_ppe_wed_flow *wed)
{
	struct mtk_foe_accounting diff = {};
	struct mtk_foe_entry *hwe;
	u32 hash;
	int ret;

	if (orig_hash >= MTK_PPE_ENTRIES)
		return -EINVAL;

	if (mtk_is_netsys_v2_or_greater(ppe->eth)) {
		entry->ib1 &= ~MTK_FOE_IB1_BIND_TIMESTAMP_V2;
		entry->ib1 |= FIELD_PREP(MTK_FOE_IB1_BIND_TIMESTAMP_V2,
		                         timestamp);
	} else {
		entry->ib1 &= ~MTK_FOE_IB1_BIND_TIMESTAMP;
		entry->ib1 |= FIELD_PREP(MTK_FOE_IB1_BIND_TIMESTAMP,
		                         timestamp);
	}

	hash = orig_hash;
	hwe = mtk_foe_get_entry(ppe, hash);
	spin_lock_bh(&ppe->mib_lock);
	ret = -ENOSPC;
	if (!mtk_foe_entry_usable(hwe))
		goto out;

	if (wed->tx_index >= 0 && mtk_is_netsys_v3_or_greater(ppe->eth)) {
		struct cfg80211_flow_info info;
		u8 tid = 0;

		mtk_foe_entry_get_flow(ppe->eth, entry, false, &info);
		/* natflow has no binding skb/DSCP. Undecidable rules stay in software. */
		ret = mtk_wed_flow_prio(wed->tx_index, wed->tx_wcid, &info, -1, &tid);
		if (ret)
			goto out;
		mtk_foe_entry_set_tid(ppe->eth, entry, tid);
	}

	/* Discard the previous flow's counters before publishing a new BIND. */
	if (ppe->accounting) {
		ret = __mtk_ppe_read_mib(ppe, hash, &diff);
		if (ret)
			goto out;
	}
	if (mtk_is_netsys_v1(ppe->eth)) {
		u32 id = mtk_ppe_account_group_alloc(ppe, hash);

		*mtk_foe_entry_ib2(ppe->eth, entry) |= FIELD_PREP(MTK_FOE_IB2_PORT_AG, id);
	}
	ppe->wed_flows[hash] = *wed;
	memcpy(&hwe->data, &entry->data, ppe->eth->soc->foe_entry_size - sizeof(hwe->ib1));
	wmb();
	hwe->ib1 = entry->ib1;

	dma_wmb();

	mtk_ppe_cache_clear(ppe);

	ret = hash;
out:
	spin_unlock_bh(&ppe->mib_lock);
	return ret;
}

void mtk_foe_entry_clear_locked(struct mtk_ppe *ppe, u16 hash)
{
	struct mtk_foe_entry *hwe = mtk_foe_get_entry(ppe, hash);

	lockdep_assert_held(&ppe->mib_lock);
	if (ppe->account_groups) {
		u32 id = FIELD_GET(MTK_FOE_IB2_PORT_AG, *mtk_foe_entry_ib2(ppe->eth, hwe));
		struct mtk_ppe_account_group *ag = mtk_ppe_account_group_get(ppe, id);

		if (ag && ag->hash == hash)
			ag->generation = 0;
	}
	WRITE_ONCE(hwe->ib1, READ_ONCE(hwe->ib1) & ~MTK_FOE_IB1_STATE);
	dma_wmb();
	mtk_ppe_cache_clear(ppe);
}

void mtk_foe_entry_clear(struct mtk_ppe *ppe, u16 hash)
{
	if (hash >= MTK_PPE_ENTRIES)
		return;
	spin_lock_bh(&ppe->mib_lock);
	mtk_foe_entry_clear_locked(ppe, hash);
	spin_unlock_bh(&ppe->mib_lock);
}

static int mtk_ppe_mib_wait_busy(struct mtk_ppe *ppe)
{
	int ret;
	u32 val;

	ret = readl_poll_timeout_atomic(ppe->base + MTK_PPE_MIB_SER_CR, val,
	                                !(val & MTK_PPE_MIB_SER_CR_ST),
	                                20, MTK_PPE_WAIT_TIMEOUT_US);

	if (ret)
		dev_err(ppe->dev, "MIB table busy");

	return ret;
}

static int __mtk_ppe_read_mib(struct mtk_ppe *ppe, unsigned int hash,
			      struct mtk_foe_accounting *diff)
{
	u32 val, cnt_r0, cnt_r1, cnt_r2;
	int ret;

	val = FIELD_PREP(MTK_PPE_MIB_SER_CR_ADDR, hash) | MTK_PPE_MIB_SER_CR_ST;
	ppe_w32(ppe, MTK_PPE_MIB_SER_CR, val);

	ret = mtk_ppe_mib_wait_busy(ppe);
	if (ret)
		return ret;

	cnt_r0 = readl(ppe->base + MTK_PPE_MIB_SER_R0);
	cnt_r1 = readl(ppe->base + MTK_PPE_MIB_SER_R1);
	cnt_r2 = readl(ppe->base + MTK_PPE_MIB_SER_R2);

	if (mtk_is_netsys_v3_or_greater(ppe->eth)) {
		/* 64 bit for each counter */
		u32 cnt_r3 = readl(ppe->base + MTK_PPE_MIB_SER_R3);
		diff->bytes += ((u64)cnt_r1 << 32) | cnt_r0;
		diff->packets += ((u64)cnt_r3 << 32) | cnt_r2;
	} else {
		/* 48 bit byte counter, 40 bit packet counter */
		u32 byte_cnt_low = FIELD_GET(MTK_PPE_MIB_SER_R0_BYTE_CNT_LOW, cnt_r0);
		u32 byte_cnt_high = FIELD_GET(MTK_PPE_MIB_SER_R1_BYTE_CNT_HIGH, cnt_r1);
		u32 pkt_cnt_low = FIELD_GET(MTK_PPE_MIB_SER_R1_PKT_CNT_LOW, cnt_r1);
		u32 pkt_cnt_high = FIELD_GET(MTK_PPE_MIB_SER_R2_PKT_CNT_HIGH, cnt_r2);
		diff->bytes += ((u64)byte_cnt_high << 32) | byte_cnt_low;
		diff->packets += ((u64)pkt_cnt_high << 16) | pkt_cnt_low;
	}

	return 0;
}

int mtk_ppe_read_mib(struct mtk_ppe *ppe, unsigned int hash,
		     struct mtk_foe_accounting *diff)
{
	int ret;

	if (!ppe->accounting || hash >= MTK_PPE_ENTRIES)
		return -EINVAL;

	spin_lock_bh(&ppe->mib_lock);
	ret = __mtk_ppe_read_mib(ppe, hash, diff);
	spin_unlock_bh(&ppe->mib_lock);

	return ret;
}

int mtk_ppe_prepare_reset(struct mtk_ppe *ppe)
{
	if (!ppe)
		return -EINVAL;

	/* disable KA */
	ppe_clear(ppe, MTK_PPE_TB_CFG, MTK_PPE_TB_CFG_KEEPALIVE);
	ppe_clear(ppe, MTK_PPE_BIND_LMT1, MTK_PPE_NTU_KEEPALIVE);
	ppe_w32(ppe, MTK_PPE_KEEPALIVE, 0);
	usleep_range(10000, 11000);

	/* set KA timer to maximum */
	ppe_set(ppe, MTK_PPE_BIND_LMT1, MTK_PPE_NTU_KEEPALIVE);
	ppe_w32(ppe, MTK_PPE_KEEPALIVE, 0xffffffff);

	/* set KA tick select */
	ppe_set(ppe, MTK_PPE_TB_CFG, MTK_PPE_TB_TICK_SEL);
	ppe_set(ppe, MTK_PPE_TB_CFG, MTK_PPE_TB_CFG_KEEPALIVE);
	usleep_range(10000, 11000);

	/* disable scan mode */
	ppe_clear(ppe, MTK_PPE_TB_CFG, MTK_PPE_TB_CFG_SCAN_MODE);
	usleep_range(10000, 11000);

	return mtk_ppe_wait_busy(ppe);
}

struct mtk_ppe *mtk_ppe_init(struct mtk_eth *eth, void __iomem *base, int index)
{
	bool accounting = eth->soc->has_accounting;
	const struct mtk_soc_data *soc = eth->soc;
	struct device *dev = eth->dev;
	struct mtk_foe_entry *foe;
	struct mtk_ppe *ppe;
	struct mtk_mib_entry *mib;

	ppe = devm_kzalloc(dev, sizeof(*ppe), GFP_KERNEL);
	if (!ppe)
		return NULL;

	/* need to allocate a separate device, since it PPE DMA access is
	 * not coherent.
	 */
	ppe->base = base;
	ppe->eth = eth;
	ppe->dev = dev;
	ppe->version = eth->soc->offload_version;
	ppe->accounting = accounting;
	spin_lock_init(&ppe->mib_lock);
	if (mtk_is_netsys_v1(eth))
		ppe->account_groups = devm_kcalloc(dev, MTK_PPE_ACCOUNT_GROUPS,
						  sizeof(*ppe->account_groups), GFP_KERNEL);

	foe = dmam_alloc_coherent(ppe->dev,
	                          MTK_PPE_ENTRIES * soc->foe_entry_size,
	                          &ppe->foe_phys, GFP_KERNEL);
	if (!foe)
		return NULL;

	ppe->foe_table = foe;
	ppe->wed_flows = devm_kcalloc(dev, MTK_PPE_ENTRIES,
				      sizeof(*ppe->wed_flows), GFP_KERNEL);
	if (!ppe->wed_flows)
		return NULL;

	if (accounting) {
		mib = dmam_alloc_coherent(ppe->dev, MTK_PPE_ENTRIES * sizeof(*mib),
		                          &ppe->mib_phys, GFP_KERNEL);
		if (!mib)
			return NULL;

		memset(mib, 0, MTK_PPE_ENTRIES * sizeof(*mib));

		ppe->mib_table = mib;
	}

	mtk_ppe_debugfs_init(ppe, index);

	return ppe;
}

static void mtk_ppe_init_foe_table(struct mtk_ppe *ppe)
{
	static const u8 skip[] = { 12, 25, 38, 51, 76, 89, 102 };
	int i, k;

	memset(ppe->foe_table, 0, MTK_PPE_ENTRIES * ppe->eth->soc->foe_entry_size);

	if (!IS_ENABLED(CONFIG_SOC_MT7621))
		return;

	/* skip all entries that cross the 1024 byte boundary */
	for (i = 0; i < MTK_PPE_ENTRIES; i += 128) {
		for (k = 0; k < ARRAY_SIZE(skip); k++) {
			struct mtk_foe_entry *hwe;

			hwe = mtk_foe_get_entry(ppe, i + skip[k]);
			hwe->ib1 |= MTK_FOE_IB1_STATIC;
		}
	}
}

void mtk_ppe_update_mtu(struct mtk_ppe *ppe, int mtu)
{
	int base;
	u32 val;

	if (!ppe)
		return;

	/* The PPE checks output frame size against per-tag-layer MTU limits,
	 * treating PPPoE and DSA tags just like 802.1Q VLAN tags. The Linux
	 * device MTU already accounts for PPPoE (PPPOE_SES_HLEN) and DSA tag
	 * overhead, but 802.1Q VLAN tags are handled transparently without
	 * being reflected by the lower device MTU being increased by 4.
	 * Use the maximum MTU across all GMAC interfaces so that PPE output
	 * frame limits are sufficiently high regardless of which port a flow
	 * egresses through.
	 */
	base = ETH_HLEN + mtu;

	val = FIELD_PREP(MTK_PPE_VLAN_MTU0_NONE, base) |
	      FIELD_PREP(MTK_PPE_VLAN_MTU0_1TAG, base + VLAN_HLEN);
	ppe_w32(ppe, MTK_PPE_VLAN_MTU0, val);

	val = FIELD_PREP(MTK_PPE_VLAN_MTU1_2TAG,
			 base + 2 * VLAN_HLEN) |
	      FIELD_PREP(MTK_PPE_VLAN_MTU1_3TAG,
			 base + 3 * VLAN_HLEN);
	ppe_w32(ppe, MTK_PPE_VLAN_MTU1, val);
}

void mtk_ppe_start(struct mtk_ppe *ppe)
{
	u32 val;

	if (!ppe)
		return;

	spin_lock_bh(&ppe->mib_lock);
	if (ppe->account_groups)
		memset(ppe->account_groups, 0,
		       sizeof(*ppe->account_groups) * MTK_PPE_ACCOUNT_GROUPS);
	mtk_ppe_init_foe_table(ppe);
	spin_unlock_bh(&ppe->mib_lock);
	ppe_w32(ppe, MTK_PPE_TB_BASE, ppe->foe_phys);

	val = MTK_PPE_TB_CFG_AGE_NON_L4 |
	      MTK_PPE_TB_CFG_AGE_UNBIND |
	      MTK_PPE_TB_CFG_AGE_TCP |
	      MTK_PPE_TB_CFG_AGE_UDP |
	      MTK_PPE_TB_CFG_AGE_TCP_FIN |
	      FIELD_PREP(MTK_PPE_TB_CFG_SEARCH_MISS,
	                 MTK_PPE_SEARCH_MISS_ACTION_FORWARD_BUILD) |
	      FIELD_PREP(MTK_PPE_TB_CFG_KEEPALIVE,
	                 MTK_PPE_KEEPALIVE_DUP_CPU) |
	      FIELD_PREP(MTK_PPE_TB_CFG_HASH_MODE, 1) |
	      FIELD_PREP(MTK_PPE_TB_CFG_SCAN_MODE,
	                 MTK_PPE_SCAN_MODE_KEEPALIVE_AGE) |
	      FIELD_PREP(MTK_PPE_TB_CFG_ENTRY_NUM,
	                 MTK_PPE_ENTRIES_SHIFT);
	if (mtk_is_netsys_v2_or_greater(ppe->eth))
		val |= MTK_PPE_TB_CFG_INFO_SEL;
	if (!mtk_is_netsys_v3_or_greater(ppe->eth))
		val |= MTK_PPE_TB_CFG_ENTRY_80B;
	ppe_w32(ppe, MTK_PPE_TB_CFG, val);

	ppe_w32(ppe, MTK_PPE_IP_PROTO_CHK,
	        MTK_PPE_IP_PROTO_CHK_IPV4 | MTK_PPE_IP_PROTO_CHK_IPV6);

	mtk_ppe_cache_enable(ppe, true);

	val = MTK_PPE_FLOW_CFG_IP6_3T_ROUTE |
	      MTK_PPE_FLOW_CFG_IP6_5T_ROUTE |
	      MTK_PPE_FLOW_CFG_IP6_6RD |
	      MTK_PPE_FLOW_CFG_IP4_NAT |
	      MTK_PPE_FLOW_CFG_IP4_NAPT |
	      MTK_PPE_FLOW_CFG_IP4_DSLITE |
	      MTK_PPE_FLOW_CFG_L2_BRIDGE |
	      MTK_PPE_FLOW_CFG_IP4_NAT_FRAG;
	if (mtk_is_netsys_v3_or_greater(ppe->eth))
		val |= MTK_PPE_FLOW_CFG_IP6_NAT |
		       MTK_PPE_FLOW_CFG_IP6_NAPT |
		       MTK_PPE_FLOW_CFG_CS0_RM_ALL_IP6_IP;
	if (mtk_is_netsys_v2_or_greater(ppe->eth))
		val |= MTK_PPE_MD_TOAP_BYP_CRSN0 |
		       MTK_PPE_MD_TOAP_BYP_CRSN1 |
		       MTK_PPE_MD_TOAP_BYP_CRSN2 |
		       MTK_PPE_FLOW_CFG_IP4_HASH_GRE_KEY |
		       MTK_PPE_FLOW_CFG_IP4_MAPE |
		       MTK_PPE_FLOW_CFG_IP4_MAPT;
	else
		val |= MTK_PPE_FLOW_CFG_IP4_TCP_FRAG |
		       MTK_PPE_FLOW_CFG_IP4_UDP_FRAG;
	ppe_w32(ppe, MTK_PPE_FLOW_CFG, val);

	val = FIELD_PREP(MTK_PPE_UNBIND_AGE_MIN_PACKETS, 1000) |
	      FIELD_PREP(MTK_PPE_UNBIND_AGE_DELTA, 3);
	ppe_w32(ppe, MTK_PPE_UNBIND_AGE, val);

	val = FIELD_PREP(MTK_PPE_BIND_AGE0_DELTA_UDP, 12) |
	      FIELD_PREP(MTK_PPE_BIND_AGE0_DELTA_NON_L4, 1);
	ppe_w32(ppe, MTK_PPE_BIND_AGE0, val);

	val = FIELD_PREP(MTK_PPE_BIND_AGE1_DELTA_TCP_FIN, 1) |
	      FIELD_PREP(MTK_PPE_BIND_AGE1_DELTA_TCP, 7);
	ppe_w32(ppe, MTK_PPE_BIND_AGE1, val);

	val = FIELD_PREP(MTK_PPE_KEEPALIVE_TIME, 1) |
	      FIELD_PREP(MTK_PPE_KEEPALIVE_TIME_TCP, 1) |
	      FIELD_PREP(MTK_PPE_KEEPALIVE_TIME_UDP, 1);
	ppe_w32(ppe, MTK_PPE_KEEPALIVE, val);

	val = MTK_PPE_BIND_LIMIT0_QUARTER | MTK_PPE_BIND_LIMIT0_HALF;
	ppe_w32(ppe, MTK_PPE_BIND_LIMIT0, val);

	val = MTK_PPE_BIND_LIMIT1_FULL |
	      FIELD_PREP(MTK_PPE_BIND_LIMIT1_NON_L4, 1);
	ppe_w32(ppe, MTK_PPE_BIND_LIMIT1, val);

	val = FIELD_PREP(MTK_PPE_BIND_RATE_BIND, 30) |
	      FIELD_PREP(MTK_PPE_BIND_RATE_PREBIND, 1);
	ppe_w32(ppe, MTK_PPE_BIND_RATE, val);

	/* enable PPE */
	val = MTK_PPE_GLO_CFG_EN |
	      MTK_PPE_GLO_CFG_IP4_L4_CS_DROP |
	      MTK_PPE_GLO_CFG_IP4_CS_DROP |
	      MTK_PPE_GLO_CFG_FLOW_DROP_UPDATE;
	ppe_m32(ppe, MTK_PPE_GLO_CFG, val | MTK_PPE_GLO_CFG_TTL0_DROP, val);

	ppe_w32(ppe, MTK_PPE_DEFAULT_CPU_PORT, 0);

	if (mtk_is_netsys_v2_or_greater(ppe->eth)) {
		ppe_w32(ppe, MTK_PPE_DEFAULT_CPU_PORT1, 0xcb777);
		ppe_w32(ppe, MTK_PPE_SBW_CTRL, 0x7f);
	}

	if (mtk_is_netsys_v3_or_greater(ppe->eth)) {
		ppe_w32(ppe, MTK_PPE_SB_FIFO_DBG, MTK_PPE_SB_MED_FULL_DRP_EN);
	}

	if (ppe->accounting && ppe->mib_phys) {
		memset(ppe->mib_table, 0, MTK_PPE_ENTRIES * sizeof(struct mtk_mib_entry));
		ppe_w32(ppe, MTK_PPE_MIB_TB_BASE, ppe->mib_phys);
		ppe_m32(ppe, MTK_PPE_MIB_CFG, MTK_PPE_MIB_CFG_EN,
		        MTK_PPE_MIB_CFG_EN);
		ppe_m32(ppe, MTK_PPE_MIB_CFG, MTK_PPE_MIB_CFG_RD_CLR,
		        MTK_PPE_MIB_CFG_RD_CLR);
		ppe_m32(ppe, MTK_PPE_MIB_CACHE_CTL, MTK_PPE_MIB_CACHE_CTL_EN,
		        MTK_PPE_MIB_CACHE_CTL_EN);
	}
}

int mtk_ppe_stop(struct mtk_ppe *ppe)
{
	u32 val;
	int i;

	if (!ppe)
		return 0;

	for (i = 0; i < MTK_PPE_ENTRIES; i++) {
		struct mtk_foe_entry *hwe = mtk_foe_get_entry(ppe, i);

		hwe->ib1 = FIELD_PREP(MTK_FOE_IB1_STATE,
		                      MTK_FOE_STATE_INVALID);
	}

	mtk_ppe_cache_enable(ppe, false);

	/* disable aging */
	val = MTK_PPE_TB_CFG_AGE_NON_L4 |
	      MTK_PPE_TB_CFG_AGE_UNBIND |
	      MTK_PPE_TB_CFG_AGE_TCP |
	      MTK_PPE_TB_CFG_AGE_UDP |
	      MTK_PPE_TB_CFG_AGE_TCP_FIN |
	      MTK_PPE_TB_CFG_SCAN_MODE;
	ppe_clear(ppe, MTK_PPE_TB_CFG, val);
	if (mtk_ppe_wait_busy(ppe))
		return -ETIMEDOUT;

	/* disable offload engine */
	ppe_clear(ppe, MTK_PPE_GLO_CFG, MTK_PPE_GLO_CFG_EN);
	ppe_w32(ppe, MTK_PPE_FLOW_CFG, 0);
	return 0;
}

/* Match and update ownership under the same lock that publishes BIND entries. */
int mtk_ppe_wed_flow_update(struct mtk_ppe *ppe, int wed_index, u16 wcid,
                            const struct mtk_flow_match *match, bool idle)
{
	struct mtk_eth *eth = ppe->eth;
	u32 mask = mtk_get_ib1_ts_mask(eth);
	u32 now = mtk_r32(eth, 0x0010) & mask;
	bool changed = false;
	int best = -ENOENT;
	int hash;

	spin_lock_bh(&ppe->mib_lock);
	for (hash = 0; hash < MTK_PPE_ENTRIES; hash++) {
		struct mtk_ppe_wed_flow *wed = &ppe->wed_flows[hash];
		struct mtk_foe_entry *hwe = mtk_foe_get_entry(ppe, hash);
		u32 ib1 = READ_ONCE(hwe->ib1);
		bool hit = false;
		int rx;

		if (FIELD_GET(MTK_FOE_IB1_STATE, ib1) != MTK_FOE_STATE_BIND)
			continue;

		for (rx = 0; rx < 2 && !hit; rx++) {
			struct cfg80211_flow_info info;
			int index = rx ? wed->rx_index : wed->tx_index;
			u16 peer = rx ? wed->rx_wcid : wed->tx_wcid;

			if (index != wed_index || peer != wcid)
				continue;
			if (!match->fn) {
				hit = true;
				break;
			}
			dma_rmb();
			mtk_foe_entry_get_flow(eth, hwe, rx, &info);
			/* Routed uplink entries carry the next hop's MAC addresses. */
			if (rx)
				info.present &= ~(BIT(CFG80211_FLOW_F_ETH_SA) |
						  BIT(CFG80211_FLOW_F_ETH_DA));
			hit = match->fn(&info, rx, match->arg);
		}
		if (!hit)
			continue;
		if (idle) {
			int age = (now - (READ_ONCE(hwe->ib1) & mask)) & mask;

			if (best < 0 || age < best)
				best = age;
		} else {
			WRITE_ONCE(hwe->ib1, ib1 & ~MTK_FOE_IB1_STATE);
			changed = true;
		}
	}
	if (changed) {
		dma_wmb();
		mtk_ppe_cache_clear(ppe);
	}
	spin_unlock_bh(&ppe->mib_lock);

	return best;
}

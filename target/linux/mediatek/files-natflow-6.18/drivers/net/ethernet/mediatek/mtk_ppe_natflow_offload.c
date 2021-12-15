// SPDX-License-Identifier: GPL-2.0-only
/*
 *  Copyright (C) 2020 Felix Fietkau <nbd@nbd.name>
 */

#include <linux/kernel.h>
#include <linux/timer.h>
#include <net/netfilter/nf_flow_table.h>
#include <linux/if_ether.h>
#include <net/ipv6.h>
#include <linux/ip.h>
#include <net/flow_offload.h>
#include <net/pkt_cls.h>
#include <net/dsa.h>
#include <linux/dsa/8021q.h>
#if IS_ENABLED(CONFIG_NET_DSA_TAG_YT922X)
#include <linux/dsa/yt922x.h>
#endif
#include "mtk_eth_soc.h"
#ifdef CONFIG_NET_MEDIATEK_SOC_WED
#include "mtk_wed.h"
#endif

typedef int (*mtk_natflow_keepalive_t)(unsigned int hash, unsigned long bytes,
				       unsigned long packets, unsigned int *speed_bytes,
				       unsigned int *speed_packets, int hw, unsigned long now);

static bool mtk_ppe_account_group_bound(struct mtk_ppe *ppe, u32 id,
					struct mtk_ppe_account_group *ag)
{
	struct mtk_foe_entry *entry;

	lockdep_assert_held(&ppe->mib_lock);
	if (!ag->generation)
		return false;
	entry = mtk_foe_get_entry(ppe, ag->hash);
	if (FIELD_GET(MTK_FOE_IB1_STATE, READ_ONCE(entry->ib1)) == MTK_FOE_STATE_BIND &&
	    FIELD_GET(MTK_FOE_IB2_PORT_AG, *mtk_foe_entry_ib2(ppe->eth, entry)) == id)
		return true;
	ag->generation = 0;
	return false;
}

/* The callback consumes its speed bins and can outlive a slot reassignment. */
static void mtk_ppe_account_group_take(struct mtk_ppe_account_group *ag,
				       struct mtk_ppe_account_group *sample)
{
	*sample = *ag;
	ag->count = (struct mtk_foe_accounting) {};
	memset(ag->speed_bytes, 0, sizeof(ag->speed_bytes));
	memset(ag->speed_packets, 0, sizeof(ag->speed_packets));
}

static void mtk_ppe_account_group_report(struct mtk_ppe *ppe, u32 id,
					 struct mtk_ppe_account_group *sample,
					 mtk_natflow_keepalive_t func)
{
	struct mtk_ppe_account_group *ag = &ppe->account_groups[id];

	if (!func(sample->hash, sample->count.bytes, sample->count.packets,
		  sample->speed_bytes, sample->speed_packets, 1, jiffies))
		return;
	spin_lock_bh(&ppe->mib_lock);
	if (ag->generation == sample->generation && mtk_ppe_account_group_bound(ppe, id, ag))
		mtk_foe_entry_clear_locked(ppe, sample->hash);
	spin_unlock_bh(&ppe->mib_lock);
}

static void mtk_ppe_account_group_walk(struct timer_list *timer)
{
	struct mtk_ppe *ppe = timer_container_of(ppe, timer, ag_timer);
	unsigned long seconds = jiffies / HZ;
	unsigned int bin = (seconds / 2) % 4;
	mtk_natflow_keepalive_t func;
	u32 i;

	rcu_read_lock();
	func = rcu_dereference(ppe->eth->flow_func);
	for (i = 1; i < MTK_PPE_ACCOUNT_GROUPS; i++) {
		struct mtk_ppe_account_group *ag = &ppe->account_groups[i];
		struct mtk_ppe_account_group sample;
		struct mtk_foe_accounting diff;
		bool report = false;

		spin_lock_bh(&ppe->mib_lock);
		if (mtk_ppe_account_group_bound(ppe, i, ag)) {
			mtk_ppe_account_group_read(ppe, i, &diff);
			ag->count.bytes += diff.bytes;
			ag->count.packets += diff.packets;
			ag->speed_bytes[bin] += diff.bytes;
			ag->speed_packets[bin] += diff.packets;
			report = func && ag->reporting && ag->count.packets && !((seconds ^ i) & 1);
			if (report)
				mtk_ppe_account_group_take(ag, &sample);
		}
		spin_unlock_bh(&ppe->mib_lock);
		if (report)
			mtk_ppe_account_group_report(ppe, i, &sample, func);
	}
	rcu_read_unlock();
	mod_timer(&ppe->ag_timer, jiffies + HZ);
}

#ifdef CONFIG_NET_MEDIATEK_SOC_WED
static int
mtk_flow_get_wdma_info(struct net_device *dev, const u8 *addr,
                       struct mtk_wdma_info *info, bool rx)
{
	struct net_device_path_stack stack;
	struct net_device_path_ctx ctx = {
		.dev = dev,
		.mtk_wdma_rx = rx,
	};
	struct net_device_path *path;
	int err;

	if (!dev)
		return -ENODEV;

	ether_addr_copy(ctx.daddr, addr);
	rcu_read_lock();
	err = dev_fill_forward_path(&ctx, &stack);
	rcu_read_unlock();
	if (err)
		return err;
	if (!stack.num_paths)
		return -EOPNOTSUPP;

	path = &stack.path[stack.num_paths - 1];
	if (path->type != DEV_PATH_MTK_WDMA)
		return -EOPNOTSUPP;

	info->wdma_idx = path->mtk_wdma.wdma_idx;
	info->queue = path->mtk_wdma.queue;
	info->bss = path->mtk_wdma.bss;
	info->wcid = path->mtk_wdma.wcid;
	info->amsdu = path->mtk_wdma.amsdu;

	return 0;
}
#endif

static bool mtk_offload_dsa_uses_vlan(enum dsa_tag_protocol proto)
{
	if (proto == DSA_TAG_PROTO_MXL862_8021Q)
		return true;
#if IS_ENABLED(CONFIG_NET_DSA_TAG_YT922X)
	if (proto == DSA_TAG_PROTO_YT922X_4B)
		return true;
#endif
	return false;
}

/* Decode against the conduit's actual tag protocol, not packed VID bits. */
static int
mtk_offload_get_dsa_info(flow_offload_hw_path_t *dest, u16 *port, u16 *vid,
                         enum dsa_tag_protocol *proto)
{
	*port = dest->dsa_port;
	*vid = 0;
	*proto = DSA_TAG_PROTO_NONE;
	if (*port == 0xffff)
		return 0;

#if IS_ENABLED(CONFIG_NET_DSA)
	{
		struct dsa_port *cpu_dp = dest->dev->dsa_ptr;
		const struct dsa_device_ops *tag_ops;

		if (!cpu_dp)
			return -EOPNOTSUPP;
		tag_ops = READ_ONCE(cpu_dp->tag_ops);
		if (!tag_ops)
			return -EOPNOTSUPP;

		*proto = tag_ops->proto;
		switch (*proto) {
		case DSA_TAG_PROTO_MXL862_8021Q:
			/* Reject the old encoding and out-of-range physical ports. */
			if ((*port & BIT(15)) || !(*port & 0x1f) ||
			    (*port & 0x1f) > 16)
				return -EINVAL;
			*vid = 0xc00 | ((*port >> 5) & 0x3ff);
			*port &= 0x1f;
			return 0;
#if IS_ENABLED(CONFIG_NET_DSA_TAG_YT922X)
		case DSA_TAG_PROTO_YT922X_4B:
			if (*port > 8)
				return -EINVAL;
			*vid = yt922x_4b_port_tag(*port);
			return 0;
#endif
		case DSA_TAG_PROTO_MTK:
			return *port < MTK_DSA_USER_PORT_MAX ? 0 : -EINVAL;
		default:
			return -EOPNOTSUPP;
		}
	}
#else
	return -EOPNOTSUPP;
#endif
}

static int
mtk_offload_prepare(struct mtk_eth *eth, struct mtk_foe_entry *entry,
		    flow_offload_tuple_t *tuple, flow_offload_tuple_t *reverse,
		    flow_offload_hw_path_t *src, flow_offload_hw_path_t *dest,
		    int *ppe_idx, struct mtk_ppe_wed_flow *wed)
{
#ifdef CONFIG_NET_MEDIATEK_SOC_WED
	static const u8 wdma_ports[] = { PSE_WDMA0_PORT, PSE_WDMA1_PORT, PSE_WDMA2_PORT };
#endif
	bool native_src = src->dev->netdev_ops == &eth->netdev_ops;
	bool native_dest = dest->dev->netdev_ops == &eth->netdev_ops;
	enum dsa_tag_protocol dsa_proto;
	int pse_port = PSE_ADMA_PORT;
	u16 dsa_port, dsa_vid;
	int err;

	/* A second forwarding engine cannot name a GMAC on this PPE. */
	if ((!native_src && src->dev->netdev_ops->ndo_flow_offload) ||
	    (!native_dest && dest->dev->netdev_ops->ndo_flow_offload))
		return -EOPNOTSUPP;
	if (!(dest->flags & FLOW_OFFLOAD_PATH_ETHERNET) ||
	    (dest->flags & (FLOW_OFFLOAD_PATH_STOP | FLOW_OFFLOAD_PATH_DEL)) ||
	    ((dest->flags & FLOW_OFFLOAD_PATH_VLAN) &&
	     dest->vlan_proto != htons(ETH_P_8021Q)))
		return -EOPNOTSUPP;
	if (!is_valid_ether_addr(dest->eth_src) || !is_valid_ether_addr(dest->eth_dest))
		return -EINVAL;
	if ((dest->flags & FLOW_OFFLOAD_PATH_PPPOE) &&
	    (!dest->pppoe_sid || dest->pppoe_sid == U16_MAX))
		return -EOPNOTSUPP;
	err = mtk_offload_get_dsa_info(dest, &dsa_port, &dsa_vid, &dsa_proto);
	if (err)
		return err;

	*ppe_idx = 0;
	if (native_src) {
		struct mtk_mac *mac = netdev_priv(src->dev);

		*ppe_idx = mac->ppe_idx;
	}
	if (native_dest && !(dest->flags & FLOW_OFFLOAD_PATH_EXTDEV)) {
		if (dest->dev == eth->netdev[1])
			pse_port = PSE_GDM2_PORT;
		else if (dest->dev == eth->netdev[2])
			pse_port = PSE_GDM3_PORT;
		else
			pse_port = PSE_GDM1_PORT;
	}

	switch (tuple->l3proto) {
	case AF_INET:
		mtk_foe_entry_prepare(eth, entry, MTK_PPE_PKT_TYPE_IPV4_HNAPT,
				      tuple->l4proto, pse_port, dest->eth_src, dest->eth_dest);
		mtk_foe_entry_set_ipv4_tuple(eth, entry, false, tuple->src_v4.s_addr,
					     tuple->src_port, tuple->dst_v4.s_addr, tuple->dst_port);
		mtk_foe_entry_set_ipv4_tuple(eth, entry, true, reverse->dst_v4.s_addr,
					     reverse->dst_port, reverse->src_v4.s_addr, reverse->src_port);
		break;
	case AF_INET6:
		if (!ipv6_addr_equal(&tuple->src_v6, &reverse->dst_v6) ||
		    !ipv6_addr_equal(&tuple->dst_v6, &reverse->src_v6) ||
		    tuple->src_port != reverse->dst_port || tuple->dst_port != reverse->src_port)
			return -EOPNOTSUPP;
		mtk_foe_entry_prepare(eth, entry, MTK_PPE_PKT_TYPE_IPV6_ROUTE_5T,
				      tuple->l4proto, pse_port, dest->eth_src, dest->eth_dest);
		mtk_foe_entry_set_ipv6_tuple(eth, entry, tuple->src_v6.s6_addr32,
					     tuple->src_port, tuple->dst_v6.s6_addr32, tuple->dst_port);
		break;
	default:
		return -EAFNOSUPPORT;
	}

#ifdef CONFIG_NET_MEDIATEK_SOC_WED
	if (!native_src && !(src->flags & (FLOW_OFFLOAD_PATH_WED_DIS | FLOW_OFFLOAD_PATH_EXTDEV)) &&
	    src->dev->netdev_ops->ndo_fill_forward_path) {
		struct mtk_wdma_info info;

		if (!mtk_flow_get_wdma_info(src->dev, src->eth_dest, &info, true)) {
			if (info.wdma_idx >= ARRAY_SIZE(wdma_ports))
				return -EOPNOTSUPP;
			if (mtk_is_netsys_v2_or_greater(eth))
				*ppe_idx = info.wdma_idx;
			wed->rx_index = info.wdma_idx;
			wed->rx_wcid = info.wcid;
		}
	}
#endif
	if (*ppe_idx < 0 || *ppe_idx >= eth->soc->ppe_num || !eth->ppe[*ppe_idx])
		return -EOPNOTSUPP;

#ifdef CONFIG_NET_MEDIATEK_SOC_WED
	if (!native_dest && !(dest->flags & (FLOW_OFFLOAD_PATH_WED_DIS | FLOW_OFFLOAD_PATH_EXTDEV)) &&
	    dest->dev->netdev_ops->ndo_fill_forward_path) {
		struct mtk_wdma_info info;

		if (!mtk_flow_get_wdma_info(dest->dev, dest->eth_dest, &info, false)) {
			if (info.wdma_idx >= ARRAY_SIZE(wdma_ports))
				return -EOPNOTSUPP;
			err = mtk_wed_flow_add_nolock(info.wdma_idx);
			if (err)
				return err;
			pse_port = mtk_is_netsys_v2_or_greater(eth) ?
				   wdma_ports[info.wdma_idx] : PSE_PPE0_PORT;
			wed->tx_index = info.wdma_idx;
			wed->tx_wcid = info.wcid;
			mtk_foe_entry_set_wdma(eth, entry, info.wdma_idx, info.queue,
					       info.bss, info.wcid, info.amsdu);
		}
	}
#endif

	/* Only Ethernet RX implements the translated FORCE_CPU handoff. */
	if (pse_port == PSE_ADMA_PORT && !native_src)
		return -EOPNOTSUPP;

	if (dsa_port != 0xffff) {
		if (native_dest && pse_port != PSE_ADMA_PORT && dsa_port < MTK_DSA_USER_PORT_MAX) {
			struct mtk_mac *mac = netdev_priv(dest->dev);

			mtk_foe_entry_set_queue(eth, entry, mac->dsa_queue_base + mac->dsa_port_rank[dsa_port]);
		}
		if (mtk_offload_dsa_uses_vlan(dsa_proto)) {
			err = mtk_foe_entry_set_vlan(eth, entry, dsa_vid);
			if (err)
				return err;
		} else if (dsa_proto == DSA_TAG_PROTO_MTK) {
			mtk_foe_entry_set_dsa(eth, entry, dsa_port);
		}
	} else if (pse_port == PSE_GDM1_PORT || pse_port == PSE_GDM2_PORT) {
		mtk_foe_entry_set_queue(eth, entry, pse_port - 1);
	} else if (pse_port == PSE_GDM3_PORT) {
		mtk_foe_entry_set_queue(eth, entry, MTK_GMAC3_ID);
	} else {
		mtk_foe_entry_clear_queue(eth, entry);
	}

	if (dest->flags & FLOW_OFFLOAD_PATH_VLAN) {
		/* MT7622 also uses the full TCI for its CPU/extdev hash. */
		if (pse_port != PSE_ADMA_PORT && (dest->vlan_id & VLAN_VID_MASK) == VLAN_VID_MASK)
			return -EOPNOTSUPP;
		err = mtk_foe_entry_set_vlan(eth, entry, dest->vlan_id);
		if (err)
			return err;
	}
	if (dest->flags & FLOW_OFFLOAD_PATH_PPPOE)
		mtk_foe_entry_set_pppoe(eth, entry, dest->pppoe_sid);
	if (dest->flags & FLOW_OFFLOAD_PATH_BRIDGE)
		mtk_foe_entry_clear_ttl(eth, entry);
	return mtk_foe_entry_set_pse_port(eth, entry, pse_port);
}

int mtk_flow_offload_add(struct mtk_eth *eth, flow_offload_type_t type,
                         flow_offload_t *flow,
                         flow_offload_hw_path_t *src,
                         flow_offload_hw_path_t *dest)
{
	flow_offload_tuple_t *otuple = &flow->tuplehash[FLOW_OFFLOAD_DIR_ORIGINAL].tuple;
	flow_offload_tuple_t *rtuple = &flow->tuplehash[FLOW_OFFLOAD_DIR_REPLY].tuple;
	struct mtk_foe_entry orig, reply;
	struct mtk_ppe_wed_flow orig_wed = { .tx_index = -1, .rx_index = -1 };
	struct mtk_ppe_wed_flow reply_wed = { .tx_index = -1, .rx_index = -1 };
	int ohash, rhash, err;
	int orig_ppe_idx = 0;
	int reply_ppe_idx = 0;
	u32 timestamp;

	if (flow->flags)
		return -EINVAL;

	if (type == FLOW_OFFLOAD_DEL) {
		int i;
		rhash = (unsigned long)flow->timeout;
		ohash = rhash >> 16;
		rhash &= 0xffff;
		for (i = 0; i < eth->soc->ppe_num && eth->ppe[i] != NULL; i++) {
			mtk_foe_entry_clear(eth->ppe[i], ohash);
			mtk_foe_entry_clear(eth->ppe[i], rhash);
		}
		return 0;
	}

	if (type != FLOW_OFFLOAD_ADD)
		return -EOPNOTSUPP;
	if (!flow->priv || otuple->l3proto != rtuple->l3proto ||
	    otuple->l4proto != rtuple->l4proto)
		return -EINVAL;
	if (otuple->l4proto != IPPROTO_TCP && otuple->l4proto != IPPROTO_UDP)
		return -EOPNOTSUPP;

	ohash = flow->timeout >> 16;
	rhash = flow->timeout & 0xffff;
	if (ohash >= MTK_PPE_ENTRIES || rhash >= MTK_PPE_ENTRIES || ohash == rhash)
		return -EINVAL;
	/* RXD4 reserves this index even when the FOE table has 16K slots. */
	if (!mtk_is_netsys_v3_or_greater(eth) &&
	    (ohash == MTK_RXD4_FOE_ENTRY || rhash == MTK_RXD4_FOE_ENTRY))
		return -EINVAL;

	err = mtk_offload_prepare(eth, &orig, otuple, rtuple, src, dest,
				  &orig_ppe_idx, &orig_wed);
	if (err)
		return err;
	err = mtk_offload_prepare(eth, &reply, rtuple, otuple, dest, src,
				  &reply_ppe_idx, &reply_wed);
	if (err)
		return err;

	timestamp = mtk_r32(eth, 0x0010) & mtk_get_ib1_ts_mask(eth);

	ohash = mtk_foe_entry_commit(eth->ppe[orig_ppe_idx], &orig, timestamp, ohash, &orig_wed);
	if (ohash < 0)
		return ohash;

	rhash = mtk_foe_entry_commit(eth->ppe[reply_ppe_idx], &reply, timestamp, rhash, &reply_wed);
	if (rhash < 0) {
		mtk_foe_entry_clear(eth->ppe[orig_ppe_idx], ohash);
		return rhash;
	}

	rcu_assign_pointer(eth->flow_func, flow->priv);

	return 0;
}

static DEFINE_MUTEX(mtk_extdev_lock);
static struct mtk_eth __rcu *ppe_eth;

static int mtk_flow_offload_add_extdev(flow_offload_type_t type,
				       flow_offload_t *flow,
				       flow_offload_hw_path_t *src,
				       flow_offload_hw_path_t *dest)
{
	struct mtk_eth *eth;
	int err = -ENODEV;

	rcu_read_lock();
	eth = rcu_dereference(ppe_eth);
	if (eth)
		err = mtk_flow_offload_add(eth, type, flow, src, dest);
	rcu_read_unlock();
	return err;
}

void mtk_flow_offload_foe_delete(struct mtk_eth *eth, int ppe_idx, u16 hash)
{
	mtk_foe_entry_clear(eth->ppe[ppe_idx], hash);
}

void mtk_flow_offload_stop(struct mtk_eth *eth)
{
	/* The caller has stopped publishing flows and can sleep here. */
	rcu_assign_pointer(eth->flow_func, NULL);
	synchronize_rcu();
}

void mtk_offload_keepalive(struct mtk_eth *eth, int ppe_idx, unsigned int hash)
{
	mtk_natflow_keepalive_t func;
	struct mtk_ppe *ppe;
	int err = 0;

	if (ppe_idx < 0 || ppe_idx >= ARRAY_SIZE(eth->ppe) ||
	    ppe_idx >= eth->soc->ppe_num || !eth->ppe[ppe_idx] ||
	    hash >= MTK_PPE_ENTRIES)
		return;
	ppe = eth->ppe[ppe_idx];
	rcu_read_lock();
	func = rcu_dereference(eth->flow_func);
	if (!func)
		goto out;
	if (mtk_is_netsys_v2_or_greater(eth)) {
		struct mtk_foe_accounting diff = {};

		mtk_ppe_read_mib(ppe, hash, &diff);
		err = func(hash, diff.bytes, diff.packets, NULL, NULL, 2, jiffies);
	} else {
		struct mtk_foe_entry *entry = mtk_foe_get_entry(ppe, hash);
		struct mtk_ppe_account_group *ag, sample;
		u32 id;

		spin_lock_bh(&ppe->mib_lock);
		if (FIELD_GET(MTK_FOE_IB1_STATE, READ_ONCE(entry->ib1)) != MTK_FOE_STATE_BIND) {
			spin_unlock_bh(&ppe->mib_lock);
			goto out;
		}
		id = FIELD_GET(MTK_FOE_IB2_PORT_AG, *mtk_foe_entry_ib2(eth, entry));
		ag = mtk_ppe_account_group_get(ppe, id);
		if (ag && ag->generation && ag->hash == hash) {
			ag->reporting = true;
			mtk_ppe_account_group_take(ag, &sample);
			spin_unlock_bh(&ppe->mib_lock);
			mtk_ppe_account_group_report(ppe, id, &sample, func);
			goto out;
		}
		spin_unlock_bh(&ppe->mib_lock);
		err = func(hash, 0, 0, NULL, NULL, 1, jiffies);
	}
	if (err)
		mtk_foe_entry_clear(ppe, hash);
out:
	rcu_read_unlock();
}

int mtk_offload_check_rx(struct mtk_eth *eth, int ppe_idx, struct sk_buff *skb, u32 rxd4)
{
	unsigned int hash;

	switch (FIELD_GET(MTK_RXD4_PPE_CPU_REASON, rxd4)) {
	case MTK_PPE_CPU_REASON_KEEPALIVE_UC_OLD_HDR:
	case MTK_PPE_CPU_REASON_KEEPALIVE_MC_NEW_HDR:
	case MTK_PPE_CPU_REASON_KEEPALIVE_DUP_OLD_HDR:
		hash = FIELD_GET(MTK_RXD4_FOE_ENTRY, rxd4);
		if (hash != MTK_RXD4_FOE_ENTRY)
			mtk_offload_keepalive(eth, ppe_idx, hash);
		return -1;
	case MTK_PPE_CPU_REASON_PACKET_SAMPLING:
		return -1;
	case MTK_PPE_CPU_REASON_HIT_BIND_FORCE_CPU:
		hash = FIELD_GET(MTK_RXD4_FOE_ENTRY, rxd4);
		skb_set_hash(skb, (HWNAT_QUEUE_MAPPING_MAGIC | hash), PKT_HASH_TYPE_L4);
		skb->vlan_tci |= HWNAT_QUEUE_MAPPING_MAGIC;
		skb->pkt_type = PACKET_HOST;
		skb->protocol = eth_hdr(skb)->h_proto; /* fixup protocol */
		return 1;
	default:
		return 0;
	}
}

int mtk_offload_check_rx_v2(struct mtk_eth *eth, int ppe_idx, struct sk_buff *skb, u32 rxd5)
{
	unsigned int hash;

	switch (FIELD_GET(MTK_RXD5_PPE_CPU_REASON, rxd5)) {
	case MTK_PPE_CPU_REASON_KEEPALIVE_UC_OLD_HDR:
	case MTK_PPE_CPU_REASON_KEEPALIVE_MC_NEW_HDR:
	case MTK_PPE_CPU_REASON_KEEPALIVE_DUP_OLD_HDR:
		hash = FIELD_GET(MTK_RXD5_FOE_ENTRY, rxd5);
		if (hash != MTK_RXD5_FOE_ENTRY)
			mtk_offload_keepalive(eth, ppe_idx, hash);
		return -1;
	case MTK_PPE_CPU_REASON_PACKET_SAMPLING:
		return -1;
	case MTK_PPE_CPU_REASON_HIT_BIND_FORCE_CPU:
		hash = FIELD_GET(MTK_RXD5_FOE_ENTRY, rxd5);
		skb_set_hash(skb, (HWNAT_QUEUE_MAPPING_MAGIC | hash), PKT_HASH_TYPE_L4);
		skb->vlan_tci |= HWNAT_QUEUE_MAPPING_MAGIC;
		skb->pkt_type = PACKET_HOST;
		skb->protocol = eth_hdr(skb)->h_proto; /* fixup protocol */
		return 1;
	default:
		return 0;
	}
}

int mtk_eth_offload_init(struct mtk_eth *eth, u8 id)
{
	struct mtk_ppe *ppe = eth->ppe[id];

	if (ppe->account_groups) {
		timer_setup(&ppe->ag_timer, mtk_ppe_account_group_walk, 0);
		mod_timer(&ppe->ag_timer, jiffies + 8 * HZ);
	}
	if (mtk_is_netsys_v2_or_greater(eth) && id + 1 == eth->soc->ppe_num) {
		mutex_lock(&mtk_extdev_lock);
		if (!rcu_access_pointer(ppe_eth)) {
			rcu_assign_pointer(ppe_eth, eth);
			WRITE_ONCE(flow_offload_add_extdev, mtk_flow_offload_add_extdev);
		}
		mutex_unlock(&mtk_extdev_lock);
	}
	return 0;
}

void mtk_eth_offload_exit(struct mtk_eth *eth)
{
	struct mtk_ppe *ppe = eth->ppe[0];

	if (ppe && ppe->account_groups)
		timer_shutdown_sync(&ppe->ag_timer);

	mutex_lock(&mtk_extdev_lock);
	if (rcu_access_pointer(ppe_eth) == eth) {
		WRITE_ONCE(flow_offload_add_extdev, NULL);
		RCU_INIT_POINTER(ppe_eth, NULL);
		synchronize_net();
	}
	mutex_unlock(&mtk_extdev_lock);
}

void mtk_flow_offload_unbind_wcid(struct mtk_eth *eth, int wed_index, u16 wcid,
                                 struct mtk_flow_match *match)
{
	int i;

	for (i = 0; i < eth->soc->ppe_num; i++)
		if (eth->ppe[i])
			mtk_ppe_wed_flow_update(eth->ppe[i], wed_index, wcid, match, false);
}

int mtk_flow_offload_stats_wcid(struct mtk_eth *eth, int wed_index, u16 wcid,
				const struct mtk_flow_match *match,
				unsigned long *lastused)
{
	int i, best = -ENOENT;

	for (i = 0; i < eth->soc->ppe_num; i++) {
		int idle;

		if (!eth->ppe[i])
			continue;
		idle = mtk_ppe_wed_flow_update(eth->ppe[i], wed_index, wcid, match, true);
		if (idle >= 0 && (best < 0 || idle < best))
			best = idle;
	}

	if (best < 0)
		return best;

	*lastused = jiffies - best * HZ;
	return 0;
}

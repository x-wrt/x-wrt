/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _NET_NATFLOW_H
#define _NET_NATFLOW_H

#include <linux/etherdevice.h>
#include <linux/in.h>
#include <linux/in6.h>
#include <linux/netdevice.h>
#include <linux/netfilter/nf_conntrack_tuple_common.h>

#ifdef NATFLOW_OFFLOAD_HWNAT_FAKE

#define FLOW_OFFLOAD_PATH_ETHERNET      BIT(0)
#define FLOW_OFFLOAD_PATH_VLAN          BIT(1)
#define FLOW_OFFLOAD_PATH_PPPOE         BIT(2)
#define FLOW_OFFLOAD_PATH_DSA           BIT(3)
#define FLOW_OFFLOAD_PATH_STOP          BIT(4)
#define FLOW_OFFLOAD_PATH_EXTDEV        BIT(5)
#define FLOW_OFFLOAD_PATH_WED_DIS       BIT(6)
#define FLOW_OFFLOAD_PATH_BRIDGE        BIT(7)
#define FLOW_OFFLOAD_PATH_DEL           BIT(8)

struct flow_offload_tuple_fake {
	union {
		struct in_addr src_v4;
		struct in6_addr src_v6;
	};
	union {
		struct in_addr dst_v4;
		struct in6_addr dst_v6;
	};
	__be16 src_port;
	__be16 dst_port;
	u8 l3proto;
	u8 l4proto;
};

struct flow_offload_tuple_rhash_fake {
	struct flow_offload_tuple_fake tuple;
};

struct flow_offload_fake {
	struct flow_offload_tuple_rhash_fake tuplehash[IP_CT_DIR_MAX];
	u32 flags;
	/* Original slot in high 16 bits, reply in low 16. */
	u32 timeout;
	/* natflow keepalive callback, detached by FLOW_OFFLOAD_PATH_STOP. */
	void *priv;
};

struct flow_offload_hw_path_fake {
	struct net_device *dev;
	u32 flags;

	u8 eth_src[ETH_ALEN];
	u8 eth_dest[ETH_ALEN];
	/* ADD uses a network-order TPID and host-order VID/TCI.
	 * PATH_DEL carries two host-order slot indices in these fields.
	 */
	u16 vlan_proto;
	u16 vlan_id;
	u16 pppoe_sid;
	/* MTK/YT user port, or ((MxL VID & 0x3ff) << 5) | physical port.
	 * The conduit identifies the tag protocol; 0xffff means no DSA.
	 */
	u16 dsa_port;
};

/* Some natflow callers inspect dev even on error. Publish only a complete path. */
static inline int flow_offload_check_lower(flow_offload_hw_path_t *path,
					   flow_offload_hw_path_t *lower)
{
	int err;

	/* The device-only probe already peeled its outer VLAN and ignores
	 * returned encapsulation. An additional header needs a full path.
	 */
	if ((lower->flags & (FLOW_OFFLOAD_PATH_VLAN | FLOW_OFFLOAD_PATH_PPPOE)) &&
	    !(path->flags & (FLOW_OFFLOAD_PATH_DEL | FLOW_OFFLOAD_PATH_STOP)) &&
	    is_zero_ether_addr(path->eth_dest))
		return -EOPNOTSUPP;

	if (lower->dev->netdev_ops->ndo_flow_offload_check) {
		err = lower->dev->netdev_ops->ndo_flow_offload_check(lower);
		if (err)
			return err;
	}
	if (!(lower->flags & FLOW_OFFLOAD_PATH_DSA))
		lower->dsa_port = 0xffff;
	*path = *lower;
	return 0;
}

#endif /* NATFLOW_OFFLOAD_HWNAT_FAKE */
#endif /* _NET_NATFLOW_H */

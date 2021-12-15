// SPDX-License-Identifier: GPL-2.0-only
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
#define ETH_ALEN 6
#define BIT(i) (1U << (i))
#define READ_ONCE(x) (x)
#define IS_ENABLED(x) (x)
#define CONFIG_NET_DSA_TAG_YT922X 1
#define be16_to_cpu ntohs
#define ether_addr_copy(d, s) memcpy(d, s, ETH_ALEN)
static bool is_zero_ether_addr(const u8 *mac)
{
	static const u8 zero[ETH_ALEN];

	return !memcmp(mac, zero, ETH_ALEN);
}
#define DEV_PATH_BR_VLAN_KEEP 0
#define PPPOX_CONNECTED 1
#define SOCK_DEAD 1
#define sock_flag(sk, bit) ((sk)->dead)

struct net_device;
typedef struct flow_offload_hw_path_fake flow_offload_hw_path_t;
/* ABI */

struct net_device_ops { int (*ndo_flow_offload_check)(flow_offload_hw_path_t *); };
struct vlan_dev_priv { struct net_device *real_dev; u16 vlan_proto, vlan_id; };
enum { DSA_TAG_PROTO_MTK, DSA_TAG_PROTO_MXL862_8021Q, DSA_TAG_PROTO_YT922X_4B };
struct dsa_tag_ops { int proto; };
struct dsa_port {
	struct dsa_port *cpu_dp;
	struct dsa_tag_ops *tag_ops;
	unsigned int index, vid;
	bool filtering;
};
struct net_device {
	const struct net_device_ops *netdev_ops;
	struct vlan_dev_priv vlan;
	struct dsa_port dsa;
	struct net_device *lower;
};
#define vlan_dev_priv(d) (&(d)->vlan)
#define dsa_user_to_port(d) (&(d)->dsa)
#define dsa_user_to_conduit(d) ((d)->lower)
#define dsa_tag_8021q_standalone_vid(p) ((p)->vid)
#define dsa_port_is_vlan_filtering(p) ((p)->filtering)
struct sock { bool dead; int sk_state; };
struct ppp_channel { struct sock *private; };
struct pppox_sock {
	struct sock sk;
	struct net_device *pppoe_dev;
	struct { u8 remote[ETH_ALEN]; } pppoe_pa;
	u16 num;
};
#define pppox_sk(sk) ((struct pppox_sock *)(sk))
struct net_device_path_ctx {
	const struct net_device *dev;
	u8 daddr[ETH_ALEN];
	struct { u16 id, proto; } vlan[1];
	int num_vlans;
};
struct net_device_path { struct { int vlan_mode; } bridge; };
static int rcu_depth, bridge_mode, bridge_err;
static bool check_vid;
#define rcu_read_lock() (rcu_depth++)
#define rcu_read_unlock() (rcu_depth--)

static int br_fill_forward_path(struct net_device_path_ctx *ctx, struct net_device_path *hop)
{
	assert(rcu_depth && ctx->daddr[0] == 2);
	if (check_vid)
		assert(ctx->num_vlans == 1 && ctx->vlan[0].id == 32 &&
		       ctx->vlan[0].proto == htons(0x8100));
	hop->bridge.vlan_mode = bridge_mode;
	ctx->dev = ctx->dev->lower;
	return bridge_err;
}

/* PRODUCTION */

int main(void)
{
	const struct net_device_ops plain = {}, vlan = { vlan_dev_flow_offload_check };
	const struct net_device_ops dsa = { dsa_flow_offload_check }, bridge = { br_flow_offload_check };
	struct net_device lower = { .netdev_ops = &plain };
	struct net_device tag = { .netdev_ops = &vlan, .vlan = { &lower, htons(0x88a8), 21 } };
	struct net_device qinq = { .netdev_ops = &vlan, .vlan = { &tag, htons(0x8100), 22 } };
	struct dsa_tag_ops proto = { .proto = DSA_TAG_PROTO_MTK };
	struct dsa_port cpu = { .tag_ops = &proto };
	struct net_device user = { .netdev_ops = &dsa, .dsa = { .cpu_dp = &cpu, .index = 4 },
				   .lower = &lower };
	struct net_device br = { .netdev_ops = &bridge, .lower = &user };
	struct pppox_sock po = { .sk.sk_state = PPPOX_CONNECTED, .pppoe_dev = &tag,
				 .pppoe_pa.remote = { 2, 1, 2, 3, 4, 5 }, .num = htons(0x34a2) };
	struct ppp_channel chan = { &po.sk };
	flow_offload_hw_path_t path = { .dev = &tag, .flags = FLOW_OFFLOAD_PATH_ETHERNET };

	/* Device-only probes can arrive at the inner tag after peeling one. */
	assert(vlan_dev_flow_offload_check(&path) == -EOPNOTSUPP && path.dev == &tag);
	path.eth_dest[0] = 2;
	path.dev = &qinq;
	assert(vlan_dev_flow_offload_check(&path) == -EEXIST);
	assert(path.dev == &qinq && path.flags == FLOW_OFFLOAD_PATH_ETHERNET);
	path.dev = &tag;
	assert(!vlan_dev_flow_offload_check(&path));
	assert(path.dev == &lower && path.vlan_id == 21 && path.vlan_proto == htons(0x88a8));
	assert(path.dsa_port == 0xffff);

	path = (flow_offload_hw_path_t) { .dev = &tag, .flags = FLOW_OFFLOAD_PATH_DEL,
					  .vlan_proto = 0x1a23, .vlan_id = 0x3210 };
	assert(!vlan_dev_flow_offload_check(&path));
	assert(path.dev == &lower && path.vlan_proto == 0x1a23 && path.vlan_id == 0x3210);

	path = (flow_offload_hw_path_t) { .dev = &tag, .flags = FLOW_OFFLOAD_PATH_ETHERNET };
	assert(pppoe_flow_offload_check(&chan, &path) == -EOPNOTSUPP);
	assert(path.dev == &tag && (path.flags & FLOW_OFFLOAD_PATH_PPPOE));
	path.flags = FLOW_OFFLOAD_PATH_ETHERNET;
	path.eth_dest[0] = 2;
	assert(!pppoe_flow_offload_check(&chan, &path));
	assert(path.dev == &lower && path.pppoe_sid == 0x34a2 && path.vlan_id == 21);
	assert(!memcmp(path.eth_dest, po.pppoe_pa.remote, ETH_ALEN));
	path.dev = &br;
	path.flags = FLOW_OFFLOAD_PATH_ETHERNET;
	po.pppoe_dev = &qinq;
	assert(pppoe_flow_offload_check(&chan, &path) == -EEXIST);
	assert(path.dev == &br && path.flags == (FLOW_OFFLOAD_PATH_ETHERNET | FLOW_OFFLOAD_PATH_PPPOE));
	po.sk.sk_state = 0;
	assert(pppoe_flow_offload_check(&chan, &path) == -ENODEV);

	path = (flow_offload_hw_path_t) { .dev = &br, .eth_dest = { 2 }, .vlan_id = 32,
		.vlan_proto = htons(0x8100), .flags = FLOW_OFFLOAD_PATH_ETHERNET | FLOW_OFFLOAD_PATH_VLAN };
	check_vid = true;
	bridge_mode = 1;
	assert(br_flow_offload_check(&path) == -EOPNOTSUPP && path.dev == &br && !rcu_depth);
	bridge_mode = 0;
	bridge_err = -ENOENT;
	assert(br_flow_offload_check(&path) == -ENOENT && path.dev == &br);
	bridge_err = 0;
	assert(!br_flow_offload_check(&path) && path.dev == &lower && path.dsa_port == 4 && !rcu_depth);
	br.lower = &lower;
	path.dev = &br;
	path.flags &= ~FLOW_OFFLOAD_PATH_DSA;
	assert(!br_flow_offload_check(&path) && path.dsa_port == 0xffff);
	br.lower = &user;
	path.dev = &br;
	proto.proto = DSA_TAG_PROTO_YT922X_4B;
	user.dsa.filtering = true;
	assert(br_flow_offload_check(&path) == -EOPNOTSUPP && path.dev == &br);
	proto.proto = DSA_TAG_PROTO_MXL862_8021Q;
	user.dsa.index = 16;
	user.dsa.vid = 0xc42;
	assert(!br_flow_offload_check(&path) && path.dsa_port == ((0x42 << 5) | 16));
	path.dev = &br;
	path.flags |= FLOW_OFFLOAD_PATH_DEL;
	assert(br_flow_offload_check(&path) == -EOPNOTSUPP && path.dev == &br);
	puts("VLAN, PPPoE, bridge and DSA path admission and delete metadata passed");
	return 0;
}

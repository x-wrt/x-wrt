// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
struct mtk_foe_accounting { u64 bytes, packets; };
typedef int (*mtk_natflow_keepalive_t)(unsigned int, unsigned long, unsigned long,
				       unsigned int *, unsigned int *, int, unsigned long);
/* ABI */
#define MTK_PPE_ACCOUNT_GROUPS 3
#define MTK_FOE_STATE_BIND 2
#define MTK_FOE_IB1_STATE 3
#define MTK_FOE_IB2_PORT_AG 63
#define HZ 100
#define FIELD_GET(mask, value) ((value) & (mask))
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, val) ((x) = (val))
#define spin_lock_bh(lock) assert((*lock)++ == 0)
#define spin_unlock_bh(lock) assert(--(*lock) == 0)
#define lockdep_assert_held(lock) assert(*(lock) == 1)
#define rcu_read_lock() ((void)0)
#define rcu_read_unlock() ((void)0)
#define rcu_dereference(x) (x)
#define timer_container_of(p, timer, field) ((struct mtk_ppe *)((char *)timer - offsetof(struct mtk_ppe, field)))
#define mod_timer(timer, next) ((void)0)
#define dma_wmb() ((void)0)
#define mtk_ppe_cache_clear(ppe) ((void)0)

struct timer_list { int unused; };
struct mtk_foe_entry { u32 ib1, ib2; };
struct mtk_eth {
	mtk_natflow_keepalive_t flow_func;
	u32 regs[MTK_PPE_ACCOUNT_GROUPS][4];
};
struct mtk_ppe {
	int mib_lock;
	struct timer_list ag_timer;
	struct mtk_eth *eth;
	u32 ag_generation;
	struct mtk_ppe_account_group *account_groups;
	struct mtk_foe_entry entries[8];
};
static unsigned long jiffies;
static struct mtk_foe_entry *mtk_foe_get_entry(struct mtk_ppe *ppe, u16 hash)
{
	assert(hash < 8);
	return &ppe->entries[hash];
}
static u32 *mtk_foe_entry_ib2(struct mtk_eth *eth, struct mtk_foe_entry *entry)
{
	return &entry->ib2;
}
static u32 mtk_r32(struct mtk_eth *eth, u32 reg)
{
	unsigned int group = (reg - 0x2000) / 16, word = (reg % 16) / 4;
	u32 value;

	assert(group > 0 && group < MTK_PPE_ACCOUNT_GROUPS && word < 3);
	value = eth->regs[group][word];
	eth->regs[group][word] = 0;
	return value;
}

/* PRODUCTION */

static struct mtk_eth eth;
static struct mtk_ppe_account_group groups[MTK_PPE_ACCOUNT_GROUPS];
static struct mtk_ppe ppe = { .eth = &eth, .account_groups = groups };
static unsigned long counted;
static bool replace;

static u32 bind(u16 hash)
{
	u32 id;

	spin_lock_bh(&ppe.mib_lock);
	id = mtk_ppe_account_group_alloc(&ppe, hash);
	ppe.entries[hash] = (struct mtk_foe_entry) { MTK_FOE_STATE_BIND, id };
	spin_unlock_bh(&ppe.mib_lock);
	return id;
}

static int report(unsigned int hash, unsigned long bytes, unsigned long packets,
		  unsigned int *speed_bytes, unsigned int *speed_packets, int hw, unsigned long now)
{
	unsigned int bin = now / HZ / 2 % 4;

	assert(!ppe.mib_lock && hash == 4 && packets == 1 && bytes == 120 && hw == 1);
	assert(speed_bytes[bin] == bytes && speed_packets[bin] == packets);
	speed_bytes[bin] = speed_packets[bin] = 0;
	counted += bytes;
	if (replace) {
		spin_lock_bh(&ppe.mib_lock);
		mtk_foe_entry_clear_locked(&ppe, hash);
		spin_unlock_bh(&ppe.mib_lock);
		assert(bind(hash) == 1);
	}
	return -1;
}

int main(void)
{
	eth.flow_func = report;
	eth.regs[1][0] = 400; /* unread bytes left by an old hardware user */
	assert(bind(4) == 1 && !eth.regs[1][0]);
	assert(bind(2) == 2);
	for (jiffies = HZ; jiffies <= 30 * HZ; jiffies += HZ)
		mtk_ppe_account_group_walk(&ppe.ag_timer);
	assert(bind(6) == 0 && groups[1].hash == 4 && groups[2].hash == 2);
	groups[1].reporting = true;
	eth.regs[1][0] = 120;
	eth.regs[1][2] = 1;
	replace = true;
	mtk_ppe_account_group_walk(&ppe.ag_timer);
	assert(counted == 120 && ppe.entries[4].ib1 == MTK_FOE_STATE_BIND);
	assert(groups[1].generation && !groups[1].reporting && !groups[1].count.bytes);
	groups[1].reporting = true;
	eth.regs[1][0] = 120;
	eth.regs[1][2] = 1;
	replace = false;
	mtk_ppe_account_group_walk(&ppe.ag_timer);
	assert(counted == 240 && !ppe.entries[4].ib1 && !groups[1].generation);
	ppe.entries[2].ib1 = 0; /* hardware age-out */
	mtk_ppe_account_group_walk(&ppe.ag_timer);
	assert(!groups[2].generation && bind(7) == 1 && bind(3) == 2);
	puts("NETSYS v1 idle ownership, exhaustion, counter reuse and callback retirement passed");
	return 0;
}

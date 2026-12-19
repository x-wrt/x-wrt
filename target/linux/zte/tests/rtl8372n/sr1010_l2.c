// SPDX-License-Identifier: GPL-2.0-only
/* SR1010 lab diagnostic. Use the driver's read commands under the same
 * MDIO bus lock. Do not change forwarding, learning, or table contents.
 */
#include <linux/bitfield.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/etherdevice.h>
#include <linux/module.h>
#include <linux/of_mdio.h>
#include <linux/seq_file.h>
#include <net/dsa_zx279133_rtl8372n.h>

#include "smi.h"

static struct mdio_device *smi;
static struct dentry *snapshot;

/* The driver's port_fdb_dump only visits ports 4..7 and filters on FID.
 * Include port 8 and all learning domains. Bound time under mdio_lock.
 */
static int dump_uc(struct seq_file *s)
{
	u32 ctrl, words[3];
	u16 start = 0, entry, first = U16_MAX;
	int i, ret, restore;

	ret = rtl8372n_table_wait_ready(smi);
	if (ret)
		return ret;
	ret = rtl8372n_read_reg(smi, RTL8372N_L2_CTRL, &ctrl);
	if (ret)
		return ret;
	if (ctrl & RTL8372N_L2_ENTRY_CLEAR)
		return -EBUSY;

	for (i = 0; i < 24; i++) {
		u8 mac[ETH_ALEN];
		unsigned int port;

		entry = U16_MAX;
		ret = rtl8372n_l2_next_uc(smi, start, &entry, words);
		if ((ret == -ENOENT || ret == -EIO) &&
		    entry < start && entry == first) {
			seq_printf(s, "uc=wrap start=%u first=%u\n", start, first);
			ret = 0;
			break;
		}
		if (ret == -ENOENT) {
			ret = 0;
			break;
		}
		if (ret) {
			seq_printf(s, "cursor=%u entry=%u\n", start, entry);
			break;
		}
		if (!i)
			first = entry;
		port = (words[1] >> 30) | ((words[2] & 3) << 2);
		u64_to_ether_addr(((u64)words[1] << 32) | words[0], mac);
		seq_printf(s, "uc=%pM port=%u %s=%u static=%u index=%u raw=%08x/%08x/%08x\n",
			   mac, port, words[1] & BIT(29) ? "vid" : "fid",
			   (words[1] >> 16) & 0xfff, !!(words[2] & BIT(16)),
			   entry, words[0], words[1], words[2]);
		if (entry == RTL8372N_L2_MAX_ADDRESS)
			break;
		start = entry + 1;
	}
	if (i == 24)
		seq_puts(s, "uc=truncated\n");
	restore = rtl8372n_modify_reg(smi, RTL8372N_L2_CTRL,
				      RTL8372N_L2_READ_METHOD_MASK,
				      ctrl & RTL8372N_L2_READ_METHOD_MASK);
	return ret ?: restore;
}

static int dump_ports(struct seq_file *s)
{
	static const struct {
		const char *name;
		u16 reg;
	} regs[] = {
		{ "link", RTL8372N_LINK_STATUS },
		{ "age", RTL8372N_L2_AGE_CTRL },
		{ "flood_uc", RTL8372N_L2_UNKNOWN_UC_FLOOD },
		{ "flood_mc", RTL8372N_L2_UNKNOWN_MC_FLOOD },
		{ "flood_bc", RTL8372N_L2_BROADCAST_FLOOD },
		{ "fid_en", RTL8372N_PORT_FID_ENABLE },
		{ "fid_4_7", RTL8372N_PORT_FID_4_7 },
		{ "service", RTL8372N_SVLAN_SERVICE_PORT },
		{ "stp", RTL8372N_MSTP_STATE_BASE },
	};
	u32 value, limit;
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(regs); i++) {
		ret = rtl8372n_read_reg(smi, regs[i].reg, &value);
		if (ret)
			return ret;
		seq_printf(s, "%s=%08x ", regs[i].name, value);
	}
	seq_putc(s, '\n');
	for (i = RTL8372N_USER_PORT_MIN; i <= RTL8372N_CPU_PORT; i++) {
		ret = rtl8372n_read_reg(smi, RTL8372N_L2_LEARN_LIMIT_BASE +
					i * RTL8372N_L2_LEARN_LIMIT_STRIDE, &limit);
		if (ret)
			return ret;
		ret = rtl8372n_read_reg(smi, RTL8372N_PORT_ISOLATION_BASE +
					i * 4, &value);
		if (ret)
			return ret;
		seq_printf(s, "port=%d limit=%u raw=%08x isolation=%03x\n",
			   i, (u32)(limit & RTL8372N_L2_LEARN_LIMIT_MASK),
			   limit, (u32)(value & RTL8372N_ALL_PORT_MASK));
	}
	for (i = RTL8372N_USER_PORT_MIN; i <= RTL8372N_USER_PORT_MAX; i++) {
		u16 vid = RTL8372N_TRANSPORT_VID_BASE + i;

		ret = rtl8372n_vlan_read(smi, vid, &value);
		if (ret)
			return ret;
		seq_printf(s, "svid=%u members=%03x raw=%08x\n", vid,
			   (u32)(value & RTL8372N_VLAN_MBR_MASK), value);
	}
	return 0;
}

static int sr1010_show(struct seq_file *s, void *unused)
{
	u32 id;
	int ret;

	mutex_lock(&smi->bus->mdio_lock);
	ret = rtl8372n_read_reg(smi, RTL8372N_CHIP_ID, &id);
	if (!ret && (id >> 8) != 0x837270)
		ret = -ENODEV;
	if (!ret)
		ret = dump_ports(s);
	if (!ret)
		ret = dump_uc(s);
	mutex_unlock(&smi->bus->mdio_lock);
	if (ret)
		seq_printf(s, "error=%d\n", ret);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(sr1010);

static int __init sr1010_init(void)
{
	struct device_node *np;

	if (!of_machine_is_compatible("zte,zx279133-sr1010"))
		return -ENODEV;
	np = of_find_compatible_node(NULL, NULL, "realtek,rtl8372n");
	if (!np)
		return -ENODEV;
	smi = of_mdio_find_device(np);
	of_node_put(np);
	if (!smi)
		return -ENODEV;
	snapshot = debugfs_create_file("sr1010_l2", 0400, NULL, NULL,
				       &sr1010_fops);
	if (IS_ERR(snapshot)) {
		put_device(&smi->dev);
		return PTR_ERR(snapshot);
	}
	return 0;
}

static void __exit sr1010_exit(void)
{
	debugfs_remove(snapshot);
	put_device(&smi->dev);
}

module_init(sr1010_init);
module_exit(sr1010_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("SR1010 RTL8372N forwarding diagnostics");

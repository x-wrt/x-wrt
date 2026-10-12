#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise PON egress retirement against a prepared Airoha kernel."""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('kernel', type=Path, help='prepared Airoha kernel source directory')
kernel = parser.parse_args().kernel
driver = (kernel / 'drivers/net/ethernet/airoha/airoha_ppe.c').read_text()
start = driver.index('int airoha_ppe_remove_egress_flows(')
remove = driver[start:driver.index('\n}', start) + 2]

mock = r'''
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <linux/list.h>

struct airoha_eth { void *ppe; struct { int nelems; } flow_table; };
struct airoha_gdm_dev { struct airoha_eth *eth; };
struct airoha_flow_table_entry {
	struct airoha_gdm_dev *egress_dev;
	struct list_head gc_node;
	int retired;
};
struct rhashtable_iter { unsigned int pos; };
static struct airoha_eth eth = { .ppe = &eth, .flow_table.nelems = 3 };
static struct airoha_gdm_dev pon = { &eth }, lan = { &eth };
static struct airoha_flow_table_entry entries[3];
static struct airoha_flow_table_entry *walk[7];
static int remove_error;
#define lockdep_assert_held(x) ((void)0)
#define atomic_read(v) (*(v))
#define airoha_ppe_natflow_remove_egress(ppe, dev) 0
#define rhashtable_walk_enter(table, iter) ((iter)->pos = 0)
#define rhashtable_walk_start(iter) ((void)0)
#define rhashtable_walk_stop(iter) ((void)0)
#define rhashtable_walk_exit(iter) ((void)0)
#define IS_ERR(e) ((uintptr_t)(e) >= (uintptr_t)-4095)
#define PTR_ERR(e) ((intptr_t)(e))
#define airoha_ppe_smac_put(ppe, e) ((void)0)
#define rhashtable_remove_fast(table, node, params) ((void)0)
#define kfree(e) assert(++(e)->retired == 1)

static struct airoha_flow_table_entry *rhashtable_walk_next(struct rhashtable_iter *iter)
{
	assert(iter->pos < 7);
	return walk[iter->pos++];
}
static int airoha_ppe_foe_flow_remove_entry(void *ppe, struct airoha_flow_table_entry *e)
{
	assert(e->egress_dev == &pon);
	return remove_error;
}

/* PRODUCTION */

int main(void)
{
	for (int i = 0; i < 3; i++) {
		INIT_LIST_HEAD(&entries[i].gc_node);
		entries[i].egress_dev = i == 1 ? &lan : &pon;
	}
	walk[0] = &entries[0];
	walk[1] = &entries[1];
	walk[2] = &entries[2];
	walk[3] = (void *)(intptr_t)-EAGAIN;
	walk[4] = &entries[0];
	walk[5] = &entries[2];
	remove_error = -EIO;
	assert(airoha_ppe_remove_egress_flows(&pon) == -EIO);
	for (int i = 0; i < 3; i++)
		assert(!entries[i].retired && list_empty(&entries[i].gc_node));
	remove_error = 0;
	assert(!airoha_ppe_remove_egress_flows(&pon));
	assert(entries[0].retired && !entries[1].retired && entries[2].retired);
	puts("Airoha PON egress resize, retirement failure and retry passed");
	return 0;
}
'''
with tempfile.TemporaryDirectory(prefix='airoha-pon-') as tmp:
    source, binary = Path(tmp) / 'test.c', Path(tmp) / 'test'
    source.write_text(mock.replace('/* PRODUCTION */', remove))
    subprocess.run(shlex.split(os.environ.get('CC', 'cc')) + [
        '-std=gnu11', '-Wall', '-Werror', '-O1', '-g', '-fsanitize=address,undefined',
        '-fno-omit-frame-pointer', '-I', str(kernel / 'tools/include'),
        '-I', str(kernel / 'tools/include/uapi'), str(source), '-o', str(binary),
    ], check=True)
    subprocess.run([binary], timeout=10, check=True)

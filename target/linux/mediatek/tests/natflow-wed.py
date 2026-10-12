#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the shared natflow path, MediaTek PPE accounting and WED callbacks."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

base = Path(__file__).resolve().parent
linux = base.parent.parent


def patched_source(platform, name):
    patch = (linux / platform / 'patches-6.18' /
             '995-0001-hwnat-add-natflow-flow-offload-support.patch').read_text()
    marker = '+++ b/' + name + '\n'
    body = patch.split(marker, 1)[1].split('\n--- ', 1)[0]
    return '\n'.join(line[1:] for line in body.splitlines()
                     if line.startswith(('+', ' ')))


def function(source, signature):
    start = source.index(signature)
    end = source.index('\n}', start) + 2
    return source[start:end]


driver = base.parent / 'files-natflow-6.18/drivers/net/ethernet/mediatek'
ppe = (driver / 'mtk_ppe_natflow.c').read_text()
offload = (driver / 'mtk_ppe_natflow_offload.c').read_text()
header = (linux / 'generic/files-6.18/include/net/natflow.h').read_text()
flags = header[header.index('#define FLOW_OFFLOAD_PATH_'):header.index('struct flow_offload_tuple_fake')]


def run(mock_name, production, abi=''):
    mock = (base / mock_name).read_text().replace('/* ABI */', abi)
    with tempfile.TemporaryDirectory(prefix='natflow-wed-test-') as tmp:
        source, binary = Path(tmp) / 'test.c', Path(tmp) / 'test'
        source.write_text(mock.replace('/* PRODUCTION */', '\n'.join(production)))
        subprocess.run(shlex.split(os.environ.get('CC', 'cc')) + [
            '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
            '-O1', '-g', '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
            str(source), '-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True)


run('natflow-wed-mock.c', [
    function(ppe, 'int mtk_ppe_wed_flow_update('),
    function(offload, 'void mtk_flow_offload_unbind_wcid('),
    function(offload, 'int mtk_flow_offload_stats_wcid('),
])
run('natflow-wed-path-mock.c', [
    'static int\n' + function(offload, signature)
    for signature in ('mtk_flow_get_wdma_info(', 'mtk_offload_prepare(')
] + [function(offload, 'int mtk_flow_offload_add(')], flags)

abi = flags + function(header, 'struct flow_offload_hw_path_fake {') + ';'
lower = [function(header, 'static inline int flow_offload_check_lower(')]
for source, signature in (
        ('net/8021q/vlan_dev.c', 'static int vlan_dev_flow_offload_check('),
        ('drivers/net/ppp/pppoe.c', 'static int pppoe_flow_offload_check('),
        ('net/bridge/br_device.c', 'static int br_flow_offload_check('),
        ('net/dsa/user.c', 'static int dsa_flow_offload_check(')):
    implementations = {function(patched_source(target, source), signature)
                       for target in ('mediatek', 'ramips', 'airoha')}
    if len(implementations) != 1:
        raise AssertionError(f'{signature} differs between targets')
    lower.extend(implementations)
run('natflow-lower-path-mock.c', lower, abi)

ppe_header = patched_source('mediatek', 'drivers/net/ethernet/mediatek/mtk_ppe.h')
group = function(ppe_header, 'struct mtk_ppe_account_group {') + ';'
run('natflow-account-mock.c', [
    'static inline struct mtk_ppe_account_group *\n' +
    function(ppe_header, 'mtk_ppe_account_group_get('),
    function(ppe, 'void mtk_ppe_account_group_read('),
    function(ppe, 'static u32 mtk_ppe_account_group_alloc('),
    function(ppe, 'void mtk_foe_entry_clear_locked('),
    function(offload, 'static bool mtk_ppe_account_group_bound('),
    function(offload, 'static void mtk_ppe_account_group_take('),
    function(offload, 'static void mtk_ppe_account_group_report('),
    function(offload, 'static void mtk_ppe_account_group_walk('),
], group)

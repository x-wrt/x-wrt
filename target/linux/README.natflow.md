# 硬件转发与 natflow 后端

本表描述当前 X-Wrt 驱动允许安装的流。MediaTek、ramips、Airoha 使用 Linux 6.18 的 netdevice 回调，ZX279133 使用 Linux 7.3 的 NPPT 异步接口。无线驱动使用 [mt76 `20261217`](https://github.com/ptpt52/mt76/tree/20261217)。

本文的 natflow 源码链接指向 [`20261227`](https://github.com/ptpt52/natflow/tree/20261227)。实际构建版本以本地 `feeds/x/natflow/Makefile` 中的 `PKG_VERSION` 为准。Qualcomm PPE 和 ZTE NPPT 的回归测试已覆盖 natflow `20261227` 和 `20270101`。

| 目标与芯片 | 数据面 | 有线与无线的边界 | 建流与统计 |
| --- | --- | --- | --- |
| mediatek，MT7622、MT7623、Filogic MT7981/86/87/88 | IPv4 TCP/UDP NAPT、IPv6 TCP/UDP 五元组路由。可编码的单层 802.1Q、PPPoE 和 DSA 端口 | WED 直转要求无线驱动提供对应方向的 WDMA/WCID。原生以太网 RX 可把已翻译报文经 CPU 交给外部设备。MT7629 的 SoC 表未声明 PPE | 按入口 GMAC 或无线 RX 选择 PPE。NETSYS v1 使用共享计数组，v2/v3 使用每槽 MIB |
| ramips，MT7621 | 与 MediaTek 共用 PPE 源码，8192 槽、两路散列 | 使用 NETSYS v1 和本目标的以太网、交换机配置。其他 ramips 子目标走 Ralink 以太网驱动 | 客户端和驱动都跳过跨越 1 KiB 边界的硬件保留槽。计数组耗尽时仍可建流和保活 |
| airoha，AN7563、AN7581、AN7583 | IPv4 TCP/UDP NAPT、IPv6 TCP/UDP 路由。CPU 写入 PPE SRAM。AN7563 为 512 槽，AN7581/83 为 8192 个逻辑槽，均为四路散列 | AN7581/83 的 NPU 无线直转限受支持的 MT7992/MT7996 单链路 AP 客户端。STA、双无线端点等走软件或 extdev。PON 须有可用出口映射。EN7523 未注册 natflow 建流回调 | natflow 和原生 TC 共用带所有权的硬件槽。无线 RX 等待真实学习索引再绑定。无线输出方向只保活，不能用于精确计费 |
| zte，ZX279133 | NPPT 有线 IPv4 TCP/UDP，常规路径为 LAN ↔ WAN。单层 802.1Q 受模块开关和端口能力控制。WAN PPPoE 与业务 VLAN 同时出现时走软件 | 未打标签的不同 LAN 端口之间可显式启用实验模式。WAN ↔ WAN、IPv6 和无线走软件 | `submit` 成功表示已排队，双向安装成功后才通知 `READY`。按方向扣除线侧封装开销后上报 IP 字节数 |

## 维护时需要一起检查的接口

- **路径解析与删除。** 6.18 的三个目标从同一头文件取得路径布局。添加流时 `vlan_proto` 是网络序 TPID，`vlan_id` 是主机序 VID 或 TCI。删除时这两个字段改为正反向槽号。VLAN、PPPoE、桥及 DSA 解析失败时，调用方继续持有原设备。已连接的 PPPoE 仍会设置供 netdevice notifier 识别的标志。桥查询沿用内核的 FDB 和 PVID 决策，需要额外增删标签的出口交回软件。[公共 ABI](generic/files-6.18/include/net/natflow.h) · [natflow 路径调用方](https://github.com/ptpt52/natflow/blob/20261227/natflow_path.c) · [Linux 桥出口解析](https://github.com/torvalds/linux/blob/v6.18/net/bridge/br_device.c)
- **封装与 PPE 选择。** MediaTek 和 MT7621 使用同一个编译单元准备两个方向，拒绝无法编码的 TPID、IPv6 地址或端口翻译、外部 PPE 的 GMAC 及不可用的 bank。保留 MT7622 以完整 TCI 携带软件流索引的 CPU 路径。PPPoE 建流使用已分配的 SID 和真实对端 MAC。[共享 PPE 驱动](mediatek/files-natflow-6.18/drivers/net/ethernet/mediatek/mtk_ppe_natflow_offload.c) · [Linux MediaTek 流动作](https://github.com/torvalds/linux/blob/v6.18/drivers/net/ethernet/mediatek/mtk_ppe_offload.c) · [RFC 2516](https://www.rfc-editor.org/rfc/rfc2516.html)
- **计数归属。** NETSYS v1 每个 PPE 有 63 个可分配计数组。流空闲但 FOE 仍绑定时，原流保有计数组。回调取走独立快照，撤流前校验该组的分配代数。ZX279133 分两次读取包数与字节数，先出现的字节增量留给下一次有包的样本。[MediaTek 计数组](mediatek/files-natflow-6.18/drivers/net/ethernet/mediatek/mtk_ppe_natflow.c) · [ZTE 计数与槽位分配](zte/patches-7.3/490-net-zx279133-natflow.patch)
- **撤流与容量。** Airoha 更改 PON 映射时撤销相应出口的流，哈希表扩缩容可能让遍历重新遇到同一条目，每个条目只加入一次待撤列表。ZX279133 只在表容量不足时尝试另一种存储，间接访问出错时保留原错误。[Airoha PON 撤流](airoha/patches-6.18/994-02-net-airoha-preserve-an758x-pon-ppe-metadata.patch) · [Linux rhashtable 遍历约定](https://github.com/torvalds/linux/blob/v6.18/lib/rhashtable.c) · [ZX279133 查表与计数硬件资料](https://github.com/cnjn/zx279133_npu/blob/master/NPU_HANDBOOK.md)

Airoha 的 SRAM 访问方式可以与上游实现对照。各板的无线固件、PON 出口和计数能力以本树驱动及板测为准。[上游 CPU 直写 SRAM 的实现](https://lists.infradead.org/pipermail/linux-mediatek/2025-October/099794.html) · [本树 NPU 支持矩阵和板测项目](airoha/README.natflow-npu.md)

## 已有硬件资料、仍需后端适配的路径

- **EN7523 有线 PPE。** 本树已有独立的 PPE v1 TC 建流、学习绑定、删除和统计实现，EX530v 移植也报告了有线硬件转发。扩展 natflow 时需要将正反向软件槽映射到 v1 学习槽，并验证与 TC 共存、撤流和计数归属。AN758x 的 CPU 直写 SRAM 回调面向另一套表布局。[本树 PPE v1 实现](airoha/patches-6.18/940-01-net-airoha-extend-ppe-flow-offload-support.patch) · [EX530v 板级移植](https://github.com/laserbirdx/tplink-ex530v-openwrt)
- **MT7629。** Linux v6.18 及本树的 `mt7629_data` 都缺少卸载版本和 PPE 数量。增加这两个字段前，须确认该型号的寄存器映射、FOE 条目格式和收包描述符中的命中索引。[Linux MediaTek SoC 描述](https://github.com/torvalds/linux/blob/v6.18/drivers/net/ethernet/mediatek/mtk_eth_soc.c)
- **ZX279133 IPv6。** 社区手册报告了原厂 ACL/HGU 表上的 NAT66 实验。本树 natflow 使用独立的 IPv4 快转键和双向 NPPT 请求。增加 IPv6 需要对应的键、改写动作、计数和回收路径，并用相同微码验证双向命中。[原厂微码的 ACL/HGU 实验](https://github.com/cnjn/zx279133_npu/blob/master/NPU_HANDBOOK.md) · [当前 natflow 请求接口](https://github.com/ptpt52/natflow/blob/20261227/natflow_zte.h)

## 回归验证

在仓库根目录执行以下主机测试。第二条使用已应用 Airoha 补丁的内核树，第三条使用与固件配套的 natflow 解包源码。

```sh
python3 target/linux/mediatek/tests/natflow-wed.py
python3 target/linux/airoha/tests/natflow-pon.py "$AIROHA_KERNEL"
python3 target/linux/zte/tests/natflow-nppt.py --natflow "$NATFLOW_SRC" --require-macvlan-pppoe
```

以太网和 natflow 审核回放了 Linux 6.18.64 的 mediatek、ramips、airoha 补丁栈和 Linux 7.3.1 的 zte 补丁栈，变更的补丁均通过零 fuzz 应用。四个目标的 15 个子目标配置都通过了以太网驱动交叉编译和配套 `natflow.o` 链接。AN7563、AN7583 另验证了移除 995 后的原生驱动构建，PON 撤流回归在两种补丁组合下均通过。本轮未构建完整镜像，实机验收待完成。

变更 PPE、固件或前端版本后，板测应同时核对双向表项、出口抓包与计数。MT7622 检查索引大于 4095 的 CPU 回送，MT7621 检查空闲流恢复及计数组复用，Filogic 检查跨 bank 和 WED 切换，Airoha 检查 PON 重映射及无线撤流，ZX279133 检查第二方向安装失败后首方向的表项和最终计数。

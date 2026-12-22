# 64MiB DMA/CMA 布局实施计划：4B R1

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox syntax for tracking. User authorization and the project approval workflow govern delivery and commits.

**Goal:** 按用户已选 A 方案缩小固定 DMA 池并修复 CMA 布局，保留现有功能配置，提交可核对的 4B R1 候选。

**Architecture:** DMA 保留 `0x81400000` 起点，容量降至 32MiB；8MiB CMA 放在 `[0x83800000, 0x84000000)`。共享设备树及 Kconfig 默认容量保持一致，实际生成物用于回归验证。

**Tech Stack:** Linux 4.4 Kconfig、设备树、Python 3 标准库、GCC/DTC/fdtget、Anyka ARM 工具链。

---

设计文件：`1COM-Indoor/docs/superpowers/specs/2026-11-16-64m-stage4b-memory-design.md`。沿用用户当前工作区，目标基线和隔离构建位于 `/tmp/meiou-64m-stage4b-r1-1xkhnous`。已确认 A 的范围和媒体容量风险；候选修订仍需用户审批。

## 任务 1：保存基线和完成容量核算

- [x] 保存两个现有目标及三个原本不存在的新路径的内容、类型、模式；保存当前 57 个已修改路径。
- [x] 保存 643 个应用输入和 21 个相关依赖的内容标识；已有 4A 生成物测试 14 项通过。
- [x] 核对打包实际使用的帧缓冲模块、驱动填充公式；RGB888 主/默认影子页预算合计 5.336MiB，计 256KiB 原子池及对齐后跨度 6.789MiB，选用 8MiB CMA。
- [x] 核对 ION carveout、ramdisk 引用、升级脚本的 32MiB 上限和媒体帧数配置。

## 任务 2：先验证原生成物，再修改共享配置

新增：`AK37E_SDK_V1.05/tests/test_memory_stage4b.py`。使用真实 CPP、DTC、fdtget 和 Kconfig，覆盖 MEIOU/SAT 两份生成物。

- [x] 运行以下命令，确认旧配置在 DMA 容量、区域重叠、CMA 对齐、CMA 预算和默认容量一致性上失败，其他既有参数检查成功：

```sh
python3 AK37E_SDK_V1.05/tests/test_memory_stage4b.py
```

- [x] 仅将 `os/kernel/arch/arm/boot/dts/anycloud_ak37e.dtsi` 的四个布局常量改为：

```c
#define CMA_RESERVED_MEMORY_BASE  0x83800000
#define CMA_RESERVED_MEMORY_SIZE  0x00800000
#define DMA_RESERVED_MEMORY_BASE  0x81400000
#define DMA_RESERVED_MEMORY_SIZE  0x02000000
```

- [x] 将 `os/kernel/arch/arm/configs/anycloud_ak37e_mini_defconfig` 的默认容量改为 `CONFIG_CMA_SIZE_MBYTES=8`；保留区域对齐相关配置。
- [x] 重跑同一测试，要求所有生成物约束通过；保留修改前后日志。

## 任务 3：隔离构建和范围核对

- [x] 在审批附件目录创建独立输出目录，使用当前 Anyka 工具链生成 defconfig、编译内核、MEIOU/SAT DTB、模块和 uImage：

```sh
make -C AK37E_SDK_V1.05/os/kernel O=/tmp/meiou-64m-stage4b-r1-1xkhnous/kernel-build ARCH=arm CROSS_COMPILE=/home/leo/workspace/MEIOU_3760E/AK37E_SDK_V1.05/tools/arm-anykav500-linux-uclibcgnueabi/bin/arm-anykav500-linux-uclibcgnueabi- anycloud_ak37e_mini_defconfig
make -C AK37E_SDK_V1.05/os/kernel O=/tmp/meiou-64m-stage4b-r1-1xkhnous/kernel-build ARCH=arm CROSS_COMPILE=/home/leo/workspace/MEIOU_3760E/AK37E_SDK_V1.05/tools/arm-anykav500-linux-uclibcgnueabi/bin/arm-anykav500-linux-uclibcgnueabi- -j8 dtbs modules uImage
```

构建中若板级 DTS 的编译入口与 `bridge` 源不一致，在隔离副本复现 `build_kernel.sh` 的复制步骤，不覆盖当前工作区文件。记录实际命令、任何宿主工具适配及原有构建限制。

实际核对：内核板级 MEIOU DTS 与 `bridge` 源一致。内核构建产出 MEIOU DTB；SAT 额外使用真实 CPP 和 `dtc -H both` 生成。`-H both` 与 SDK DTC 的 legacy/ePAPR 双 phandle 格式一致。完整核对程序为附件目录的 `verify_artifacts.py`，结果为 `artifact-verification.json`。

- [x] 核对生成配置、32MiB ION 范围、8MiB CMA 范围、DTB 76KiB 和 KERNEL `0x1a9000` 分区上限。
- [x] 比较修改前后两份完整设备树，要求改变仅涉及 DMA/CMA 地址或容量。
- [x] 运行 `python3 AK37E_SDK_V1.05/tests/test_boot_stage4a.py`，并执行已有应用内存回归测试；保存结果。
- [x] 将原工作区修改、应用输入、相关依赖与基线逐项比对；将未访问目标板的运行容量验收列为缺口。

## 任务 4：审查、保存候选并提交审批

- [x] 审读实际 diff 与 ION/ramdisk/显示上下文，核对需求、内存所有权、边界、兼容性及回归风险。
- [x] 修复本阶段范围内问题并重跑受影响验证；更新本计划的完成状态。
- [x] 保存五个交付物的候选快照、完整差异、类型/模式/内容清单及机器计算的 SHA-256；检查范围内新增文件。
- [x] 输出 4B R1 六项审批报告，说明运行峰值、完整固件打包和实机验证状态，等待用户对该版本审批。

## 验证结果

- 新测试：9 项通过，覆盖两板；旧配置的五类内存约束各在两板失败，符合预期。
- 独立审查发现并关闭原子池预算遗漏：先用测试复现 32 位加影子预算超限，再按当前 RGB888 参数修正验证；其余生产配置无需改动。
- 内核、51 个模块、MEIOU DTB 和 uImage 构建成功。uImage 为 1,645,880 B，两个 CRC 正确，分区余量 94,920 B；MEIOU/SAT DTB 为 64,624 / 64,717 B。
- 每份设备树 203 个节点，分别核对 2,481 / 2,486 个属性；仅五个 DMA/CMA 属性发生变化。内核生成配置仅 `CONFIG_CMA_SIZE_MBYTES` 从 30 变为 8。
- 阶段 1、2、3 应用回归及 4A 的 14 项生成物测试通过。阶段 3 编译保留既有 `fgets` 返回值未使用警告；本阶段未改该文件。
- 57 个既有改动路径、643 个应用输入、21 个已记录依赖均与保存基线一致。抽查 FB/ION/PCM/GUI 模块 vermagic 与构建内核 `4.4.192V2.4` 一致。
- 目标板运行、DMA/CMA 实际峰值、完整固件打包与硬件升级尚未验收，按设计文档中的操作执行。

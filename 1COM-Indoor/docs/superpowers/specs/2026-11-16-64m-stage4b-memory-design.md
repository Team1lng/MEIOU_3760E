# 64MiB DMA/CMA 布局设计：4B R1

## 2026-11-27 运行期配置

MEIOU 当前交付使用 64 MiB 物理内存，固定 ION 池为 `[0x81400000, 0x82400000)` 共 16 MiB，可复用 CMA 为 `[0x82400000, 0x82c00000)` 共 8 MiB。主监看保持 1920×1080、四帧解码及 1024×600 双缓冲显示。MEIOU 启用 7 寸 IPS 屏参，SAT 的板级屏型选择由其自身 DTS 决定。以下为 11 月 16 日阶段的原设计记录。

用户已选择 A 方案并要求修改：固定 DMA 池以 32MiB 为目标收缩，同时修正 CMA 的重叠、对齐和默认容量。4A R1 的既有批准保持有效；本阶段候选代码单独审批。

## 范围

修改共享的 `anycloud_ak37e.dtsi` 和 `anycloud_ak37e_mini_defconfig`。MEIOU 与 SAT 板级设备树都继承这份布局。保持 DMA 起点、ION carveout 类型、升级 ramdisk 引用、1024×600 RGB888 显示、双缓冲和已有媒体配置。

新增生成物回归测试和实施计划。编译、候选快照与审批附件写入 `/tmp/meiou-64m-stage4b-r1-1xkhnous`。本阶段交付物为源码、测试和文档；构建产物属于验证材料。

## 根因和候选布局

原 RAM 为 `[0x80000000, 0x84000000)`，共 64MiB。DMA 固定池为 `[0x81400000, 0x83e00000)`，42MiB。原 CMA 为 `[0x83000000, 0x83100000)`，1MiB，完整落在 DMA 池内。

`rmem_cma_setup()` 按 `PAGE_SIZE << max(MAX_ORDER - 1, pageblock_order)` 校验基址及大小。当前 4KiB 页、`CONFIG_FORCE_MAX_ZONEORDER=11` 对应 4MiB 对齐，原 1MiB 大小会被拒绝。默认 CMA 容量原为 30MiB，也超过固定 DMA 预留后的整机剩余空间。

| 用途 | 半开地址范围 | 容量 |
|---|---|---|
| Linux 普通内存，尚未扣内核等 | `[0x80000000, 0x81400000)` | 20MiB |
| ION 固定 DMA 池 | `[0x81400000, 0x83400000)` | 32MiB |
| Linux 普通内存，尚未扣其他使用 | `[0x83400000, 0x83800000)` | 4MiB |
| 默认 CMA，可复用页 | `[0x83800000, 0x84000000)` | 8MiB |

DMA 保留原起点，仅减少容量。CMA 移至 RAM 顶部，与 DMA 不重叠，基址和大小均满足 4MiB 对齐。默认配置改为 `CONFIG_CMA_SIZE_MBYTES=8`，与设备树一致；区域仍带 `linux,cma-default` 和 `reusable`，固定 ION 池仍为 `ion-type=1`。

Linux 管理范围理论上由最多 22MiB 增至 32MiB，其中 8MiB 属于 CMA；普通区域为 24MiB，均尚未扣内核、模块和运行占用。CMA 的空闲可移动页可以复用，但不能把理论增加的 10MiB 描述为实际空闲内存增加量。

## 容量依据

当前打包脚本从 `rootfs/ko/external/ak_fb.ko` 安装帧缓冲模块，该副本与 `os/driver_src/ak_lcd/ak_fb.ko`、已安装 rootfs 副本内容一致。`os/driver/external/ak_fb.ko` 是另一份既有二进制；本次不改动任何驱动源码或模块。

`ak_fb.c` 的主分配为 `panel_size * (fb_type + 1) + fb_adj_size`。默认影子分配为 `panel_size + fb_adj_size`；当前启动脚本未传入 `fb_shadow`，源码默认关闭影子缓冲。

| 格式 | 驱动填充 | 主分配，按页取整 | 默认影子分配，按页取整 | 合计 |
|---|---|---|---|---|
| 1024×600 RGB888 | 31,488 B | 3,719,168 B | 1,875,968 B | 5.336MiB |

上述合计还需加上内核提前占用的空间及分配之间的对齐空隙。`arch/arm/mm/dma-mapping.c:321–396` 默认先从 CMA 分配 256KiB 原子池，当前启动配置未覆盖该大小。CMA 单次分配对齐上限为 `CONFIG_CMA_ALIGNMENT=8`，即 1MiB；主缓冲从池偏移 1MiB 开始，结束于 4.546875MiB；若启用默认影子缓冲，其从偏移 5MiB 开始，合计跨度 6.7890625MiB。

测试按实际 RGB888 参数、每次额外 64KiB 填充和上述原子池/对齐规则进行保守估算，需 6.8203125MiB，8MiB 可满足这项静态预算。其他设备 DMA 占用、加载顺序和运行碎片仍需要板测。切换为 32 位并同时启用默认影子缓冲时，按实际填充的跨度约 8.3867MiB，需要重新规划 CMA 容量。

应用的 GUI 合成面、背景 YUV 面和解码器仍通过原 ION 分配接口使用固定 DMA 池。AK37E 的 `frame_buf_num=0` 默认是 3 帧；缩略图也保留既有 2/3 帧配置。厂商解码器内部开销、并发峰值和最大连续申请未取得实机数据，因此 32MiB 是待验收的候选容量，不能宣称全部媒体场景已通过。

升级仍引用 `dma_reserved`。现有 `mount_reserve_dir.sh` 将保留区使用量限制为 32MiB，本次容量与该上限一致。挂载节点、媒体释放顺序和升级临时数据峰值仍需实机核对。

## 离线验收

1. 先运行新增测试，确认原生成物存在 42MiB DMA、CMA 重叠、CMA 未对齐及默认容量不一致。
2. 使用真实 C 预处理器、DTC 和 `fdtget` 验证 MEIOU/SAT 两份设备树生成物：64MiB RAM 边界、32MiB DMA、CMA 对齐及不重叠、ION/ramdisk 引用和显示参数。
3. 使用真实 Kconfig 生成 `.config`，核对默认 CMA 与设备树容量一致。
4. 隔离构建内核、DTB、模块和 uImage；核对产品 DTB、uImage 与既有 NOR 分区边界。
5. 复跑相关既有测试，并核对本阶段以外的 57 个原工作区修改、643 个应用输入及已记录依赖。
6. 审查最终差异，保存目标基线、候选快照、完整清单和 SHA-256，输出审批报告后保持候选稳定。

## 实机验收缺口和操作

当前没有目标板访问、启动日志或媒体内存峰值数据。离线通过不能代替以下验收：

```sh
dmesg | grep -Ei 'cma|reserved memory|overlap|alignment|framebuffer|ion|alloc|out of memory'
cat /proc/meminfo
cat /proc/ak_ion
cat /sys/module/ak_fb/parameters/fb_shadow
cat /sys/module/ak_fb/parameters/fb_shadow_dmasize
```

若驱动导出的是 `/proc/ion`，按实际节点取数；若启用了 debugfs ION 统计，同时记录 `ion/heaps` 和 `ion/clients`。每个场景同时记录 `CmaTotal/CmaFree`、`MemAvailable`、ION 剩余量/最大连续分配、RSS/PSS、帧率与切换延迟。

- 冷启动及重复重启：应无保留区重叠、CMA 初始化/分配失败；默认 CMA 总量应为 8MiB，主双缓冲应成功建立。
- 核对启动日志中的原子 DMA 池大小和实际帧缓冲地址；默认原子池为 256KiB。若启动参数覆盖 `coherent_pool` 或额外启用影子缓冲，结合其他 CMA 消费者重新核对剩余容量。
- 支持的最大分辨率及编码格式：直播、录像、回放、缩略图刷新和界面切换，覆盖实际允许的并发组合；不应出现分配失败、花屏、丢帧加剧或 OOM。
- 重复切换和长时间运行：检查 DMA/CMA 余量与碎片，不把一次成功启动作为容量证明。
- 在现有批准的硬件升级流程中检查完整固件及应用升级峰值、媒体释放顺序和新布局生效后的重启；本阶段不直接执行烧录。

发现 32MiB 媒体池容量不足时保留场景及峰值证据，提出新的候选容量并重新验证、审批；不通过减少功能或默默回退来掩盖失败。

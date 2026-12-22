# 64MiB升级链设计（阶段6）

用户2026-11-16回复“按推荐方案”：无卡OTA只升级APP，系统整包走SD，U-Boot/ENV由工厂安装64MiB版本，新的升级入口首次随工厂固件安装。保留CONFIG、DATA内设备身份、Wi-Fi和用户数据。原内存和NOR分区布局保持不变。

## 包和执行协议

使用4096字节零填充文本头＋连续分区镜像，无外层解压复制。头格式：

```text
MEIOU-UPGRADE 1
product MEIOU
chip AK3760E
layout nor16m-v1
kind app
version 20261116
files 1
APP app.sqsh4 4358144 <64个小写十六进制SHA256>
END
```

app包精确包含APP；system包按DTB、KERNEL、LOGO、USR、APP、ROOTFS顺序精确包含六项。拒绝额外/重复/缺失条目、错误硬件/布局、非法长度、非零填充、尾部多余字节、校验错误。文件名和分区名由白名单匹配，不用于构造任意路径。系统包不包括UBOOT、ENV、ENVBK、CONFIG、DATA。完整SHA256是损坏检测，不引入本阶段未约定的签名身份体系。

静态链接的/usr/sbin/meiou-upgrade提供 --check app|sd PACKAGE（成功stdout输出完整包SHA256）、--apply app|sd PACKAGE；app模式拒绝system，sd接受两种。实际/proc/mtd和MEMGETINFO必须符合已批准11分区的名称、大小、NOR类型与4KiB擦除几何；按名字查找目标，拒绝未知布局。首次擦除前打开并校验全部源数据和目标。按64KiB缓冲区读写、检查每次调用/短写、sync、读回SHA256；失败不继续后续目标。只在全成功后报告成功。实际cmdline必须恰好含mem=64M和memsize=64M。生产--apply限定从/tmp/meiou-upgrade.runtime/engine及root所有的互斥目录执行，防止误用已安装二进制直接刷写。

## 入口和运行环境

工厂安装的可信launcher负责互斥、包路径和存储检查、复制静态busybox/执行器到/tmp的独立运行目录、再次校验，停应用/守护进程，防止监督脚本重启APP。升级先用SIGTSTP暂停BusyBox init的respawn，再结束其他用户进程后执行，ROOTFS最后更新，成功使用独立busybox直接重启；破坏性操作失败保持维护环境，不报告成功、不继续刷写。活动看门狗持有者会在停止进程前被拒绝；进程停止后、首次擦除前，受控--watchdog-off通过Anyka专用ioctl明确停用可能遗留的看门狗，失败不进入刷写。APP更新不依赖SD，OTA下载前检查包上限、/tmp余量与MemAvailable，下载逐块核对offset/长度/写入结果，完成后检查准确总长与下载结果，再调用可信launcher。

SD包留在实际已挂载的/mnt/tf文件系统，禁止回退到/tmp的完整解包。旧/mnt/tf/firmware只识别其中唯一的带清单升级包；散文件不再直接擦写。APP、SDK打包入口调用同一主机Python构建器，明确选择app/system文件，避免旧platform内容混入。原update.sh兼容入口仅转交已安装的可信launcher，不执行旧刷写逻辑。

CONFIG首次工厂安装新的app.sh，后续现场保留该分区；入口脚本主要放在ROOTFS的/sbin内，静态引擎放在USR的/usr/sbin内且刷写前复制到/tmp，后续可通过系统包更新。

## 验证与边界

主机测试用临时普通文件模拟MTD、注入擦除/短写/读回错误；生产二进制不暴露测试设备替换接口。覆盖完整前置校验、零擦除拒绝、失败停止、APP模式拒绝系统包、保留五类分区、并发下载和入口行为。编译真实ARM静态执行器及整个APP，更新工厂文件系统打包内容并检查分区余量。设备冷启动、媒体资源释放、实际擦写、掉电恢复仍需实机验证；单系统布局不提供掉电原子回滚，旧固件不支持直接读取新格式。

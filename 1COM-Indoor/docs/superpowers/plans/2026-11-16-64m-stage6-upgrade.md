# 64MiB升级链实施计划

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development or superpowers:executing-plans; execute without intermediate user checkpoints. No commits are authorized.

**Goal:** 修复APP OTA与SD系统升级，预检失败零擦写、执行失败停止，保留启动链和设备数据。

**Architecture:** 4096字节白名单清单＋分区镜像；统一静态C预检/刷写引擎，可信工厂launcher，OTA有界下载器。具体头协议和范围见同日期stage6设计文档。

**Tech Stack:** C99/POSIX/Linux MTD ioctls、Python3主机构建器、BusyBox shell、Anyka交叉编译器。

---

### 任务1：包构建器与静态刷写引擎
- 文件：新增AK37E_SDK_V1.05/upgrade/meiou/及tests/test_upgrade_engine.py。
- [ ] 写测试并运行`python3 -B AK37E_SDK_V1.05/tests/test_upgrade_engine.py`确认缺失功能失败。有效app/system包、损坏最后分区/重复目标/保护分区/截断/错误几何须在任何erase前拒绝，IO失败不得继续下一项。
- [ ] 实现`build_package.py --kind app|system --version VERSION --input-dir DIR --output FILE`，写临时文件后原子发布；实现静态`meiou-upgrade --check app|sd FILE`及`--apply app|sd FILE`。测试分支仅在主机测试编译标志下启用，生产不允许替代MTD路径。
- [ ] 运行相同测试，交叉编译并确认ELF静态ARM，评估增量尺寸。

### 任务2：可信启动入口及工厂安装
- 文件：rootfs/utils/sbin/meiou-upgrade-launch、meiou-sd-upgrade；两份app.sh；四份update.sh兼容入口和flash/update.nor.sh；make_image.sh。
- [ ] 写tests/test_upgrade_launch.py，使用临时命令替身验证模式/路径/空间/失败退出，禁止测试访问真实/proc和/dev。
- [ ] 实现先校验、复制运行环境、互斥和停止监督进程；系统升级保留独立运行环境。所有成功标志只在完成读回后写。
- [ ] 工厂构建编译安装引擎并同步入口；脚本语法及主机行为测试通过。

### 任务3：OTA下载与旧C入口
- 文件：新增1COM-Indoor/src/api/upgrade/下载模块，修改tuya_sdk.c、layout/upgrade_firmware.c；新增tests/test_upgrade_download.c和.py。
- [ ] 先测试乱序/重复/总长不符/写入失败/下载失败/空间不足/并发触发。
- [ ] 涂鸦回调使用下载上下文检查完整写入和最终长度，仅成功下载才启动已安装launcher；不再执行包内脚本。
- [ ] 旧C入口只启动SD统一入口，不保留任意散文件擦写代码。
- [ ] 单元测试通过并交叉编译应用。

### 任务4：打包集成和总验证
- 文件：1COM-Indoor/upgrade/make_image.sh、SDK/make_anykaos.sh、新设计/计划。
- [ ] APP包只含APP，系统包精确含六个允许分区，测试注入旧环境等杂项不进入包。
- [ ] 审查最终实际diff、独立规格与质量复核，修复发现。
- [ ] 隔离构建应用和工厂文件系统；检查ROOTFS等容量及新包结构；运行受影响回归。
- [ ] 保存本阶段全部新增/修改文件的基线、快照、完整diff、类型/模式/SHA256和六项审批报告；稳定候选等待用户审批。

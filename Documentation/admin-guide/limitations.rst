========
已知限制
========

平台
====

PCI 设备 BAR 使用独立映射窗口，但设备仍可能受 CPU 物理地址位数、
BAR 描述及缓存别名规则限制。64 TiB 直映射窗口是设计上限，
实际可分配量还受固件拓扑及元数据限制。
活动 EFI amd64 交接的固件表须同时通过 EFI 内存描述符覆盖及当前页表
身份映射的证明；内核自行退出启动服务后仍保留此证明。启动服务已在交接前
结束时，描述符本身不能证明高地址身份映射；i386 入口只建立前 4 GiB 的
身份映射，无法证明可达的固件表和平台身份信息会报告不可用。
GPU 支持限于已实现的设备与能力，不等于通用 Linux DRM 驱动兼容。

系统挂起
========

``/sys/power/state`` 提供 ``freeze`` 和 ``mem``，``mem`` 使用
``/sys/power/mem_sleep`` 中的 ``s2idle`` 模式。写入挂起状态前同步本机存储，
唤醒后写入才返回。可通过键盘按键或平台可用的 ACPI 事件唤醒。
该模式保持 ACPI S0，并继续处理内核事件。当前不支持 ACPI S3、休眠到磁盘或
平台专属的 S0ix 低功耗驻留配置。

接口与测试
==========

驱动 API 保留 168 字节历史前缀，当前版本 2 的总长为 304 字节；追加字段
由独立夹具校验，旧版本描述符在初始化前拒绝。原始 golden 不重生成，
不修改音频支持清单掩盖失败。部分旧 fixture 与总测试存在
独立失败，定向测试通过不能称为完整 ABI 或 POSIX 认证。
CPU 统计精度仍为 10 ms，不包含独立 IRQ、softirq、iowait 和完整子进程统计。

资源限制接口接受 Linux 定义的全部 16 个编号。``RLIMIT_CPU`` 和
``RLIMIT_NICE`` 已执行；Linux 本身不执行 ``RLIMIT_RSS`` 与 ``RLIMIT_LOCKS``。
``RLIMIT_MSGQUEUE``、``RLIMIT_RTTIME``、``RLIMIT_RTPRIO`` 和 ``RLIMIT_CORE``
当前只保留、报告并继承配置，分别因为 POSIX 消息队列、实时调度或 core
文件生成功能尚未实现而没有作用。其余限制的执行范围见
``Documentation/core-api/resource-limits.rst``。

========
启动契约
========

固件与交接
==========

同一 kernel.sys 包含 Multiboot2 BIOS 32 位入口与 EFI64 入口。
BIOS 入口检查 CPU 能力、建立页表与栈后进入共享 64 位内核。
解析交接数据时检查边界、对齐、长度和溢出；EFI 信息指针保留完整宽度。
固件、GRUB 与模块载荷需满足该协议，本仓不生成 ISO 或安装引导器。

根分区
======

设备发现后解析显式 ``root=PARTUUID=...``，匹配唯一 GPT 分区身份。
畸形、缺失或重复请求拒绝自动回退；连接顺序不能替代指定身份。
旧自动发现行为与显式选择是不同路线。内核映像和引导模块的内存范围
在物理内存管理初始化前保留，不能当作可重用空闲页。

名为 ``initramfs`` 的 Multiboot2 模块可包含 Linux ``newc`` 或 ``crc`` CPIO
成员。默认启用 ``CONFIG_RD_GZIP`` 和 ``CONFIG_RD_ZSTD``，允许用 gzip 或
Zstandard 压缩，也支持与原始 CPIO 成员拼接。解码的数据按块写入私有 tmpfs，
归档完整解包并通过校验后才挂载为初始根文件系统。

日志
====

内核日志使用 ``[启动后秒数] [等级] [组件] 消息`` 格式。默认保留 INFO、WARN、ERROR 和
FATAL。常见的进程启动、退出、回收及硬件缺席记录仅在 DEBUG 下输出。``debug`` 或 ``loglevel=8`` 开启
DEBUG，``quiet`` 等效于 ``loglevel=4``。``loglevel=N`` 接受 0–8，输出优先级数值小于 N 的记录。FATAL 和
panic 始终保留紧急输出。

``log=screen,serial`` 是默认值。可用 ``log=screen`` 或 ``log=serial`` 只选一个日志目标，也可用
``log=none`` 关闭常规内核日志。``logcolor=0`` 关闭普通日志颜色。``bootlog-pause=1``
在启动检查点等待输入。``syscall-trace=/path/prefix`` 为匹配的程序启用系统调用诊断。

COM1 使用 115200 波特、8N1。早期启动和 panic 使用有界轮询。进入用户态后，内核日志和控制台镜像进入 32 KiB 发送队列，由 IRQ4
批量填充 UART FIFO，定时器负责兜底。队列为 WARN 和 ERROR 预留空间。积压清空后，串口报告丢弃的日志和控制台镜像数量。直接写入
``/dev/ttyS0`` 时，阻塞写等待可用空间，非阻塞写在无法接收任何字节时返回 ``EAGAIN``。关闭或重启系统前会尝试发送队列中的数据。

文字控制台使用现有 framebuffer 字形、pitch 和原生 RGB 转换，可处理带行间填充的帧缓冲。
可见文本在普通内存中绘制、滚动并更新光标，随后只向显存写入变动区域。
分配失败时使用直接绘制。panic 使用直接绘制以避免进入常规显示锁。

当 ``reliefos.direct_root=1`` 与明确的 ``root=PARTUUID=...`` 同时存在时，
内核优先尝试用内置驱动挂载 ext4 根。成功后直接执行真实根的 init，
把 ESP 和 ``/boot`` 的挂载交给用户态。无法挂载指定 ext4 根时加载预置
initramfs。未设置该选项时采用常规启动顺序。

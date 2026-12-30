========
启动契约
========

固件与交接
==========

同一 rntImage 包含 Multiboot2 BIOS 32 位入口与 EFI64 入口。
BIOS 入口检查 CPU 能力、建立页表与栈后进入共享 64 位内核。
解析交接数据时检查边界、对齐、长度和溢出；EFI 信息指针保留完整宽度。
固件、GRUB 与模块载荷需满足该协议，本仓不生成 ISO 或安装引导器。

根分区
======

设备发现后解析显式 ``root=PARTUUID=...``，匹配唯一 GPT 分区身份。
畸形、缺失或重复请求拒绝自动回退；连接顺序不能替代指定身份。
内核映像和引导模块的内存范围
在物理内存管理初始化前保留，不能当作可重用空闲页。

名为 ``initramfs`` 的 Multiboot2 模块可包含 Linux ``newc`` 或 ``crc`` CPIO
成员。默认启用 ``CONFIG_RD_GZIP`` 和 ``CONFIG_RD_ZSTD``，允许用 gzip 或
Zstandard 压缩，也支持与原始 CPIO 成员拼接。解码的数据按块写入私有 tmpfs，
归档完整解包并通过校验后才挂载为初始根文件系统。存在 initramfs 时，
内核先执行归档内的 init。无 initramfs 时，内核可按 PARTUUID 挂载 GPT
上的 ext2、ext3 或 ext4 分区。后续文件系统和运行时目录由用户态管理。

日志
====

控制台默认使用 Linux printk 的文本形式，例如
``[    1.023456] usb: xHCI controller ready``。时间为启动后经过的秒数，精确到微秒。
内核把各级别的消息先写入同一日志环。默认控制台级别为 7，只显示优先级数值低于
7 的消息。``quiet`` 等效于 ``loglevel=4``，``debug`` 等效于 ``loglevel=8``。
``ignore_loglevel`` 让控制台显示各级别。紧急错误另有串口输出路径。

``printk.time=0`` 隐藏控制台及旧 syslog 文本中的时间戳，``/dev/kmsg`` 仍返回
结构化时间。``console_msg_format=syslog`` 在控制台每行加上数字优先级，例如
``<6>[    1.023456] ...``。使用 ``dmesg`` 读取日志环，使用 ``journalctl -k -b``
查看由 systemd-journald 收集的本次启动日志。

``log=screen,serial`` 是默认值。可用 ``log=screen`` 或 ``log=serial`` 只选一个日志目标，也可用
``log=none`` 关闭常规控制台日志。``logcolor=1`` 可给警告和错误加色。``bootlog-pause=1``
在启动检查点等待输入。``syscall-trace=/path/prefix`` 为匹配的程序启用系统调用诊断。

COM1 使用 115200 波特、8N1。早期启动和 panic 使用有界轮询。进入用户态后，内核日志和控制台镜像进入 32 KiB 发送队列，由 IRQ4
批量填充 UART FIFO，定时器负责兜底。队列为 WARN 和 ERROR 预留空间。积压清空后，串口报告丢弃的日志和控制台镜像数量。直接写入
``/dev/ttyS0`` 时，阻塞写等待可用空间，非阻塞写在无法接收任何字节时返回 ``EAGAIN``。关闭或重启系统前会尝试发送队列中的数据。

文字控制台使用现有 framebuffer 字形、pitch 和原生 RGB 转换，可处理带行间填充的帧缓冲。
可见文本在普通内存中绘制、滚动并更新光标，随后只向显存写入变动区域。
分配失败时使用直接绘制。panic 使用直接绘制以避免进入常规显示锁。

全宽文字区在普通内存中按整行轮转，保留上方的启动 Logo 和屏幕底部余量。
连续的前台 TTY 输出在同一时钟节拍内产生多次滚屏时，后续刷新合并到下一节拍。
常规键盘回显和 VT 切换立即呈现。VGA 文本模式只更新发生变化的字符单元和光标寄存器。

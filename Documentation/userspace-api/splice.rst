==============================
管道页面传输与 splice 系列调用
==============================

``splice``、``tee`` 和 ``vmsplice`` 使用 Linux x86_64 系统调用 ABI。
这三个接口属于 Linux 扩展。普通管道读写继续采用 POSIX 的访问模式、
``PIPE_BUF`` 原子写、EOF、``EPIPE`` 和 ``SIGPIPE`` 规则。

接口与数据方向
==============

``splice(fd_in, off_in, fd_out, off_out, len, flags)`` 至少需要一端为管道
或命名 FIFO。两个管道之间移动页面引用，部分页面保留独立的字节范围。
普通文件、memfd、已打开的块设备和受支持的 socket 可与管道双向传输。
``/dev/zero`` 支持双向传输，``/dev/full`` 支持输入，``/dev/null`` 支持输出。
具体文件系统与协议继续执行其读写、权限、只读挂载、封印和资源限制。

``tee(fd_in, fd_out, len, flags)`` 要求两个不同的管道，复制页面引用并
保留输入数据。目标管道拥有独立的读取游标，源端关闭、读取或调整容量后，
目标仍持有自己的页面引用。向共享尾页追加普通数据时保持各自的字节范围。

``vmsplice(fd, iov, nr_segs, flags)`` 向可写管道发布用户页面引用，
从可读管道复制数据到用户 iovec。每次调用导入一次向量元数据，最多
1024 个 iovec，总传输量限制为 Linux ``MAX_RW_COUNT``。
页面引用在解除映射、生产者退出、fork 和 tee 后持续有效。
调用方应在消费者完成读取后复用或修改输入内存。

普通文件与 socket 传输
======================

普通文件采用保留的 VFS/OFD 身份，支持隐式共享文件位置与显式 64 位偏移。
显式偏移由调用读取并在结束时更新，共享文件位置由隐式偏移路径推进。
管道上的非空偏移返回 ``ESPIPE``，socket 上的显式偏移返回 ``EINVAL``，
追加方式打开的输出返回 ``EINVAL``。memfd 写入执行 inode 级封印检查。

UNIX 流与 TCP 支持双向传输。UNIX 数据报、顺序包、UDP、packet 和 netlink
使用各协议的消息读写入口。消息输入根据请求长度与空闲管道槽共同限制
接收范围，超出范围的部分遵循协议的截断语义。消息输出每次聚合最多
16 个管道页面片段，保持同次发送的消息边界。协议的消息长度上限与
网络路径限制仍适用。

页面传输使用独立的引用所有者。管道间的 splice、tee 和用户页面发布
复用页面引用，文件及协议后端按现有读写入口传输数据。
普通管道使用页面槽，部分消费的页面仍占用一个槽，``FIONREAD`` 返回
实际未读字节数，``F_GETPIPE_SZ`` 返回槽容量对应的字节数。
``F_SETPIPE_SZ`` 按页面槽检查缩容条件。

等待、信号与错误
================

四个 Linux 标志 ``SPLICE_F_MOVE``、``SPLICE_F_NONBLOCK``、
``SPLICE_F_MORE`` 和 ``SPLICE_F_GIFT`` 均被接受。MOVE、MORE 和 GIFT
作为优化提示处理。未知标志返回 ``EINVAL``。

splice 和 tee 的管道侧等待结合 ``SPLICE_F_NONBLOCK`` 与相应 OFD 的
``O_NONBLOCK``。vmsplice 的管道侧等待采用 ``SPLICE_F_NONBLOCK``。
UNIX 流输入同时采用该标志与 OFD 状态，TCP 和消息输入采用 OFD 状态，
socket 输出采用 OFD 状态。暂时没有数据或空间时，非阻塞路径返回
``EAGAIN``，阻塞路径等待就绪、信号或协议超时。

等待期间保留原始 OFD、导入的 iovec、偏移快照和未发布页面。
另一个线程执行 close 或 dup2 后，已开始的调用继续使用原始打开对象。
取消和退出排空未完成的后端 I/O，再释放页面与描述符引用。
输入消费和输出发布分别保留管道槽，防止等待期间重复消费或覆盖。

已完成的数据以正数短传输返回，调用方应继续处理剩余范围。
进度提交按页面或后端实际接受的字节数推进。跨 iovec 的目标故障
遵循 Linux 的页面片段提交边界，用户缓冲区可能已有部分写入。
无进度的可中断等待返回 ``EINTR``，适用的 ``SA_RESTART`` 调用可以重启。
显式偏移在传输后失去可写性时可返回 ``EFAULT``，已接受的数据仍已提交。

成功传输产生 inode 访问和修改通知。splice 先报告输出 ``IN_MODIFY``，
再报告输入 ``IN_ACCESS``，tee 按输入访问、输出修改的顺序报告。
中断、偏移发布故障与清理共享一次通知所有权。

验证入口
========

内核根 Makefile 构建生产内核和静态原生 ABI 探针::

    make O=out/splice-test all splice-probe

探针位于 ``out/splice-test/tools/tests/splice_probe``，可在 Linux 与
ReliefNT 上运行同一二进制。它覆盖页面槽、COW、解除映射、生产者退出、
memfd 封印、文件偏移、消息边界、socket 背压、信号重启、描述符复用、
inode 通知及混合操作队列模型。

宿主 ``splice`` 套件使用实际传输与管道代码，注入提供者等待、短 I/O、
取消、分配失败、页面引用和同步重试，并在 O0 与 O2 下执行 ASan/UBSan。
相关管道、描述符和 shmem 套件由 ``make test-host`` 的显式清单选择。
虚拟机镜像与 Linux 对照启动编排由 ReliefOS 父仓维护。

接口细节参考 `Linux splice 手册 <https://man7.org/linux/man-pages/man2/splice.2.html>`_、
`tee 手册 <https://man7.org/linux/man-pages/man2/tee.2.html>`_ 和
`vmsplice 手册 <https://man7.org/linux/man-pages/man2/vmsplice.2.html>`_。

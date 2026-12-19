========================
Landlock 文件系统隔离
========================

接口与授权
==========

``CONFIG_SECURITY_LANDLOCK`` 默认启用。ReliefNT 实现 Linux Landlock ABI 3，
版本查询返回 3。Landlock 是 Linux 扩展，使用原生 x86-64 系统调用号和
``linux/landlock.h`` 导出的结构及位定义。

``landlock_create_ruleset()`` 创建带 ``FD_CLOEXEC`` 的读写规则集描述符。
属性至少包含八字节 ``handled_access_fs``；未知的非零尾部返回 ``E2BIG``，
未知权限位返回 ``EINVAL``，空权限集返回 ``ENOMSG``。
``landlock_add_rule()`` 的 ``LANDLOCK_RULE_PATH_BENEATH`` 接受真实路径描述符，
包括 ``O_PATH``。规则固定 inode 及提供者引用，硬链接别名使用相同身份。

``landlock_restrict_self()`` 要求已设置 ``PR_SET_NO_NEW_PRIVS``，或持有当前
用户命名空间的 ``CAP_SYS_ADMIN``。成功安装不可变快照，仅约束调用线程。
同层规则与祖先目录授权取并集，已安装各层取交集。修改原规则集只影响后续安装。
最多安装十六层，超限返回 ``E2BIG``，分配失败保留原域及引用。

文件系统语义
============

支持 ABI 1 的执行、读写、目录枚举、创建与移除权限，ABI 2 的 ``REFER``，
以及 ABI 3 的 ``TRUNCATE``。未列入 handled 集的操作保留原有授权。
规则使用实际路径和挂载祖先，不用显示名称、字符串前缀或符号链接文本授权。
符号链接目标、脚本和 ELF 解释器分别按最终 inode 检查。

``REFER`` 默认拒绝跨目录 rename 和 link；显式处理并授权后，移动仍不得增加
任一层的继承权限。同目录操作继续检查普通创建、移除权限。
``RENAME_EXCHANGE`` 检查两个方向。字符设备 0:0 的 whiteout 使用 ``MAKE_REG``，
其余字符和块设备分别使用对应设备权限。

``O_PATH``、元数据查询和 ``access()`` 保留 Linux 的 Landlock 语义。
既有打开文件描述保留原权限。``TRUNCATE`` 在打开时捕获，后续 ``ftruncate()``
沿用该权限，dup、fork 和 ``SCM_RIGHTS`` 传递同一描述时继续保留。
路径 truncate 和 ``O_TRUNC`` 按当前沙箱检查。

生命周期与进程边界
==================

fork、clone 和 exec 继承调用线程的不可变域，关闭规则集描述符不撤销沙箱。
各线程可独立收紧权限。ptrace、``process_vm_*()`` 和 procfs 的跨进程授权
要求目标位于调用者的域或其后代；同线程组的普通访问沿用原权限。
受限任务的挂载拓扑修改返回 ``EPERM``。

当前 ABI 不提供网络规则、设备 ioctl 权限和 signal/abstract-UNIX scope。
Landlock 对 chmod 等元数据修改的覆盖遵循该 ABI。应用隔离还需结合只读挂载、
命名空间、能力与 :doc:`seccomp`。调用方应查询实际 ABI，并核对所需权限是否可用。

验证入口
========

``tools/test_landlock.py`` 在 ASan/UBSan 下运行生产策略、系统调用与 VFS 源码。
``make O=<输出目录> landlock-probe`` 构建静态原生探针，能够在 Linux 和
ReliefNT 运行。完整系统的无磁盘 QEMU 编排由 ReliefOS 父仓持有。

上游契约见 `Linux Landlock 手册 <https://docs.kernel.org/userspace-api/landlock.html>`_。

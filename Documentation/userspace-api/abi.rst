===============
系统调用与 UAPI
===============

约定
====

x86_64 使用 Linux syscall 编号与寄存器约定，未知接口返回 ENOSYS。
公开线协议位于 include/uapi，headers_install 由 configs/header-export.list
控制；私有 task、页表和驱动状态不导出为用户 ABI。固定宽度、长度、版本、
边界和负 errno 都是接口契约的一部分。

vDSO 的 ELF 符号版本、辅助向量、vvar 邻接映射及时间读取均有专用测试。
不支持的时钟或条件继续走真实 syscall，不返回猜测值。

x86_64 vDSO 在 ``LINUX_2.6`` 下导出 ``__vdso_time`` 和 ``time``。
它与 ``time`` 系统调用使用相同的实时时钟整秒值，可选地向非空指针写回该值。
vDSO 直接读取 vvar，即使没有可用的高精度时钟源也不执行系统调用。

兼容
====

公开头保留实际支持的兼容名称，旧用户库不能伪装成新 SONAME。
只实现的接口才可视为可用；头文件存在不能代替完整运行认证。
接口修改同步内核、导出头、用户态包装、消费者和必要验证，不以更新 golden
替代布局或语义审查。

POSIX 定时器
============

``timer_create()`` 创建由线程组共享的定时器，并为每个定时器保留通知所需的
信号队列空间。预留计入调用者实际 UID 的 ``RLIMIT_SIGPENDING``，耗尽时返回
``EAGAIN``。支持 ``CLOCK_REALTIME``、``CLOCK_MONOTONIC``、``CLOCK_BOOTTIME``、
``CLOCK_TAI`` 及进程、线程 CPU 时钟。内核通过 ``SI_TIMER`` 传递通知值和超期次数。
子进程通过 ``fork()`` 启动时拥有空的定时器集合，成功的 ``execve()`` 会删除旧定时器。
CPU 时钟及定时器到期检查使用当前调度节拍。

``setitimer()`` 和 ``getitimer()`` 支持 ``ITIMER_REAL``、``ITIMER_VIRTUAL``、
``ITIMER_PROF``。后两者分别累计线程组的用户 CPU 时间及用户与内核 CPU 时间，到期发送
``SIGVTALRM`` 与 ``SIGPROF``。这三类间隔定时器跨 ``execve()`` 保留，子进程不继承。

``nanosleep()`` 与 ``clock_nanosleep()`` 以所选时钟的完整纳秒时间比较截止值。
调度节拍决定何时再次检查，调用只在达到截止值时成功。相对实时时钟睡眠使用
单调时钟，绝对实时时钟睡眠每个节拍检查时钟调整。信号中断相对睡眠时，
可返回精确到纳秒表示的剩余时间。绝对睡眠不写入剩余时间参数。

timerfd 时钟
============

``timerfd_create()`` 支持 ``CLOCK_REALTIME``、``CLOCK_MONOTONIC`` 和
``CLOCK_BOOTTIME``，接受 ``TFD_CLOEXEC`` 与 ``TFD_NONBLOCK``。绝对截止时间
按创建时选定的时钟解释，周期到期累计可读次数。``timerfd_settime()`` 的
``it_value`` 为零时解除定时器，包括 ``TFD_TIMER_ABSTIME`` 模式。

``CLOCK_REALTIME`` 的相对定时器按单调时间运行。绝对定时器随实时时钟跳变
调整剩余时间。使用 ``TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET`` 时，
跳变会使描述符可读，下一次读取返回 ``ECANCELED``。取消仍待处理时用同样
的标志重新设定，系统调用会应用新期限并返回 ``ECANCELED``。

``CLOCK_BOOTTIME`` 使用现有启动时间时钟，当前与单调时钟共用计时来源。
官方 systemd 的 DHCP 重传定时器通过该接口运行。

openat2 路径解析
================

resolve 掩码在 VFS 中按实际目录、挂载和链接逐步检查。
``RESOLVE_BENEATH`` 拒绝绝对路径和越过 dirfd 的父目录，``RESOLVE_IN_ROOT`` 将 dirfd 用作临时根。
``RESOLVE_NO_XDEV`` 拒绝跨越挂载点，包括 bind mount。禁用链接的标志仍允许
``O_PATH | O_NOFOLLOW`` 获取末尾链接自身的描述符。

``RESOLVE_CACHED`` 可使用有效的 tmpfs 名称缓存。遇到需要查找或重新验证的组件，
或者请求创建、截断文件时，调用立即向用户态返回 ``EAGAIN``。

按任务选择 uname 系统名
========================

``<reliefos/prctl.h>`` 提供以下不需要特权的 ``prctl`` 扩展：

* ``RELIEFOS_PR_SET_UNAME_LINUX``（``0x52550001``）：arg2 为 0 或 1，
  关闭或开启当前任务的 Linux 系统名；arg3、arg4、arg5 必须为零。
* ``RELIEFOS_PR_GET_UNAME_LINUX``（``0x52550002``）：所有参数为零，
  返回当前选择 0 或 1。

非法值及非零保留参数返回 EINVAL，状态不变。新任务默认使用 ReliefNT；
fork、vfork、clone 复制调用任务的选择，exec 保留选择。已经存在的其他任务
不受影响，线程也可独立设置该值。该开关仅将 ``uname(2)`` 返回的
``sysname`` 改为 Linux，其余字段、UTS 命名空间状态及 procfs 均不改变。
使用标准 libc prctl 包装或原始系统调用均可；不改变 personality 数值语义。

孤儿进程接管
============

``PR_SET_CHILD_SUBREAPER`` 的第二个参数为非零时启用，为零时清除。
``PR_GET_CHILD_SUBREAPER`` 将当前状态（0 或 1）写入第二个参数指向的用户态
``int``。不需要特权。同一进程内的线程共享该状态；fork 和创建新进程的 clone
不继承该状态，exec 保留。

创建子进程的线程退出时，若其进程仍有活动线程，则不改变子进程的可见父进程。
最后一个活动线程退出后，最近的仍存活且已启用接管的祖先进程成为新父进程；
没有这种祖先则回退到 PID 1。新父进程可等待被接管的子进程，并按 SIGCHLD 规则
接收退出通知。独立 PID 命名空间见 :doc:`pid-namespaces`。

广播进程信号
============

``kill(-1, sig)`` 按 Linux 语义遍历每个用户进程一次。PID 1 和调用者的整个线程组
跳过，其他进程分别检查 UID、目标用户空间的 ``CAP_KILL`` 以及同会话 ``SIGCONT``
权限。信号 0 只作探测。信号携带 ``SI_USER``、发送进程 ID 和按接收者用户空间
映射的发送者真实 UID。没有候选进程时返回 ``ESRCH``。

ext 文件系统 ACL
================

ext2、ext3 和 ext4 支持 ``system.posix_acl_access`` 与
``system.posix_acl_default``。路径和描述符的 xattr 调用使用 Linux ACL 编码。
文件所有者或具有相应权限的进程可以设置和删除 ACL。访问检查应用命名用户、
命名组、补充组和 ACL 掩码。``chmod`` 同步调整访问 ACL 的权限类别。
新 inode 从父目录继承默认 ACL，并按请求的模式限制权限。父目录没有默认 ACL
时，inode 创建使用调用者的 ``umask``。新目录同时继承默认 ACL。

创建挂载命名空间
================

``unshare(CLONE_NEWNS)`` 为调用任务复制挂载树并隐含 ``CLONE_FS``；显式同时
传入两位也是有效的。``unshare(CLONE_FS)`` 只取消 root、cwd 和 umask 的共享，
不复制挂载树。零标志不改变状态。不支持的标志（包括 64 位参数的未知高位）
返回 ``EINVAL``，不会部分应用请求。

``clone()`` 和 ``clone3()`` 的 ``CLONE_NEWNS`` 只为子任务复制挂载树，不能与
``CLONE_FS`` 同用，否则返回 ``EINVAL``。单独创建挂载命名空间要求当前
用户空间中有效的 ``CAP_SYS_ADMIN``，没有该能力时返回 ``EPERM``。

新旧挂载树共享文件内容。root 和 cwd 保留原目录身份，既有打开文件不会被重新
绑定。显式目录 FD 可以解析相对路径，即使它仍属于另一个挂载命名空间。解析
沿 FD 的原挂载附件，并在其存活时沿原图跟随子挂载；仍检查目录搜索权限和
``openat2()`` 的解析限制。未指定 ``RESOLVE_IN_ROOT`` 时，绝对路径不使用
目录 FD。新图由创建者的当前用户空间拥有。相同 owner 的快照保留共享传播；
跨 owner 时 shared 转为 slave，只接收原上游事件，并锁定继承的覆盖关系和
只读、nosuid、nodev、noexec、atime 限制。可用 ``MS_REC | MS_PRIVATE``
使子树停止传播。

创建用户命名空间
================

``clone()`` 和 ``clone3()`` 的 ``CLONE_NEWUSER`` 为子任务建立独立用户空间，
不能与 ``CLONE_FS`` 或 ``CLONE_THREAD`` 组合。``unshare(CLONE_NEWUSER)``
在当前任务建立用户空间并隐含取消文件系统状态共享；允许同时指定 ``CLONE_FS``
或 ``CLONE_THREAD``，活动多线程组返回 ``EINVAL``。

创建者的有效 UID 和 GID 必须在其当前用户空间有映射，真实 root 必须等于当前
挂载树的根，否则返回 ``EPERM``。最多嵌套 32 层，超过时返回 ``ENOSPC``。
新空间初始 UID/GID 映射为空，通过 :doc:`procfs` 的映射文件建立映射。

内部 UID/GID、补充组和 no_new_privs 保留。新空间内 permitted、effective 和
bounding 能力集包含全部已支持能力，inheritable、ambient 和 securebits 清零。
能力按空间作用域检查，新空间内能力作用于本空间及后代。unshare 保留 dumpability
与父死亡信号。准备失败保留原凭据、文件系统共享状态及进程发布状态。
组合 ``CLONE_NEWUSER | CLONE_NEWNS`` 以新用户空间作为新挂载图 owner，
使用新空间的能力完成挂载图创建；候选空间或快照准备失败均整体回滚。

``chroot()`` 要求调用者在当前用户命名空间拥有有效的 ``CAP_SYS_CHROOT``，
不要求初始用户命名空间的能力。目录查找及搜索权限先于能力检查，能力本身不
绕过目录权限。成功只替换文件系统状态中的 root，不改变 cwd；失败两者均保留。

UTS 命名空间与主机名
====================

``clone()`` 和 ``clone3()`` 的 ``CLONE_NEWUTS`` 为子任务复制调用者当前的
hostname 和 NIS domainname，``unshare(CLONE_NEWUTS)`` 为调用任务创建同样的
副本。新空间由调用者当前用户空间拥有，同时指定 ``CLONE_NEWUSER`` 时由新建
用户空间拥有。单独创建 UTS 空间要求当前用户空间的 ``CAP_SYS_ADMIN``，缺少
时返回 ``EPERM``。普通 fork 和未指定 ``CLONE_NEWUTS`` 的 clone 共享原 UTS
空间。UTS 创建可与 ``CLONE_FS`` 共享并用，单独 unshare UTS 保留文件系统共享。

``uname()`` 的 ``nodename`` 和 ``domainname`` 来自调用任务的 UTS 空间。
``sethostname()`` 和 ``setdomainname()`` 要求该 UTS 空间 owner 用户空间的
``CAP_SYS_ADMIN``，缺少时返回 ``EPERM``。长度为 0 至 64 字节，超出返回
``EINVAL``。名称按长度复制，保留换行及内嵌 NUL，尾部补零。

``/proc/sys/kernel/hostname`` 和 ``/proc/sys/kernel/domainname`` 的权限为
``0644``，归全局 UID/GID 0 所有。写打开及每次写入要求调用者的全局有效 UID
为 0，缺少时返回 ``EACCES``，该判断独立于 fsuid 和 DAC capabilities，执行权限
检查返回 ``EACCES``。写入按当时调用者的 UTS 空间立即生效，已经打开
或经 dup、fork 继承的 FD 也使用实际写入者的当前空间。只读 proc 挂载或只读
bind 挂载上的写入返回 ``EROFS``。

这两个 sysctl 读取名称至首个 NUL，并追加换行。写入最多保留 64 字节的名称，
在首个换行或 NUL 处停止并补零，成功时报告接受的输入字节数。零长度写入保留
名称。它们与 ``uname()`` 及主机名系统调用访问同一份 UTS 名称。

当前位置超过名称末尾时，写入保留名称并报告接受的输入字节数，文件偏移仍按通用
文件 I/O 规则推进。此处尚未实现 Linux strict sysctl 对忽略写入保留偏移的行为。

创建网络命名空间
================

``clone()`` 和 ``clone3()`` 的 ``CLONE_NEWNET`` 为子任务建立独立网络空间，
``unshare(CLONE_NEWNET)`` 为调用任务建立独立网络空间。单独创建要求当前用户
空间的 ``CAP_SYS_ADMIN``，缺少时返回 ``EPERM``。同时指定 ``CLONE_NEWUSER``
时，新网络由候选用户空间拥有。普通 fork 及未指定该标志的 clone 共享原网络。

新网络仅包含默认 down 的 ``lo``，置为 up 时配置回环地址。接口、路由、IPv6
协议状态和套接字匹配按网络隔离。已有套接字保留创建时的网络，任务切换后也
继续使用该网络。单独创建或切换网络保留文件系统共享状态。组合创建先准备全部
候选状态，准备失败保留原空间、凭据、路径和进程发布状态。内部生命周期和已
实现网络范围见 :doc:`../core-api/mount-namespaces`。

``RTM_NEWLINK`` 支持嵌套的 ``IFLA_INFO_KIND="veth"`` 和 ``VETH_INFO_PEER`` 来创建
一对虚拟以太网接口。可通过网络命名空间 FD 或 PID 指定端点所在网络，也可移动既有
端点。创建和移动需要源网络及目标网络 owner 的 ``CAP_NET_ADMIN``。两个端点均为
up 时可双向传输以太网帧。删除任一端点或销毁其中一个网络会移除整对接口。

加入命名空间
============

``setns(fd, 0)`` 和 ``setns(fd, CLONE_NEWNS)`` 接受以普通只读方式打开的
``/proc/<pid>/ns/mnt`` 句柄。调用者需要当前用户空间中有效的 ``CAP_SYS_ADMIN``
和 ``CAP_SYS_CHROOT``，以及目标挂载图 owner 的 ``CAP_SYS_ADMIN``，否则
返回 ``EPERM``。仍与其他任务共享 ``CLONE_FS``
状态时返回 ``EINVAL``。

切换后 root 和 cwd 均为目标挂载图的可见根，已有 FD 和 umask 保持不变。句柄
仍可在原进程退出或切换命名空间后使用。

``setns(fd, 0)`` 和 ``setns(fd, CLONE_NEWUSER)`` 接受普通只读的
``/proc/<pid>/ns/user`` 句柄。加入当前用户空间、存在活动的同组线程或与其他
任务共享文件系统状态时返回 ``EINVAL``。调用者需要目标用户空间的
``CAP_SYS_ADMIN``，否则返回 ``EPERM``。所属空间的祖先无法通过这项权限检查。

成功加入用户空间后，全局 UID/GID、补充组、no_new_privs、root、cwd 和 umask
保留。permitted、effective 和 bounding 包含全部已支持能力，inheritable、
ambient 和 securebits 清零。作用域权限增加时清除父死亡信号并限制可转储状态。
检查失败保留原凭据与文件系统状态。

``setns(fd, 0)`` 和 ``setns(fd, CLONE_NEWUTS)`` 接受普通只读的
``/proc/<pid>/ns/uts`` 句柄。调用者需要当前用户空间和目标 UTS owner 用户
空间两侧的 ``CAP_SYS_ADMIN``，缺少时返回 ``EPERM``。切换允许共享
``CLONE_FS`` 状态，root、cwd 和 umask 保留。句柄持有目标 UTS 空间的引用，
目标进程退出或切换空间后仍可使用。

``setns(fd, 0)`` 和 ``setns(fd, CLONE_NEWNET)`` 接受普通只读的
``/proc/<pid>/ns/net`` 句柄。调用者需要当前用户空间和目标网络 owner 用户
空间两侧的 ``CAP_SYS_ADMIN``，缺少时返回 ``EPERM``。成功后替换任务网络
引用，root、cwd、umask 和已有套接字的创建网络保留。允许共享 ``CLONE_FS``，
句柄继续保留目标网络，权限或类型检查失败时保留调用者原网络。

无效 FD 或 ``O_PATH`` FD 返回 ``EBADF``。非 nsfs FD、类型不匹配和不支持的
类型返回 ``EINVAL``。当前支持 mount、user、UTS、network、PID 和 IPC 句柄，pidfd 和 nsfs 句柄的 bind
mount 仍未接通。参见 :doc:`../core-api/mount-namespaces`。

nsfs 句柄提供元数据与 ioctl。写入方式或带 ``O_TRUNC`` 的打开返回 ``EPERM``，
``O_PATH`` 忽略这些打开标志。普通 FD 的标量、定位和向量读返回 ``EINVAL``，
写返回 ``EBADF``，合法 ``whence`` 的 ``lseek()`` 返回 ``ESPIPE``。
``NS_GET_NSTYPE`` 按实际句柄返回 ``CLONE_NEWNS``、``CLONE_NEWUSER``、
``CLONE_NEWUTS``、``CLONE_NEWNET``、``CLONE_NEWPID`` 或 ``CLONE_NEWIPC``。
``FIONREAD`` 写回零，不支持的
namespace ioctl 返回 ``ENOTTY``。``O_PATH`` FD 可用于元数据查询，但不能
读写、定位或执行 ioctl。

bind mount
==========

``mount(source, target, NULL, MS_BIND, NULL)`` 支持非递归目录与文件绑定。
源和目标必须同为目录或同为非目录，不匹配时返回 ``ENOTDIR``。普通文件、
设备和 FIFO 等非目录对象可以相互作为源或目标。新挂载保留源的实际 inode、
父链和文件系统生命周期，继承源挂载的只读、nosuid、nodev 等策略。
``/proc/self/mountinfo`` 的 root 字段报告源
在文件系统内的路径；命名空间路径、``..`` 和 chroot 边界按新挂载计算。
源文件系统在绑定仍存在时不能正常卸载，解绑不销毁源文件系统。

``MS_BIND | MS_REC`` 还会复制源目录下的挂载拓扑，对非目录源则只绑定该对象。
子挂载在目的树中拥有新的
挂载 ID 和独立策略，但仍共享各自的源 inode 和文件系统。源目录之外的挂载和
unbindable 子树不复制。准备失败时目的树和现有挂载保持原样。

bind、bind-remount、move、传播类型修改及卸载要求挂载图 owner 的
``CAP_SYS_ADMIN``。继承自其他 owner 的覆盖挂载不能单独移动或卸载，普通与
lazy unmount 均返回 ``EINVAL``。非递归 bind 遗漏锁定子挂载返回 ``EINVAL``，
递归 bind 剪除锁定的 unbindable 子树返回 ``EPERM``。新 bind 根与跨 owner
传播的新根允许整树摘除，后代的覆盖锁继续有效。

``mount(NULL, target, NULL, MS_BIND | MS_REMOUNT | MS_RDONLY, NULL)``
只更新目标挂载点的策略，不读取源、类型或文件系统选项。源挂载、子挂载和共享
文件系统保持原样。省略 atime 选项时保留原策略；共享文件系统只读时，清除
挂载点的只读标志不会使其可写。

清除继承的只读、nosuid、nodev、noexec，或改变锁定的 atime 选择时，返回
``EPERM``，保留附件策略。新建 tmpfs/devpts 使用调用者用户空间作为文件系统
owner。proc、sysfs 和 cgroup2 分别使用 PID、网络和 cgroup 空间的 user owner。
块后端和 devtmpfs 使用初始用户空间 owner。共享后端 remount 要求文件系统
owner 的 ``CAP_SYS_ADMIN``，bind 别名保留同一 owner。

只读转换在目标挂载上仍有以写入模式打开的普通文件时返回 EBUSY，且不改变策略。
dup、fork 和文件映射持有的同一打开文件描述也会延续这项限制。其他挂载上的写者
或仅持有 O_PATH 不会阻止此转换。

文件挂载的目标本身是挂载根，也可独立重新挂载、移动和卸载。移动时源挂载根
与目标必须同为目录或同为非目录，不匹配返回 ``EINVAL``。卸载后目标重新显示
被覆盖的原对象；原 inode、挂载 ID 和访问策略在移动期间保持不变。

文件系统上下文和游离挂载
========================

``fsopen("tmpfs", FSOPEN_CLOEXEC)`` 创建文件系统上下文，捕获打开者的用户
空间作为文件系统 owner。``fsopen``、``fsmount`` 和 ``move_mount`` 要求
挂载图 owner 的 ``CAP_SYS_ADMIN``。``fsconfig`` 的 ``FSCONFIG_SET_STRING`` 接受现有 tmpfs
选项，包括 ``size``、``nr_blocks``、``nr_inodes``、``mode``、``uid`` 和
``gid``。``FSCONFIG_SET_FLAG`` 接受 ``ro`` 和 ``rw``。
``FSCONFIG_CMD_CREATE`` 要求上下文 owner 的 ``CAP_SYS_ADMIN``，使用已设置
选项创建文件系统，创建失败可重试。
上下文由打开文件描述持有，dup 或 fork 后共享，最后一个引用释放时清理。

tmpfs、devtmpfs、devpts 的 ``uid/gid`` 和 proc 的 ``gid`` 在 mount、remount
或 ``FSCONFIG_SET_STRING`` 时按实际写入者的用户空间转换为全局 ID。tmpfs
和 devtmpfs 还要求该 ID 能在文件系统 owner 空间表示。十进制输入支持前导零，
未映射、溢出或无效 ID 返回 ``EINVAL``。上下文保存转换后的值，CREATE 和
RECONFIGURE 使用这些值；参数写入只要求有效上下文描述符，失败保留原配置。

由 ``mount(2)`` 或文件系统上下文创建的 tmpfs 实例，以及启动时的
``/dev/shm``，不占用磁盘卷槽。不同实例使用不同的匿名设备号；``stat`` 和
mountinfo 报告同一设备号，绑定挂载则沿用原实例的设备号。最后的挂载和
inode 引用释放且相关缓存回收后，设备号才能重用。

tmpfs 支持最长 255 字节的路径分量。 ``statfs`` 报告该上限，
``getdents`` 和 ``getdents64`` 返回完整名称。旧 ReliefOS 目录接口只枚举固定字段
可以容纳的名称。

``fsopen("proc", FSOPEN_CLOEXEC)`` 捕获打开者的当前 PID 空间及其 user owner，
随后通过 ``FSCONFIG_CMD_CREATE``、``fsmount`` 和 ``move_mount`` 创建并接入挂载。
``FSCONFIG_SET_STRING`` 接受支持的 ``hidepid`` 和 ``gid`` 参数，挂载属性由
``fsmount`` 指定。CREATE 要求捕获 owner 的 ``CAP_SYS_ADMIN``，并使用捕获的
PID 视图。传递上下文或随后切换调用者的 PID 空间均不会改变这些捕获。传统 proc
mount 同样使用挂载调用者当前的 PID 视图及其 owner。初始 PID 视图要求初始用户
空间权限。分配和描述符安装失败时释放所有候选引用。策略及重配置语义见 :doc:`procfs`。

``fsopen("sysfs", FSOPEN_CLOEXEC)`` 同时保留当前网络空间及其 user owner，并要求该 owner 的 ``CAP_SYS_ADMIN``。CREATE 再次检查捕获的 owner，并使用捕获的网络创建 sysfs 视图。上下文传递或调用者随后切换网络时，这两项捕获继续生效。传统 sysfs mount 同样使用挂载时的网络及其 owner。sysfs 上下文接受通用 ``source``、``ro`` 和 ``rw`` 参数，未知私有选项返回 ``EINVAL``。CREATE 的只读设置由共享后端保留，RECONFIGURE 可更新该状态，``fsmount`` 的独立只读属性继续约束对应挂载。分配、描述符安装或创建失败时释放候选引用并允许重试。

sysfs 已公开的 block、PCI、DRM 和 framebuffer 设备 ``uevent`` 控制由 kernel UID 0 所有，模式为 0644，权限检查沿用现有 DAC 与 kernel UID 语义。支持 ``O_TRUNC`` 的零长度截断，截断本身不发布事件。写入直接提交事件，action 与可选 UUID 的格式同网络 ``uevent``，见 :doc:`ipv6`。非法输入、只读挂载或权限检查失败均不发布事件。

已注册的块文件系统也支持 ``fsopen``、``fsconfig``、``fsmount`` 和 ``move_mount``。
上下文持有文件系统提供者引用，CREATE 要求初始用户空间的 ``CAP_SYS_ADMIN``。
``source`` 必须为非空设备路径，在 CREATE 时按调用者的实际 root、cwd 和目录搜索权限
解析并跟随符号链接；非块设备返回 ``ENOTBLK``。支持 ``ro``、``rw``，vfat/exfat
接受既有 ``uid``、``gid``、``umask``、``fmask`` 和 ``dmask`` 参数，ext3 接受
``data=ordered``。只读设备拒绝可写创建，调用者可在同一上下文设置 ``ro`` 后重试。
创建或描述符安装失败保留配置，释放所有候选挂载；``fsmount`` 的独立挂载属性继续
受共享后端只读状态约束。最后一个上下文引用关闭时释放提供者引用。

tmpfs、proc 和 sysfs 上下文均接受 ``FSCONFIG_SET_STRING`` 的 ``source`` 参数。其值
最多为 255 字节，可为空并可包含逗号，未设置时来源显示为 ``none``。同一配置
阶段重复设置返回 ``EINVAL``。成功创建后到 ``fsmount`` 成功前，设置参数返回
``EBUSY``。成功 ``fsmount`` 后和每次成功重配置后，均可为下一配置阶段设置新的
``source``；重配置不会改变已有挂载在 mountinfo 中的来源。创建或重配置失败时
待处理的来源保留，调用方可重试。

``fsmount`` 返回指向游离挂载根的 ``O_PATH`` 描述符，支持 ``FSMOUNT_CLOEXEC``
以及只读、nosuid、nodev、noexec 和 atime 属性。可通过该描述符相对访问文件，
也可通过 ``/proc/self/fd`` 重新打开目录。成功后，上下文可使用 ``fsconfig``
设置新选项并通过 ``FSCONFIG_CMD_RECONFIGURE`` 更新共享文件系统。配置失败时
待处理选项保留，关闭阻止只读转换的写入描述符后可重试。RECONFIGURE 要求
实际文件系统 owner 的 ``CAP_SYS_ADMIN``，上下文传递后也执行此权限检查。

``move_mount`` 将持有的挂载根接入目标，支持来源和目标的空路径及符号链接标志。
目标所在挂载为共享挂载时，附着遵循既有传播规则。``MOUNT_ATTR_NOSYMFOLLOW``
和 ``MOVE_MOUNT_BENEATH`` 返回 ``EINVAL``，调用方可使用对应的兼容回退。

statx 挂载标识和根属性
======================

``statx()`` 成功时在 ``stx_attributes_mask`` 中报告支持
``STATX_ATTR_MOUNT_ROOT``。只有实际查询到的路径是其所在挂载的根时，才在
``stx_attributes`` 中设置该位。因此，目录绑定的目标是挂载根，同一 inode
经原挂载查询时不一定是。``AT_EMPTY_PATH`` 使用描述符持有的路径，不重新查找
可见名称；没有路径的匿名描述符不设置该属性。

实际路径有挂载 ID 时，``statx()`` 在 ``stx_mask`` 中设置 ``STATX_MNT_ID``，
并在 ``stx_mnt_id`` 中返回与 ``/proc/self/mountinfo`` 一致的 ID，即使请求掩码
未指定该位。同一 inode 经不同挂载访问时可得到不同 ID。只有合成元数据、没有
实际挂载路径的对象不报告 ID。不支持 ``STATX_MNT_ID_UNIQUE``，不会将旧式 ID
标记为唯一 ID。输出页争用后重试时沿用同一份已完成的 inode 元数据、ID 和属性。

挂载传播
==================

``mount(NULL, target, NULL, MS_SHARED, NULL)`` 为尚未共享的目标创建一个对等组。
``MS_SLAVE`` 使共享挂载离开对等组，并从剩余组成员接收传播；没有剩余成员时
继承原上游组，若无上游则变成 private。对非共享挂载执行 ``MS_SLAVE`` 不改变
其类型。slave 可再设为 shared，保留其上游关系。bind 副本继承源的传播关系。

``MS_PRIVATE`` 清除目标的对等组和上游关系；``MS_UNBINDABLE`` 还禁止把目标作为
bind 源，并使递归 bind 跳过该子树。上游组失去最后一个成员时，其下游改接到该组
原来的上游组，若无上游则不再接收传播。

``MS_REC`` 对目标及其现有子挂载应用所选类型；不会把不同子挂载合并到同一组，
也不会更改已经共享的组号。类型变更要求 ``CAP_SYS_ADMIN`` 且目标为挂载根，
不改变挂载访问策略或文件系统状态。对等组号在 VFS 中全局分配。挂载信息报告
``shared:<id>``、``master:<id>`` 或 ``unbindable``。对 slave，``master:<id>``
始终指向即时上游组；如果查看根下可见的最近上游组与该组不同，另报告
``propagate_from:<id>``。如果没有可见上游组，则不报告 ``propagate_from``。

在共享父挂载下创建挂载或 bind（包括递归 bind）时，对等挂载和下游 slave 在
相同目录对象处接收副本，不向上游传播。目标在接收方 bind 根之外时跳过该接收方，
但不阻断有相应目录的下游挂载。同一接收对等组内的副本共享组号，并跟随最近的
上游副本组。接收方可以位于其他活动挂载命名空间。非共享父挂载下创建的新文件
系统挂载默认是 private。所有副本一起发布；分配失败不留下部分挂载。接收位置
已有挂载时，副本插入已有挂载下方，原可见内容保持不变。

``MS_MOVE`` 移入共享父挂载时保留原子树的挂载 ID、已有对等组、上游关系和持有路径，
为尚未共享的原挂载分别创建对等组，并向接收方复制整个子树。分配失败时位置、组和
接收方覆盖层都不变。移出共享父挂载，或把含有 unbindable 挂载的子树移入共享父挂载，
返回 EINVAL。

卸载从目标挂载的父挂载传播到对应位置；普通卸载在任一选中的挂载仍有忙引用，
或最终后端拒绝卸载时失败，且不移除任何挂载。与事件无关的子挂载通常使该接收
分支保留；但覆盖副本根的挂载不阻止移除该副本，且仍然可见。延迟卸载为目标
子树中的每个挂载传播事件，不因打开路径阻塞，同样保留接收方的无关挂载。接收方
保留的挂载可以继续使用其后端，即使发起挂载已被摘除。

延迟卸载
========

``umount2(target, MNT_DETACH)`` 立即移除目标挂载及其子挂载的命名空间连接，
不等待持有者或同步刷盘。新的路径查找会看到原挂载点下的内容，挂载表不再列出
已摘除的挂载。永久的命名空间基准根不可摘除。

已打开的文件及持有的目录仍可使用，子挂载的独立引用亦有效。从保留的目录开始
查找时不再跨越被摘除的挂载边，``..`` 不越过已摘除的挂载根。当工作目录不再
连接到任务根时，原始 ``getcwd`` 返回以 ``(unreachable)`` 开头的路径。
最后的引用释放后由 VFS 工作队列完成文件系统清理。

字节范围文件锁
==============

``fcntl`` 支持 ``F_GETLK``、``F_SETLK``、``F_SETLKW`` 及
``F_OFD_GETLK``、``F_OFD_SETLK``、``F_OFD_SETLKW``。POSIX 锁归描述符表
所有，关闭该表中指向同一 inode 的任意描述符会释放其 POSIX 锁。OFD 锁归打开
文件描述所有，dup 和 fork 共享锁，最后一个引用释放时清锁并唤醒等待者。
在途系统调用和传递中的描述符引用也会延长 OFD 锁的生命周期。

普通文件和 socket 均可使用这些锁命令。socket 按完整的匿名 inode 编号识别，
同一端点的别名共享冲突范围，不同端点的锁独立。socket 的 ``SEEK_END`` 基准
为零，``O_PATH`` 描述符返回 ``EBADF``。关闭 socket 的 POSIX 锁释放规则与
普通文件相同，OFD 锁持续到最后一个引用释放。

两类锁使用同一 inode 和范围冲突规则，包括同一进程持有的不同类型锁。相同 OFD
上的锁可转换、拆分和合并。OFD 请求的 ``l_pid`` 必须为零，否则返回
``EINVAL``。查询到 OFD 冲突时 ``l_pid`` 为 -1，查询到 POSIX 冲突时为持锁
进程的 PID。``F_OFD_SETLK`` 遇到冲突返回 ``EAGAIN``。

``F_OFD_SETLKW`` 等待锁释放，信号处理沿用现有系统调用中断和重启规则。
OFD 等待不参与 POSIX 锁的死锁检测。六种锁命令均保留实际 OFD，阻塞期间其他
线程关闭并复用数字 FD 后，重试仍使用原打开文件描述。任务退出或调用取消会
移除待处理的锁请求，最终 OFD 引用释放后才能回收其锁。

``tools/test_record_locks.py`` 和 ``tools/test_linux_descriptors.py`` 覆盖范围
变更、冲突查询、内存不足回滚、dup/fork、最终引用释放及阻塞期间的 FD 复用。
``tools/tests/record_locks_runtime_probe.c`` 提供原生用户态运行探针。

glibc 线程与 CPU 状态兼容
=========================

以下行为按 x86_64 Linux ABI 实现。``rseq``、futex PI 操作和扩展信号帧使用
Linux 的接口及布局。POSIX 线程、互斥锁和 CPU 时间接口由用户态 libc 提供。

rseq
----

注册后向用户区域发布实际运行 CPU，线程迁移后在返回用户态前更新
``cpu_id_start``、``cpu_id``、``node_id`` 和 ``mm_cid``。当前 NUMA 节点为 0，
``mm_cid`` 使用执行 CPU 的逻辑索引。抢占或信号中断活动临界区时，内核验证
描述符、地址范围及 abort 签名，清除 ``rseq_cs``，并跳转至 abort 地址。
无效描述符或不可访问的注册区域触发同步 SIGSEGV。

``fork`` 复制注册信息，共享地址空间的新线程独立注册，``exec`` 清除注册。
注册保留用户提供的临界区指针及 flags。glibc 可直接读取其 TLS rseq 区域以
实现 ``sched_getcpu``，并可按其自身配置关闭 rseq 使用。

公平调度策略
------------

``SCHED_OTHER`` 与 ``SCHED_BATCH`` 使用 EEVDF 公平调度及 Linux nice 权重。
``SCHED_BATCH`` 的唤醒通知只触发空闲 CPU 或仍保留该线程执行帧的 CPU。
``sched_setscheduler``、``sched_setparam``、``sched_setattr`` 及对应查询接口
维护每线程策略，公平策略的实时优先级必须为零。
``sched_attr.sched_runtime`` 可指定 0.1 至 100 ms 的公平时间片，零值使用默认值。
旧版设置接口保留已有 nice 和自定义时间片，``/proc/PID/stat`` 报告实际策略。

``SCHED_RESET_ON_FORK`` 沿查询接口报告，fork 后子线程清除该标志。
启用时，子线程的负 nice 值重置为零，自定义公平时间片恢复默认值。
调整负 nice 和清除重置标志遵守 ``RLIMIT_NICE``、属主和 ``CAP_SYS_NICE``
规则。``sched_setattr`` 支持版本化结构大小、零扩展、``KEEP_POLICY`` 和
``KEEP_PARAMS``，``sched_getattr`` 只写双方支持的前缀并报告其大小。
``tools/tests/sched_policy_runtime_probe.c`` 提供原生 ABI 回归探针。

futex 等待超时
--------------

``FUTEX_WAIT`` 的相对时长按 CLOCK_MONOTONIC 计量。``FUTEX_WAIT_BITSET``、
``futex_wait`` 和 ``futex_waitv`` 的绝对截止时间按所选的 CLOCK_MONOTONIC 或
CLOCK_REALTIME 比较。调度 tick 只负责安排重查，不直接判定超时；墙钟跳变后，
绝对 CLOCK_REALTIME 等待按新的墙钟值重查。PI 等待使用相同的截止时间机制。

PI futex
--------

实现 ``FUTEX_LOCK_PI``、``FUTEX_TRYLOCK_PI``、``FUTEX_UNLOCK_PI`` 和
``FUTEX_LOCK_PI2``，支持私有及共享 futex、竞争交接、死锁检查、超时和
robust owner death。共享等待队列保留物理页，退出时释放等待关系。
普通 futex 与 PI 等待队列混用返回 EINVAL。

``LOCK_PI`` 使用绝对 CLOCK_REALTIME 超时。``LOCK_PI2`` 默认使用绝对
CLOCK_MONOTONIC，可通过 ``FUTEX_CLOCK_REALTIME`` 选择实时钟。
PI 等待被信号打断后按 Linux 规则重启，包括未设置 ``SA_RESTART`` 的处理器。
已完成的锁所有权交接先结束该次等待，再交付待处理信号。

公平策略的 PI 队列按相同有效优先级的 FIFO 顺序交接。
SCHED_FIFO、SCHED_RR 的实时调度与优先级提升仍需对应调度策略支持。
``FUTEX_WAIT_REQUEUE_PI`` 和 ``FUTEX_CMP_REQUEUE_PI`` 尚未实现，返回 ENOSYS。

CPU 时间时钟
------------

除当前进程和线程的固定 clock ID 外，支持 Linux 编码的进程及线程 CPU 时钟，
供 ``clock_getcpuclockid`` 和 ``pthread_getcpuclockid`` 使用。PROF 和 SCHED
报告用户态与内核态累计时间，VIRT 报告用户态时间。进程时钟汇总线程组。
线程目标遵守 Linux 的线程组限制。``clock_gettime`` 和 ``clock_getres``
按各自的目标验证规则处理编码 ID，非法 ID 返回 EINVAL。
当前时间统计及报告分辨率为 10 ms。

XSAVE 与信号帧
--------------

支持 AVX 的 CPU 启用统一的 x87、SSE、AVX XSAVE 状态，任务保存区保持
64 字节对齐，调度切换保留全部启用状态。缺少所需 CPU 能力时使用
512 字节 FXSAVE 状态。当前 XSAVE mask 为 0x7，保存区为 832 字节。

信号帧包含 Linux 的 ``_fpx_sw_bytes``、XSAVE bitmap 和末尾 magic。
``rt_sigreturn`` 验证对齐、长度、feature 位、保留字段和 MXCSR，并恢复
x87、SSE、YMM 状态。传统 fpstate 及空 fpstate 按其 Linux 语义处理。

定向验证
--------

``tools/test_linux_threads.py`` 覆盖 rseq 生命周期、PI 等待队列与信号恢复。
CPU accounting 和用户态返回路径另有宿主回归测试。
``tools/tests/glibc_runtime_probe.c`` 可由原版 glibc 工具链编译，覆盖
编码 CPU 时钟、rseq 迁移与临界区中断、PI mutex 竞争、信号、双时钟超时、
robust 恢复、AVX 调度切换和扩展信号帧。

此次使用未修改的 Debian glibc 2.41，在双核 QEMU/KVM 中分别验证启用
AVX/XSAVE 和关闭 AVX/XSAVE 的 CPU 配置。动态 ELF、pthread/TLS、
``posix_spawn``、``dlopen/dlsym``、localhost NSS 和普通 robust mutex
也已运行。关闭 AVX 时跳过 AVX 专项。该覆盖范围以外的应用及 glibc 版本
仍需各自验证。VMware 验证未完成，实体硬件未验证。

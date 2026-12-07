================
挂载命名空间快照
================

``vfs_namespace_snapshot()`` 在独占 VFS 执行权下，将活动挂载树复制到地址固定、
由调用方管理的空命名空间中。它保留覆盖层和不可绑定挂载。共享挂载的副本加入
原对等组；slave 副本保留指向活动上游组成员的弱引用。各副本直接持有原生文件
系统后端，共享目录项和文件内容，但挂载策略和写入者计数独立。挂载 ID 和对等
组号各自从 VFS 全局序列分配。

每个挂载图持有不可变的 user owner 引用，空指针表示初始用户空间。
``vfs_namespace_snapshot()`` 和 ``vfs_namespace_clone()`` 保留原 owner；
``vfs_namespace_clone_owned()`` 显式选择新图的 owner。owner 改变时，shared
副本转为跟随原组的 slave，保留上游传入传播；子图的事件只在其下游传播。

跨 owner 快照锁定继承的只读、nosuid、nodev、noexec 和完整 atime 选择。
后端的有效只读状态固化到附件，即使后端后来可写，继承附件仍保持只读。
remount 和 bind-remount 违反这些锁时，在调用后端前返回 ``EPERM``。
现存锁在同 owner 快照和 bind 中继续保留。

继承的挂载覆盖关系也被锁定，单独 move、普通卸载或 lazy unmount 返回
``EINVAL``。非递归 bind 若遗漏继承的锁定子挂载，同样返回 ``EINVAL``；
递归 bind 若需要剪除锁定的 unbindable 子树，返回 ``EPERM``。新 bind 根和
跨 owner 传播的新根可整树摘除，其后代继续保留覆盖锁。

可选的 root 和 cwd 引用按原挂载对象和目录项重新绑定，而不是重新查找路径；
即使路径已被其他挂载覆盖，所指目录项也不变。已摘除的路径保持原样，其他活动
命名空间的路径返回 ``EXDEV``。所有分配完成后才发布新树并替换路径；失败时
不改变原树、目标、路径或 ID 游标。

跨命名空间传播
==============

VFS 只登记已发布的 shared 和 slave 挂载。传播关系不延长挂载图的寿命；成员
退出或摘除时，其他命名空间的下游挂载也会改接到剩余对等成员，或在组消失时
改接到原上游组。没有上游时清除该关系。

跨图的挂载、bind 与 move 副本作为一个批次发布；分配失败时所有图和两个 ID
游标保持不变。普通卸载先检查所有图中选中的挂载是否有忙引用，再检查最终后端
是否允许卸载；失败时不摘除任何挂载。延迟卸载不分配内存，保留接收方无关的
覆盖挂载。挂载表的传播字段见 :doc:`../userspace-api/abi`。

游离挂载路径
============

``vfs_mount_detached_root()`` 显式暴露尚未附着的挂载根并返回持有路径。
该路径及其子项可以进行常规查找、文件操作和根挂载重配置。游离根没有通向
命名空间的父边，描述符链接和不可达的工作目录以该挂载根为基准显示。
未暴露的内部挂载继续限制路径遍历；已经 lazy-unmount 的挂载不能重新发布。

``vfs_mount_attach()`` 成功后，挂载和已持有路径转入目标命名空间的正常生命周期。
传播准备失败时保留游离状态、持有路径和原有策略，调用方可继续使用或重试。
路径与挂载引用在最后一次释放后按现有后端清理规则回收。

任务、路径查找与 proc 视图
==========================

任务文件系统状态同时持有挂载图、root 和 cwd。普通 fork 及 exec 准备态各自
取得图引用；``CLONE_FS`` 共享同一份状态，最后一个共享者负责释放。打开文件等
持有的普通路径只固定挂载对象和目录项，不延长图的寿命。

用户路径查找使用任务所属的图，而不是从 root 或可执行文件的挂载反推。系统
调用重试状态在保存首个路径参数时持有该图，包括 ``open()`` 尚未建立路径遍历器
就进入内存回收的情况。挂起的遍历器也持有自己的图；重试在原图中继续，不因调用
方的文件系统状态变化而重新选图。shebang 和 ``PT_INTERP`` 同样按调用方的图
查找解释器，即使可执行文件来自已摘除的挂载或继承的文件描述符。

打开 ``/proc/<pid>/mounts`` 或 ``/proc/<pid>/mountinfo`` 时，文件描述保存的是
目标任务的图和查看根，不是读取者的图。后续读取仍反映所持图的当前状态，不需要
重新查找 PID，因此目标退出后也可继续读取。若所持查看根已被延迟摘除，读取返回
空列表；若传入属于其他活动图的查看根，渲染器返回 ``EXDEV``。

``/proc/sys/kernel/hostname`` 和 ``/proc/sys/kernel/domainname`` 读取调用者
UTS 空间的名称并追加换行，权限为全局 UID/GID 0 的 ``0644``。写打开和每次
写入检查全局有效 UID 0，写回选择实际调用者当时的 UTS 空间。继承或传递的 FD
沿用这一规则。VFS 检查实际挂载的只读策略。sysctl 名称最多 64 字节，写入在
首个换行或 NUL 处停止并补零，具体用户接口见 :doc:`../userspace-api/abi`。

用户态创建
==========

``unshare(CLONE_NEWNS)`` 先用独立的 root/cwd 引用准备新图，再安装到调用任务。
替换不会改变原来的 ``CLONE_FS`` 持有者。``unshare(CLONE_FS)`` 只分离共享的
文件系统状态，仍留在原挂载图。两种操作都保留 umask 和路径诊断名。

带 ``CLONE_NEWNS`` 的 ``clone()`` 和 ``clone3()`` 在分配子任务 PID 前完成快照，
因此快照失败不写回 TID、不计入 cgroup，也不发布子任务。快照及其回滚不持有
调度器自旋锁。接口的参数和权限见 :doc:`../userspace-api/abi`。

``CLONE_NEWUSER`` 为 clone 子任务或 unshare 调用者创建用户空间，安装前完成
有效 UID/GID 映射、chroot、线程组与分配检查。unshare 同时准备独立的文件系统
状态。任一准备失败都回滚候选空间和路径。创建保留全局身份、补充组与
no_new_privs，并初始化新空间的能力集合及 securebits。单独创建挂载空间要求
当前用户空间的 ``CAP_SYS_ADMIN``；组合 ``CLONE_NEWUSER | CLONE_NEWNS``
先准备用户空间，再以该候选空间作为新图 owner，任一步失败均整体回滚。

``CLONE_NEWUTS`` 为 clone 子任务或 unshare 调用者复制当前 hostname 和
domainname，并持有当前用户空间作为不可变 owner。同时创建用户空间时使用
候选用户空间作为 owner，准备失败释放候选空间及其引用。普通 fork 和未指定
``CLONE_NEWUTS`` 的 clone 取得原 UTS 空间的共享引用。单独创建要求当前用户
空间的 ``CAP_SYS_ADMIN``，UTS 创建允许共享 ``CLONE_FS`` 状态，单独 unshare
UTS 保留该共享状态。

bind、bind-remount、move、传播类型修改和卸载要求挂载图 owner 的
``CAP_SYS_ADMIN``。新建 tmpfs 和 devpts 捕获调用者的用户空间作为文件系统
owner，创建和共享后端 remount 要求该 owner 的 ``CAP_SYS_ADMIN``。其他后端
保留初始用户空间 owner，其中 proc 仍使用全局 PID 视图。

``vfs_mount_set_user_namespace()`` 在首次暴露根路径前设置文件系统 owner。
bind 和挂载图快照保留该引用，最后一个挂载在后端成功退役后释放它。子用户
空间拥有的文件系统拒绝设备打开，原生 devpts PTY 除外；bind-remount 清除
附件的 ``nodev`` 也保留此限制。

句柄与切换
==========

``/proc/<pid>/ns/mnt``、``/proc/<pid>/ns/user``、``/proc/<pid>/ns/uts`` 与
``/proc/<pid>/ns/net``
是 proc magic link。
读取链接或跟随它需要通过与
``/proc/<pid>/fd`` 相同的 ``PTRACE_MODE_READ_FSCREDS`` 权限检查。链接键保留
PID 身份，每次成功跟随则取得目标当时的挂载图、用户、UTS 或网络空间。

跟随链接得到分离的 nsfs inode。mount、user、UTS 与 network 空间使用同一单调递增序列，首次
显示或创建句柄时分配 inode，此后同一空间的全部句柄共享该身份。64 位序列耗尽
返回 ``EOVERFLOW``。链接显示为 ``mnt:[inode]``、``user:[inode]``、``uts:[inode]`` 或
``net:[inode]``。
每个后端按类型持有空间引用，最后一个路径释放时回收后端并释放空间。

``setns()`` 通过实际后端、inode 和后端 pin 认证句柄，再按类型取得目标空间。
mount 切换要求当前用户空间的 ``CAP_SYS_ADMIN``、``CAP_SYS_CHROOT`` 和
目标图 owner 的 ``CAP_SYS_ADMIN``，并要求独占文件系统状态。root 和 cwd
一起替换为目标图当前可见的根，已有文件描述符和 umask 保留。准备失败保留
原图与路径。

user 切换要求单线程、独占文件系统状态及目标空间的 ``CAP_SYS_ADMIN``，并拒绝
重入当前空间。成功时保留 root、cwd 和全局身份，复用用户空间安装逻辑重置能力
集合与 securebits。权限作用域增加时限制可转储状态并清除父死亡信号。初始用户
空间由空指针表示，句柄类型认证和布尔查询接口区分该有效身份与无效路径。

UTS 切换要求当前用户空间和目标 UTS owner 用户空间两侧的 ``CAP_SYS_ADMIN``，
允许共享文件系统状态。成功时替换任务的 UTS 引用并释放旧引用。
``NS_GET_NSTYPE`` 对 UTS 句柄返回 ``CLONE_NEWUTS``。

network 切换要求当前用户空间和目标网络 owner 用户空间两侧的
``CAP_SYS_ADMIN``，允许共享文件系统状态。成功时取得目标引用再释放旧引用，
已有套接字继续保留各自的创建网络。``NS_GET_NSTYPE`` 返回 ``CLONE_NEWNET``。
初始网络由空指针表示，布尔查询接口区分有效初始网络句柄与无效路径。

引用释放
========

``vfs_namespace_clone()`` 返回一个受管理的图引用。最后一个图引用释放时，
``vfs_namespace_retire()`` 就地摘除整棵树而不传播卸载，随后释放图本身。已持有
的路径继续有效，后端由现有的延迟清理队列处理。启动图和测试图的存储仍由调用方
管理；严格的 ``vfs_namespace_destroy()`` 在仍有图引用或外部路径引用时拒绝销毁。
快照全部准备成功后才持有 owner 引用，图退役或销毁时释放它。

``struct uts_namespace`` 使用原子引用计数，任务和 nsfs 后端分别持有引用，
最后一个引用释放时同时释放 owner 用户空间。空指针表示永久初始 UTS 空间。
hostname 和 domainname 的复制、读取及更新由短时 UTS 自旋锁保护。
``sethostname()`` 和 ``setdomainname()`` 按 UTS owner 的 ``CAP_SYS_ADMIN``
授权，按长度复制 0 至 64 字节，保留换行与内嵌 NUL，尾部补零。

网络空间生命周期
================

``net_namespace_create()`` 创建带不可变用户 owner 的引用计数网络空间，``NULL`` 表示永久初始网络空间。任务在 fork 时共享该空间，exec 和身份清理保留引用，wait 回收或槽位重用时释放引用。每个 Unix、netlink、UDP、TCP、raw 和 AF_PACKET 套接字独立持有创建时的网络空间，服务端连接继承监听端空间。UDP、raw 和 AF_PACKET 分配内存或安装 FD 失败时释放候选对象，最后关闭时先移除 registry，再释放多播成员、接收队列和网络引用。TCP 分配或新建 FD 安装失败释放候选对象及网络引用，已绑定或协议活跃的端点在关闭描述并完成协议回收后释放网络。

每个网络空间独立持有 loopback、接口列表、显式 IPv4 路由及 IPv6 协议状态。新空间的 ``lo`` 默认 down 且无地址，首次置为 up 时配置 ``127.0.0.1/8``、``::1/128`` 和 IPv6 host route。物理 NIC 注册和 ingress 仍归初始网络空间。最后一个空间引用释放接口列表、显式 IPv4 路由、IPv6 协议资源和 owner 引用。

网络空间为 Unix 抽象地址、proc 枚举、netlink 端口及消息投递提供作用域。接口、IPv4/IPv6 地址和路由的 netlink 查询与修改使用 socket 创建时保留的网络 scope，修改要求该 scope 的 user owner 的 ``CAP_NET_ADMIN``。IPv6 地址、路由、邻居、多播、待发包、重组、PMTU、分片编号和 ICMP 错误限速按网络隔离。网络维护遍历活跃协议状态，执行期间持有被服务空间的引用。初始网络重新初始化保留其他活跃空间。UDP 的端口冲突、IPv4/IPv6 与映射地址收发、ICMPv6 错误、多播和设备选项按创建网络匹配，传递 OFD 或切换任务网络后继续使用创建网络。特权端口需要该网络 owner 的 ``CAP_NET_BIND_SERVICE``，本地发送检查该空间的路由及接口就绪状态。非初始 UDP socket 的 ReliefOS 私有全局网络控制返回 ``EOPNOTSUPP``。

raw 和 AF_PACKET 的创建按网络 user owner 的 ``CAP_NET_RAW`` 授权。收包、地址绑定、设备选项、接口 ioctl、IPv6 路由、多播、错误和 ICMPv6 ping ID 冲突按创建网络匹配。传递 OFD 或切换任务网络后仍使用创建网络，非初始 socket 的私有全局控制返回 ``EOPNOTSUPP``。物理 ingress 和设备移除只作用于初始网络。AF_PACKET 的 loopback 发送返回 ``EOPNOTSUPP``。raw IPv4 先查询创建网络的路由，非初始或 loopback 路由返回 ``ENETUNREACH``，其物理发送仅在初始网络执行。

TCP 的端口冲突、IPv4/IPv6 和映射地址握手、接收连接、收发、ICMPv6 错误与设备选项按创建网络隔离。接收连接保留监听端网络，IPv4 延迟回环队列持有网络引用，投递或丢弃后释放。发送先查询该空间的路由与接口状态，物理输出归初始网络。特权端口按网络 owner 的 ``CAP_NET_BIND_SERVICE`` 授权，接口 ioctl 与 ``SO_BINDTODEVICE`` 使用创建网络。非初始 TCP 的私有全局网络控制返回 ``EOPNOTSUPP``，旧连接入口接受数值 IPv4 目标，主机名解析限于初始网络。

``/proc/net/dev``、``route``、``if_inet6``、``ipv6_route``、``udp``、``udp6``、``tcp``、``tcp6``、``raw6`` 和 ``unix`` 按调用者当前网络 scope 输出。UDP、TCP 和 raw IPv6 端点输出实际接收队列和数值 inode，IPv4 本地 UDP 投递计数属于对应网络。非初始空间的 ``arp`` 仅输出表头。

``clone()``、``clone3()`` 和 ``unshare()`` 接受 ``CLONE_NEWNET``。单独创建要求当前用户空间的 ``CAP_SYS_ADMIN``，与 ``CLONE_NEWUSER`` 组合时由候选用户空间拥有新网络。候选网络在 scheduler lock 外准备，失败时与其他候选状态一同释放，成功时将一个引用交给任务。单独 unshare 网络保留文件系统共享状态。``setns()`` 通过真实 nsfs 句柄认证类型并检查当前与目标 owner 两侧权限，成功时切换任务引用。接口与套接字继续遵循各自的网络归属。

netlink 端口与事件
==================

``NETLINK_ROUTE`` 和 ``NETLINK_KOBJECT_UEVENT`` 的端口绑定按网络空间和协议匹配，显式端口与自动端口采用相同规则。传递文件描述符或调用任务切换空间后，套接字使用创建时保留的空间；最后一个打开文件描述释放空间引用。套接字分配或文件描述符分配失败时回收候选状态。

udev 的用户态组 2 多播和 worker 端口单播只投递到发送套接字所属空间。接收者位于其他空间时，单播返回 ``ECONNREFUSED``。发送要求初始用户空间的 ``CAP_NET_ADMIN``。全局设备的内核组 1 通知投递到由初始用户空间拥有的网络空间，使用子用户空间作为 owner 的网络空间不接收此类未标记通知。

每个网络空间的首个路由订阅者建立独立快照基线，IPv6 地址、IPv6 路由和链路快照全部捕获成功后才发布基线和订阅。状态变化同样在完整捕获后发布通知并替换基线，捕获失败按受影响 scope 报告 overrun。通知及 ``ENOBUFS`` 丢失报告按 scope 投递。该空间最后一个订阅关闭或退订时释放基线。

路由多播组当前支持 ``RTMGRP_LINK``、``RTMGRP_IPV6_IFADDR`` 和 ``RTMGRP_IPV6_ROUTE``。IPv4 地址和 IPv4 路由多播尚未实现，相应订阅返回 ``EOPNOTSUPP``。

凭据权限作用域
==============

任务凭据持有引用计数的用户命名空间，空指针表示初始空间。任务 UID/GID 使用
全局内核 ID。子空间记录创建者的有效 UID，并持有父空间引用，层级上限为 32。
fork 和内核启动继承空间引用，exec 保留该引用；僵尸任务在 wait 回收或槽位重用时
释放。清理登录身份继续保留所属空间。

挂载图管理按图 owner 授权，文件系统创建和重配置按后端 owner 授权。接口、IPv4 路由及 netlink 路由控制面修改按 socket 网络 scope 的 user owner 授权。文件系统 DAC 特权覆盖、普通设备、IPC、时钟、重启、模块、内存锁定和 OOM 调整等共享资源使用初始空间能力。udev 用户态消息发送也要求初始用户空间的能力。信号、进程优先级、跨进程资源限制与 ptrace 按目标任务所属空间授权。提升硬资源上限仍要求初始空间能力。能力可作用于后代空间，父空间中有效 UID 与子空间 owner 相同的任务拥有该子树的能力。ptrace 的能力集合子集检查要求双方位于同一用户空间。capset、身份切换、securebits 及 seccomp 安装使用调用方所属空间的能力集合。

空间持有一次发布、发布后不可变的 UID/GID 范围映射。映射发布前将父空间 ID
转换为全局内核 ID；转换接口通过 acquire 读取完整映射，无分配和调度器锁。
初始空间使用恒等映射，``UINT32_MAX`` 为无效 ID。每个父空间范围必须完整落在
同一映射段内，本地与父范围均不能重叠或包含无效 ID。

用户空间映射与 setgroups 控制文件在打开时保留目标空间、打开者空间及其标量凭据。写入使用捕获权限
和当前调用者权限，目标退出或 PID 重用后仍操作原空间。所有映射与 setgroups
策略提交由现有独占执行权串行化，候选解析、权限和分配失败均不发布状态；最后
一个空间引用释放映射并逐级释放父空间。用户接口见 :doc:`../userspace-api/procfs`。

身份与附加组
============

``getuid/geteuid/getgid/getegid``、``getresuid/getresgid`` 和 ``getgroups``
使用调用方用户空间的映射输出 ID，未映射的结果为 65534。``setuid/setgid``、
``setreuid/setregid`` 与 ``setresuid/setresgid`` 先将所有输入转换为全局 ID，
任一输入未映射时返回 ``EINVAL``。可选输入的 ``UINT32_MAX`` 保留不修改语义。
``setfsuid/setfsgid`` 始终返回修改前的本地文件系统 ID，拒绝未映射的请求。

身份切换按当前空间的 UID 0 执行能力与 securebits 规则。任务身份、文件系统
权限比较及进程数量统计继续使用全局 ID。``setgroups`` 要求调用方在所属空间
具有 ``CAP_SETGID``，已经发布 GID 映射且没有禁止该操作。输入全部转换成功后，
一次发布按全局 GID 排序的不可变列表，保留重复项。映射、用户内存或分配错误
保留旧列表。内部 ``task_groups_set()`` 继续接收全局 ID。

exec 身份与权限
===============

ELF 初始栈与保存的 auxv 中，``AT_UID``、``AT_EUID``、``AT_GID`` 和
``AT_EGID`` 使用新映像所属用户空间的 ID，未映射时输出 65534。
``AT_SECURE`` 依据全局凭据和 secure-exec 状态生成，两个不同的未映射 ID
即使都输出 65534，也保留原有的身份差异检查。

执行文件的 UID 和 GID 都映射到当前空间后，set-ID 位才可改变有效身份。
``nosuid``、``no_new_privs`` 和外部共享 ``CLONE_FS`` 的权限限制继续生效。
能力恢复与 secure-exec 的 root 判断使用当前空间 UID 0 对应的全局 ID，
并遵循 securebits、能力边界集、继承与 ambient 集合规则。保存身份与文件系统
身份继续使用全局 ID；特权执行仍清除父死亡信号并限制可转储状态。

文件元数据与所有权
==================

``stat/lstat/fstat/newfstatat/statx`` 在最终复制到用户内存时，将所有者 UID/GID
转换为调用方空间的 ID，未映射时输出 65534。内部元数据查询、权限比较和等待
输出页期间保存的快照继续使用全局 ID。复制重试保留原快照，并支持未对齐的
stat/statx 输出地址。

``chown/lchown/fchown/fchownat`` 先解析原路径或已保留的描述符，再将指定的
UID/GID 全部转换为全局 ID。``UINT32_MAX`` 保留不修改语义。任一指定 ID 未映射
时返回 ``EINVAL``，保留原所有者和权限。路径查找、无效描述符、``O_PATH`` 与
只读挂载的原有错误优先级保留。实际 VFS 路径、内建设备及隐式终端采用同一
身份转换规则，现有 DAC 和 set-ID 清除规则继续生效。

socket 凭据
===========

AF_UNIX 的 ``SCM_CREDENTIALS`` 将发送者空间的 UID/GID 输入转换为全局 ID。
未映射的输入返回 ``EINVAL``。与真实、有效及保存身份均不匹配的 UID/GID，
分别要求当前用户空间的 ``CAP_SETUID`` 和 ``CAP_SETGID``。PID 使用全局编号，
伪造其他 PID 要求初始用户空间的 ``CAP_SYS_ADMIN``。

UNIX 消息、流凭据、对端缓存及等待用户页的阶段状态保存全局身份。最终输出
``SCM_CREDENTIALS``、``SO_PEERCRED`` 和 netlink ``SO_PASSCRED`` 时，按接收者
用户空间转换 UID/GID，未映射时输出 65534。``MSG_PEEK`` 和输出重试保留原快照，
截断控制消息也使用相同转换。``SO_PEERCRED`` 的无对端结果保留 PID 0 与
UID/GID ``UINT32_MAX``。

信号与 wait 凭据
================

``kill/tkill/tgkill``、进程组发送和默认 pidfd 信号将发送者真实 UID 转换为各
接收者用户空间的 ID，未映射时输出 65534。用户提供的 siginfo 在跨空间发送时
转换 kill、child 和 realtime 布局中的 UID，同空间数字直接保留，包括未映射值。
timer、poll、fault 和 syscall 布局保留其 union 数据。PID 继续使用全局编号。

转换在入队前完成，信号队列、处理函数帧、``sigtimedwait`` 和 ``signalfd``
使用该接收者空间快照。后续 UID 映射发布保留已入队记录的值。信号权限检查和
队列配额继续使用全局凭据。

数字 PID 和 pidfd 的 ``waitid`` 在内部快照及输出页重试期间保留子进程的全局
UID，最终复制实际事件时转换为调用方空间的 ID，未映射时输出 65534。
``WNOHANG`` 无事件结果保持全零，``WNOWAIT`` 保留事件。停止、继续与退出事件
采用相同转换，最终输出错误沿用已有事件消费规则。

SysV IPC 命名空间
=================

``clone()``、``clone3()`` 和 ``unshare()`` 支持 ``CLONE_NEWIPC``。新空间拥有空的
SysV 消息队列、信号量和共享内存注册表。创建要求当前用户空间的 ``CAP_SYS_ADMIN``，
与 ``CLONE_NEWUSER`` 组合时由新用户空间拥有。clone 同时指定 ``CLONE_SYSVSEM``
和 ``CLONE_NEWIPC`` 返回 ``EINVAL``。

``/proc/<pid>/ns/ipc`` 句柄保留命名空间，``NS_GET_NSTYPE`` 返回 ``CLONE_NEWIPC``。
``setns()`` 要求当前用户空间和目标的所属用户空间都授予 ``CAP_SYS_ADMIN``。
切换空间时退出旧的 ``SEM_UNDO`` 共享组，最后一个成员退出时应用调整。
已有共享内存映射保留原空间和数据，直到最后一个映射释放。

消息队列、信号量和共享内存的权限判断使用全局 UID/GID。对象访问和管理覆盖权限
分别在 IPC 命名空间的所属用户空间检查 ``CAP_IPC_OWNER`` 和 ``CAP_SYS_ADMIN``。
``IPC_STAT``、各类 ``STAT`` 和 ``STAT_ANY`` 在输出副本中将所有者及创建者的
``uid/gid/cuid/cgid`` 转换为调用方用户空间的 ID，未映射时输出 65534。
用户页等待与复制失败沿用原有重试及错误规则，查询保留注册表的全局身份。

``IPC_SET`` 先执行现有对象所有权与资源限制检查，再将输入的 UID/GID 全部
转换为全局 ID。任一输入未映射或为 ``UINT32_MAX`` 时返回 ``EINVAL``，对象的
身份、权限、容量与修改时间均保留。成功时更新所有者及低 0777 权限位，保留
创建者身份和共享内存的锁定、删除标志。

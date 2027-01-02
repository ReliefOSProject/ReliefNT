====================
设备与控制组文件系统
====================

设备节点创建
============

``mknod`` 和 ``mknodat`` 可在 tmpfs、devtmpfs、ext2 和 ext4 上创建字符及块
设备节点，保存 Linux 编码的设备号。新节点的所有者、组和权限遵循目录权限、
组继承及进程的 ``umask``。除字符设备 ``0:0`` 以外，创建设备需要有效的
``CAP_MKNOD``；只读挂载拒绝创建。设备的后续打开遵循挂载的 ``nodev`` 策略。
子用户空间拥有的文件系统还会拒绝设备打开，原生 devpts PTY 除外。该文件系统
限制随 bind 保留，独立于附件的 ``nodev`` 策略。

devtmpfs
========

``mount("devtmpfs", target, "devtmpfs", flags, data)`` 挂载内核维护的设备节点。
所有挂载共享同一内存文件系统及节点元数据，每个挂载分别维护 ``nodev``、
``nosuid``、``noexec`` 等挂载点策略。普通文件、目录、符号链接及用户创建的
设备节点使用现有 VFS 权限检查。设备打开按 inode 的类型和 ``st_rdev``
分派到驱动，``nodev`` 挂载拒绝打开设备。

内核在启动用户态之前将共享可写 devtmpfs 挂到初始命名空间的 ``/dev``，
因此 PID 1 可以创建 ``/dev/log`` 等符号链接。``/dev/shm`` 使用独立的
tmpfs 挂载，根目录归 root，权限为 ``01777``。初始命名空间组装失败时，
公开挂载与独立 shm 一并撤回，共享 devtmpfs 的私有 backing 继续保留。

设备生命周期
------------

设备注册、注销及分区变化通知 VFS worker 合并更新。首次挂载同步生成完整
设备清单。后续更新保留已有设备的 ``chmod``、``chown``，并尊重用户删除、
替换和占用的名称。设备移除只删除仍由内核持有的原 inode，非空目录保留。
内存不足时保留已发布节点与待重试状态。最后一个公开挂载卸载后，私有 backing
继续保留，后续挂载可看到原有内容及权限。

用户态直接写入磁盘分区表后，可以调用整盘设备的 ``BLKRRPART``。
成功时内核清除旧分区缓存并通知 VFS worker，随后在现有 devtmpfs 挂载中
创建或移除分区节点；不需要重新挂载或手动创建设备节点。

设备默认归 root，权限为 ``0600``。``null``、``zero``、``full``、``random``、
``urandom``、``tty`` 和 ``ptmx`` 为 ``0666``。``fd``、``stdin``、``stdout``、
``stderr`` 使用指向 ``/proc/self/fd`` 及对应描述符的符号链接。
``pts`` 和 ``shm`` 提供独立文件系统的挂载目录。

x86-64 优先使用可用的 ``RDSEED`` 或 ``RDRAND``，也可用通过健康检查的 CPU
执行时间抖动初始化 ChaCha20 随机数生成器。内核会定期尝试重新播种。
随机源尚未就绪时，``getrandom()`` 默认等待，带 ``GRND_NONBLOCK`` 返回
``EAGAIN``。``GRND_INSECURE`` 和读取 ``/dev/urandom`` 可取得早期输出。
向两个随机设备写入数据会混入生成器状态，写入的数据不计入熵。

devtmpfs 挂载选项
-----------------

挂载数据使用 tmpfs 的 ``mode``、``uid``、``gid``、``size``、``nr_blocks`` 和
``nr_inodes`` 语法。私有 backing 初始为 ``mode=0755,size=0,nr_inodes=0``。
重新配置先验证整个选项集，再原子提交容量和超级块策略。``mode``、``uid``、
``gid`` 只在首次创建 tmpfs 时设置根 inode。已有无限容量的实例拒绝追溯增加
容量上限，已有内容也必须容纳在新上限内，与 Linux shmem 的重新配置约束一致。

设备事件
========

``AF_NETLINK`` 的 ``NETLINK_KOBJECT_UEVENT`` 使用组 1 发送内核设备通知，
使用组 2 接收 udev 处理后的通知。绑定组掩码或增减组成员资格不需要额外权限。
组 2 的发送和指定非零端口的单播需要有效的 ``CAP_NET_ADMIN``；用户态不能
写入组 1，亦不能通过端口 0 注入内核事件。发送侧需要显式指定目标。

接收方的 ``sockaddr_nl`` 报告发送端口和多播组掩码，单播的组掩码为 0。
开启 ``SO_PASSCRED`` 后，``recvmsg`` 返回入队时的发送进程 ID、真实 UID 和
GID；内核事件的端口及凭据均为 0。经典 BPF 过滤在入队前执行。数据报最多
8192 字节；多播接收方超出队列容量时报告 ``ENOBUFS``，单播发送方遇到满
队列时收到 ``EAGAIN``。

可向设备的 ``uevent`` 属性写入 ``add``、``remove``、``change``、``move``、
``online``、``offline``、``bind`` 或 ``unbind``，末尾允许一个换行或 NUL。
Linux 合成事件格式为 ``action UUID KEY=VALUE ...``。UUID 使用带连字符的
36 字符表示，后续键和值均为非空 ASCII 字母数字串，以单个空格分隔。
内核生成 ``SYNTH_UUID`` 和 ``SYNTH_ARG_<KEY>`` 属性；省略参数时，
``SYNTH_UUID=0``。systemd 263 的 ``udevadm trigger`` 默认附加进程、调用和
时间戳参数，可直接用于根分区、framebuffer、DRM 和网络设备的 coldplug。

所有参数在发布前完整校验，错误返回时不会发送部分事件。事件受 2048 字节
编码容量和 64 项环境指针的边界约束，其中包含结尾空指针、标准头部和内核生成属性。
网络设备事件发送到对应 sysfs 挂载保留的网络命名空间。

电池与外接电源
--------------

``CONFIG_ACPI_LAPTOP_POWER`` 启用 ACPI 控制方法电池（``PNP0C0A``）和
交流适配器（``ACPI0003``）。固件通过 ``_BIX`` 或 ``_BIF`` 提供电池规格，
``_BST`` 和 ``_PSR`` 提供运行状态。后台线程求值并刷新内核快照，sysfs 读取
只访问快照。

``/sys/class/power_supply/`` 使用 Linux 电源设备类。适配器的 ``online``
为 0 或 1。电池提供 ``present``、``status`` 和可用的 ``capacity`` 百分比。
电量和功率使用 µWh、µW，电荷和电流使用 µAh、µA，电压使用 µV。
固件未提供的读数返回 ``ENODEV``，并从 ``uevent`` 文件中省略。
安装或移除电池会增加或删除设备节点。状态变化通过
``NETLINK_KOBJECT_UEVENT`` 的 ``power_supply`` 子系统报告。

输入设备发现
------------

键盘、相对鼠标和绝对指针的 evdev 端点通过 ``/sys/class/input`` 和
``/sys/dev/char/13:64`` 至 ``13:66`` 指向对应的虚拟输入设备。
设备名称、标识及能力位与 evdev ioctl 一致。输入设备和事件节点都提供
``uevent``，供 udev 在启动时分类并将设备交给 logind 管理的 seat。

默认启用的 ``CONFIG_DELL_G3_I2C_TOUCHPAD`` 通过 ACPI ``_HID`` 或 ``_CID``
中的 ``PNP0C50``、``ACPI0C50`` 发现触摸板，依据 ``_STA`` 判断设备是否存在或
可工作。驱动读取固件的 ``_CRS`` 和 ``_DSM``，使用 Dell G3 3779 的
Intel Cannon Lake LPSS I²C1 控制器（PCI ``8086:a369``）收发 HID 报文。
设备名称及日志采用实际 ``_HID``，例如 ``DELL086F``、``DELL0870``。
候选设备初始化失败时，驱动报告失败阶段及错误码，安全释放资源后继续发现。
触摸板初始化成功后，``/dev/input/event3`` 以 ``13:67`` 和
``BUS_I2C`` 发布，并发送 ``input`` 子系统的设备添加通知。
内核从 HID 描述符提取坐标范围及分辨率，使用 Linux Type B 多点触控事件
上报触点、按钮和设备提供的掌触信息。可用 ``EVIOCGABS``、``EVIOCGPROP``
及 ``EVIOCGMTSLOTS`` 查询当前设备状态。

ACPI 标准标识发现、失败回收、协议以及多点槽接口由宿主测试覆盖。

evdev 支持中断式阻塞读。非阻塞描述在无事件时返回 ``EAGAIN``。
logind 可用 ``EVIOCREVOKE`` 撤销一个打开描述及其所有副本的设备访问。
撤销解除该描述的独占 grab，后续 I/O 和 ioctl 返回 ``ENODEV``，poll 和
epoll 报告挂断和错误，同时保留撤销前已排队事件的可读标志。logind 持有的
VT 管理描述符不会把 evdev 输入绑定到某个 VT。直接启动的图形会话仍可通过
控制终端或标准输入上的 VT 过滤输入。

devpts
======

``mount("devpts", target, "devpts", flags, data)`` 每次创建独立实例，通常挂在
``/dev/pts``。每个实例有自己的 ``st_dev``、``ptmx`` 和从 0 开始的从端编号；
绑定挂载保留原实例。``statfs`` 报告 ``0x1cd1``，``/proc/filesystems`` 将其列为
``nodev`` 文件系统。打开 ``ptmx`` 后，``TIOCGPTN`` 返回本实例的编号；
``TIOCSPTLCK`` 解锁后才能打开对应从端。

从端报告字符设备号 ``136:<编号>``，但打开时以实际实例和 inode 身份为准，复制
设备号创建的节点不会连接到该终端。``/proc/<pid>/stat`` 中的控制终端设备号也
使用实例内编号；固定虚拟终端仍使用主设备号 4。

devpts 挂载选项
---------------

* ``uid=``、``gid=``：新从端的十进制所有者；未指定时使用创建 PTY 的进程的
  ``fsuid``、``fsgid``。根目录和 ``ptmx`` 归挂载者，根目录初始权限为 ``0755``。
  显式 ID 按 mount 或 remount 调用者的用户空间映射，未映射 ID 返回 ``EINVAL``。
* ``mode=``、``ptmxmode=``：八进制权限，最多保留 ``07777``。默认从端为
  ``0600``、``ptmx`` 为 ``0000``。若直接通过符号链接或绑定挂载打开 ``ptmx``，
  可用 ``ptmxmode=0666`` 或相应的 ``chmod`` 让非特权用户访问。
* ``max=``：实例内保留的 PTY 数量上限，范围为 0 到 1048576。默认不额外限制
  内部 PTY 资源。达到上限时，新建返回 ``ENOSPC``。
* ``newinstance``：兼容选项，可以省略。忽略逗号之间的空字段。

重新挂载从默认值解析选项。成功后立即更新 ``ptmx`` 权限和挂载策略；新选项
只改变以后创建的从端，不重置已有从端的权限或所有者。降低 ``max`` 不会强制
关闭已有会话。未通过验证的选项不会改变现有配置或挂载策略。标记 ``nodev``
的挂载点不能用来直接打开设备。

编号与卸载
----------

最后一个主端关闭时，从端名称被移除，仍打开的从端收到挂断通知。仍有端点引用
的会话继续占用编号和 ``max`` 配额；只剩 ``O_PATH`` 等元数据引用时则可以重用
公开编号。旧的从端 inode 与新会话不同：仍可读取旧 inode 的元数据（链接数为
0），尝试再次打开设备返回 ``EIO``。正常卸载时仍被打开的路径或端点引用会令
挂载忙（``EBUSY``）；释放引用后可以卸载。

打开传统字符设备 ``5:2`` 时，内核从该设备实际所在的目录查找同级
``pts/ptmx``。找到 devpts 后，新会话及主端描述符属于该实例，传统设备本身的
权限决定是否可打开。找不到有效的 devpts 多路复用器时沿用启动阶段的旧 PTY
分配；其他查找错误则返回调用方。

内核日志设备
============

``/dev/kmsg`` 以 Linux 的字符设备号 ``1:11`` 提供内核日志。每次打开独立记录
读取位置，``dup`` 和 ``fork`` 共享打开描述的游标。每次读取返回一条包含优先级、
序号和启动后微秒时间的完整记录。缓冲区无新记录时，阻塞读取可被信号中断，
非阻塞读取返回 ``EAGAIN``。读取落后于日志环时返回 ``EPIPE`` 并定位到最旧
的可读记录。poll 和 epoll 可等待新记录并报告溢出。记录格式为
``priority,sequence,timestamp,flags;message``。时间单位为微秒，反斜杠和非可打印字节
使用 ``\xNN`` 转义，设备记录可以附带缩进的 ``SUBSYSTEM=`` 和 ``DEVICE=`` 行。

``lseek(fd, 0, SEEK_SET)`` 定位到最旧记录，``SEEK_END`` 定位到当前末尾，
``SEEK_DATA`` 定位到上次用 ``syslog(2)`` 清除时记下的序号。清除独立于日志环
淘汰和各描述符的游标。用户态每次 ``write`` 或 ``writev`` 写入一条记录，
可带 syslog 的 ``<优先级>`` 前缀。用户态记录使用非内核 facility。

``syslog(2)`` 支持快照读取、读取后清除、共享顺序读取、缓冲区查询及控制台
级别控制。``/proc/kmsg`` 与 ``syslog(2)`` 的顺序读取共享游标，打开时检查
初始用户命名空间中的 ``CAP_SYSLOG``。``kernel.dmesg_restrict`` 默认启用并
限制日志读取权限。``kernel.printk`` 按顺序显示控制台级别、默认消息级别、
最小控制台级别和默认控制台级别。``kernel.printk_devkmsg`` 选择
``ratelimit``、``on`` 或 ``off``。启动参数 ``printk.devkmsg=`` 固定该选择。

前台虚拟终端
============

``KDSETMODE`` 重复设置当前文本或图形模式时保持画面和显示代数，返回成功。
图形程序可以在每次刷新前声明 ``KD_GRAPHICS``，已有 framebuffer 内容保持有效。

文本虚拟终端的 ``K_XLATE`` 和 ``K_UNICODE`` 键盘模式均支持 ``Ctrl+Alt+F1``
至 ``Ctrl+Alt+F6`` 切换，遵循既有终端交接流程。Unicode 模式保留 UTF-8 输入。

内核通过 ``/sys/class/tty/ttyN/dev`` 和 ``/sys/dev/char/4:N`` 发布
``tty0`` 至 ``tty6`` 的设备号和链接。每个虚拟终端独立保存键盘锁状态。``KDGKBLED``
写回一个字节，低三位表示当前状态，第 4 至 6 位表示默认值。``KDSKBLED`` 接受相同布局的整数，要求调用者拥有该控制终端或
``CAP_SYS_TTY_CONFIG``。

有虚拟终端时，只读的 ``/sys/class/tty/tty0/active`` 通过类链接访问
``/sys/devices/virtual/tty/tty0/active``，读取返回当前前台终端的名称，如
``tty1`` 加换行。前台实际切换时唤醒等待者；仅修改图形模式、仅请求切换
或拒绝交接不会通知。

每次打开独立记录读取进度，复制的描述符共享该记录。首次读取前及未读取的
切换后，poll/epoll 即使兴趣掩码为零也报告 ``POLLERR``/``EPOLLERR``；订阅
优先事件时也报告 ``POLLPRI``/``EPOLLPRI``。通知不会被 poll 消耗；从文件
开头再次读取会获取当前终端并确认通知。分段读取可读完现有快照；多次切换
可以合并，即使切回原终端也会通知。

framebuffer 设备发现
====================

存在 framebuffer 时，``/sys/class/graphics/fb0`` 和 ``/sys/dev/char/29:0``
指向 ``/sys/devices/virtual/graphics/fb0``。设备的 ``dev`` 返回 ``29:0``，
``subsystem`` 链接到 ``/sys/class/graphics``，``uevent`` 提供 ``MAJOR``、
``MINOR`` 和 ``DEVNAME=fb0``。udev 可通过该身份及现有合成设备事件接口发现
``/dev/fb0``，供 Plymouth 等用户态 framebuffer 程序使用。

cgroup v2
=========

``mount("none", "/sys/fs/cgroup", "cgroup2", flags, data)`` 挂载统一控制组层级。
``/proc/filesystems`` 将其列为 ``nodev``，``statfs`` 返回 ``0x63677270``。
所有挂载共享同一层级和 inode 身份，包括最后一次卸载后的重新挂载；只读等挂载点
策略独立。

控制组目录与每个控制文件分别保存所有者、组和权限位。通过标准
``chmod``/``chown`` 变更某个 inode 不会影响同组的其他 inode；只读挂载
拒绝变更。控制器停用并重新启用时生成新的控制文件，旧文件的权限不会继承。

命名空间
--------

``CLONE_NEWCGROUP`` 将调用者当前所属控制组设为新命名空间的根。
``/proc/<pid>/cgroup`` 相对于读取进程的命名空间根显示路径。新建 cgroup2 挂载
从该根显示子树，``fsopen()`` 创建的配置描述符保留当时的命名空间。
``setns()`` 接受 ``/proc/<pid>/ns/cgroup`` 句柄，要求调用方和目标所有者的用户
命名空间都授予 ``CAP_SYS_ADMIN``。

初始 cgroup 命名空间可以启用 ``nsdelegate``。启用后，通过控制文件发起的迁移
要求源组和目的组都位于打开文件时的命名空间根以下。该根的控制文件仅允许
写入用于委派的接口，包括 ``cgroup.procs`` 和 ``cgroup.subtree_control``。

权限委派
--------

管理者可通过目录权限委派子树。对实际父目录有写入和搜索权限的调用者可以
创建子组，或删除没有活任务和子组的非根组；删除还受目录 sticky 位约束。
授予 ``cgroup.subtree_control`` 写权限只允许调整本组向下启用的控制器，
不改变本组由父级管理的配额。管理者可另外通过 ``pids.max`` 自身的所有权和
权限位授权普通用户修改该组的配额；创建线程时仍检查本组及所有祖先的上限。

可写控制文件在打开时检查其精确 inode 的权限，成功打开的描述符保留写入授权。
随后更改权限或调用者凭据不撤销该描述符的授权；重新打开及直接路径写入检查
当时的权限。非法配额命令返回 ``EINVAL`` 并保留原上限，只读挂载返回 ``EROFS``。
非根组的 ``cgroup.kill`` 是只写控制文件。写入 ``1`` 会向该组及所有后代
组中的进程发送进程级 ``SIGKILL``。

迁移进程需要对目的组的 ``cgroup.procs`` 有写权限，也需要对源组与目的组最近
共同祖先的 ``cgroup.procs`` 有写权限。共同祖先可以是源组或目的组自身。
祖先检查在迁移前执行，使用打开文件时保存的文件系统凭据（包括附加组），
不因复制、传递描述符或写入者的凭据变化而扩大权限。未获授权时返回
``EACCES``，不修改任何线程的归属。

成员与事件
----------

向 ``cgroup.procs`` 写入 PID 或 TID 会迁移该进程的所有活线程，不迁移子进程；
写入 0 选择调用者。读取该文件列出本组的进程 ID；只读的 ``cgroup.threads``
列出本组的线程 ID。``/proc/<pid>/cgroup`` 以 ``0::/路径`` 报告成员身份，
不依赖控制组层级挂载在何处。

非根组的 ``cgroup.events`` 中，``populated`` 表示本组或后代是否仍有活线程，
不包含僵尸；``frozen`` 表示冻结请求已对本组和后代生效，且本组不再有运行中的线程。
写入非根组的 ``cgroup.freeze`` 为 ``1`` 会请求冻结整个子树，写入 ``0`` 会清除该组的
本地请求。读取该文件只报告本地请求，因此父组冻结时，子组可显示 ``0``，而
``cgroup.events`` 显示 ``frozen 1``。对 ``cgroup.events`` 使用 ``poll`` 或 ``epoll``
监听 ``POLLPRI`` 可获知 ``populated`` 或 ``frozen`` 的变化；从偏移 0 读取该文件
会确认当前值。``pids.events``、``pids.events.local`` 的变化由 VFS worker 合并后
发出 inotify ``IN_MODIFY``。被删除的组或已停用的控制器文件不再接受读写；
保留的 inode 不会指向后来创建的同名组或文件。仍保留成员引用的僵尸显示
`` (deleted)`` 后缀。

CPU 控制器与用量
----------------

每个组始终提供只读的 ``cpu.stat``，依次输出 ``usage_usec``、``user_usec``
和 ``system_usec`` 三行。总量为用户态与内核态时间之和，每项均以微秒表示，
达到 64 位无符号上限时饱和。组内任务的实际运行时间使用调度器的单调时钟以微秒结算，
在多个 CPU 上并行运行的时间分别累加。

每段 CPU 时间计入当时所属的组及其所有祖先；根组同时统计直接归属根组的任务。
读取先在调度器锁下结算所有在线 CPU，重复读取仅累计新增的时间。进程迁移先
结算原组的运行时间，再切换所有活线程的归属，已累计的历史保留在原组和祖先。

任务进入就绪、阻塞或退出状态后，仍持有 CPU 归属的最后一段执行继续计入原组，
直至 CPU 归属退休。删除子组后，祖先保留已累计的历史；同名新组从零开始。
``cpu`` 控制器由根组向下启用后，子组出现可写 ``cpu.max``，并在
``cpu.stat`` 中增加 ``nr_periods``、``nr_throttled`` 和 ``throttled_usec``。
``cpu.max`` 接受 ``max <period>`` 或 ``<quota> <period>``，时间单位为微秒。
省略 period 时保留当前周期。period 范围为 1,000 至 1,000,000，有限 quota
至少为 1,000，默认为无限。组内各 CPU 共用配额，超出配额的任务等到下一周期。
本地 APIC 可以提前触发调度，在短配额用尽和空闲 CPU 等待配额补充时使用。

``cpu.weight`` 默认为 100，允许设置 1 至 10,000。兄弟组竞争 CPU 时，公平调度器
按权重分配时间，组内任务继续按 nice 值竞争。多核上的组权重按各 CPU 的就绪负载
分配，嵌套组在父组的份额内竞争。``cpu.weight.nice`` 可用 -20 至 19 设置同一个
权重，读取时返回最接近的 nice 值。根组没有这两个控制文件。

CPU 计量和节流适用于当前公平调度用户任务。``cpu.stat`` 的基础用量行始终可见，
扩展节流计数仅在该组启用 CPU 控制器时出现。

内存控制器
----------

``memory`` 控制器由根组向下启用后，子组提供 ``memory.current``、
``memory.stat``、可写的 ``memory.high`` 和 ``memory.max``、``memory.events`` 和
``memory.events.local``。内核把匿名页、文件页缓存、共享内存和页表计入
首次分配所在的组及其祖先。文件对象、任务对象和管道缓冲区等内核分配也计入
限额。进程迁移后，新分配计入目标组，共享物理页只计一次。原组保留已有分配
的记账，直至最后一个引用释放。换出页保留原组归属，换入时恢复驻留记账。

``memory.max`` 默认是 ``max``，有限值向下按页对齐。达到限额时，内核在
受限子树内回收文件页或换出匿名页和共享页。回收不足时，在该子树内选择
OOM 目标。降低限额的阻塞写入会运行回收，使用 ``O_NONBLOCK`` 的写入
由后续分配触发限额处理。``memory.events`` 累计子树事件，
``memory.events.local`` 记录本组事件。

``memory.high`` 默认是 ``max``，有限值同样向下按页对齐。用量超过该值时，
内核在受限子树中尝试回收，回收不足时会节流引起超限的内存分配。
这是可暂时超过的软限额，回收过程不会触发 OOM。阻塞写入会尝试降到新限额，
带 ``O_NONBLOCK`` 的写入由后续分配触发回收。分配者超限回收时更新
``memory.events`` 和 ``memory.events.local`` 的 ``high`` 计数。
可用 inotify 的 ``IN_MODIFY``、``POLLPRI`` 或 ``EPOLLPRI`` 监听事件变化。
从偏移 0 读取事件文件会确认当前事件。

启用 ``CONFIG_SWAP`` 时，子组提供 ``memory.swap.current`` 和可写的
``memory.swap.max``。用量按字节统计本组和后代持有的交换槽，默认上限为
``max``，有限值向下按页对齐。分配交换槽同时检查页所属组和各级祖先的额度，
每个共享页的交换槽只计一次。降低上限会限制后续换出，已换出的页保留到原有引用释放。
``memory.swap.events`` 记录因组上限失败的 ``max`` 事件和全部交换槽分配失败的
``fail`` 事件，支持与 ``memory.events`` 相同的通知方式。

PID 配额
--------

``cgroup.controllers`` 在根组列出 ``cpu memory pids``。向
``cgroup.subtree_control`` 写入可独立启用这三个控制器，例如 ``+cpu +memory +pids``。
非根组必须先从父组继承相应控制器，才能向下启用。非根组有直接成员时，启用
``memory`` 返回 ``EBUSY``。仅有后代组含成员时可以向下启用控制器。
非根组可在子组均无成员时，同时保留直接成员并为子组启用 ``cpu`` 或 ``pids``。
此时 ``cgroup.type`` 为 ``domain threaded``，后代域组显示 ``domain invalid``。
向无效域迁入进程或在其中启用子组控制器，以及在 ``domain threaded`` 组启用
``memory``，均返回 ``EOPNOTSUPP``。停用控制器须从下往上进行。

``pids`` 控制器向子组提供 ``pids.max``、``pids.current``、``pids.peak`` 和事件计数。
``pids.max`` 默认为 ``max``。降低上限或迁移线程可以使计数超过上限；以后创建的
线程若超过本组或祖先的上限，则返回 ``EAGAIN``。

配额按照线程计数，且只在创建成功时计入。普通线程退出后，在最后的 CPU 归属
退休时释放其配额；可等待的僵尸仍计入 ``pids.current``，直至实际回收且 CPU
归属已退休。带 ``WNOWAIT`` 的等待不回收配额。
``pids.events.local`` 记录本组触发的拒绝，``pids.events`` 还累计后代的拒绝。

``memory_recursiveprot`` 是兼容性挂载参数。

验证范围
========

``tools/test_mount_backend.py`` 覆盖 devtmpfs 共享挂载、元数据、设备号、符号
链接、设备增删、用户替换、挂载策略和内存不足重试，也验证 devpts 实例隔离、
选项、绑定、端点生命周期、编号回收及失败回滚。``tools/test_linux_pty.py``
覆盖 PTY ABI、会话与主端挂断行为。控制组挂载、委派边界及 inotify 也由
``tools/test_mount_backend.py`` 覆盖；``tools/test_cgroup_scheduler.py`` 检查真实
调度器的 PID 配额拒绝、创建回滚、退出及回收，双 CPU 用户态与内核态统计、
迁移结算、退出尾段、空闲 CPU 和已删除子组的历史，以及 ``cpu.max`` 节流和
``memory.max`` 页记账。``tools/tests/cgroup_memory_abi_test.c`` 对照 Linux 来宾
验证迁移、共享页归属、祖先限额和降限时的 OOM 行为。

``tools/tests/cgroup_memory_high_abi_test.c`` 对照 Linux 来宾验证
``memory.high`` 的页对齐、阻塞和非阻塞写入、文件页回收、分配者节流、
层级事件通知以及停用和重新启用控制器时的描述符行为。

``tools/tests/cgroup_swap_max_abi_test.c`` 在 VirtIO-Block 交换区上对照 Linux
验证组和祖先的 Swap 上限、当前用量、事件，以及私有匿名页和 memfd 页换入后的内容。

FUSE 和 SlateNTFS
=================

默认配置 ``CONFIG_FUSE_FS=y`` 提供字符设备 ``/dev/fuse``（10:229），
以及 ``fuse`` 和块设备支持的 ``fuseblk`` 挂载类型。每次打开设备建立独立
连接。文件系统守护进程通过 Linux FUSE 7.x 协议读请求、写响应。协议上限为
7.23，启用的可选能力由 INIT 双方协商。读取和写入请求的大小上限至少为 4 KiB，
以覆盖一个文件缓存页。ReliefOS 的生产 NTFS 路径是 SlateNTFS 0.8.2、libfuse3
和 ``reliefos-ntfs``。Fileman 与 Diskmgr 只读挂载，命令行工具可显式选择读写或
只读模式。NTFS 磁盘格式、日志检查、Windows 休眠检查和安全标识处理由 SlateNTFS
实现。

普通读取和写入按协商上限分成多条请求。守护进程在部分传输完成后返回错误时，
调用者收到已接受的字节数。普通 I/O 的共享文件偏移只推进这些字节，位置式 I/O
保持共享偏移。守护进程返回的 ``EAGAIN`` 和内核等待响应分别处理。

守护进程可用 ``FUSE_NOTIFY_INVAL_INODE`` 使已知节点的属性缓存失效。
负偏移只影响属性；非负偏移也使指定范围内的干净共享映射页失效，长度为 0
或负数时覆盖余下范围。失效通知不会丢弃脏页或解除锁定的映射。
本连接中未登记的节点返回 ``ENOENT``；此接口不处理目录项或其它类型的通知。

挂载需要初始用户命名空间中的 ``CAP_SYS_ADMIN``。内核按 ``user_id``、
``group_id`` 和 ``allow_other`` 检查连接访问权限。``default_permissions``
使用内核的 Unix 模式位检查。``reliefos-ntfs`` 在用户态处理 NTFS 的安全映射和 ACL。
``fuseblk`` 持有确切的块设备和分区身份，阻止重叠的文件系统以及不相关的
直接块写入。物理媒体移除会中止连接，重新插入设备需要新挂载。

缓存式 ``MAP_SHARED`` 映射、普通 I/O 和 fork 后的共享映射访问同一个文件页；
写回保留打开的守护进程句柄和文件身份。同步操作等待页写回和文件系统同步，
截断使新 EOF 后完整映射页的访问收到 ``SIGBUS``。每个打开文件描述记录
其所观察的写回失败。显式 ``close()`` 等待共享映射写回后再请求守护进程
执行 FLUSH。文件同步操作会清除供关闭时读取的 inode 写回错误标记，其他打开文件描述
仍可通过各自的同步操作获知该错误。守护进程退出或介质移除后，
后续请求和同步操作报告连接或 I/O 错误，
原挂载仍可卸载。可捕获信号触发 ``FUSE_INTERRUPT``，原始系统调用消费守护进程的最终响应后
才进入信号处理器。守护进程可以用 ``EAGAIN`` 重试中断通知，或用 ``ENOSYS`` 禁用中断通知。
普通卸载等待同步和守护进程的 DESTROY。延迟卸载先移除目录树入口，
已打开的文件和待写回的页保持其原有挂载引用。只读挂载打开的卷重新启用
写入需要重新挂载，以便守护进程按读写模式重新校验卷。

生产 FUSE 路径的 ``fallocate()`` 报告 ``EOPNOTSUPP``，
glibc 的 ``posix_fallocate()`` 可以通过普通 I/O 回退。``renameat2()`` 的
``RENAME_NOREPLACE`` 在目标存在时报告 ``EEXIST``，目标不存在时将请求发送给
守护进程。备用数据流和 EFS 没有生产用户态接口。

ReliefOS 的 ``tools/test_ntfs_qemu.py`` 使用此仓库的 NTFS/POSIX 来宾探针。
它从启动介质运行 ``reliefos-ntfs``，覆盖整盘及 512 字节、4 KiB 逻辑扇区的 GPT
VirtIO 和 NVMe 数据盘、USB 存储热拔插、用户映射、ACL、稀疏文件、压缩文件和 NTFS 命名数据流，
并在 Linux 宿主机上重新检查卷及写回数据。
用例还会终止处于读写模式的 ``reliefos-ntfs``，检查已打开描述符的错误、卸载、重新读写挂载及
崩溃前后已同步数据的持久性。
整盘用例写满 NTFS 后检查 ``ENOSPC``、文件偏移、有效数据和共享映射写回，
释放预留空间后继续写入并重试映射同步，再通过只读重挂载和 Linux 宿主机回读核验。
故障回归另检查最后一个名字删除后的 inode 生命周期，以及守护进程异常退出
后的 MFT 和数据簇回收。覆盖式重命名和 unlink、mkdir、rmdir、symlink、hard-link
及大文件 truncate 测试重放 QEMU 记录下的写入请求前缀，要求恢复后的文件名、inode、
内容及分配位图一致。矩阵还覆盖单一请求内部的扇区撕裂、写入重排序和 flush 边界，
并在同一卷上再次挂载核对恢复结果。

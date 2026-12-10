========================
Multiple network devices
========================

ReliefNT 为每个受支持的 Ethernet PCI 功能分配独立网络接口。e1000、e1000e、
i225、r8169、rtl8139 和 vmxnet3 可以同时注册，多张相同型号网卡也分别拥有设备状态和 DMA 环。

Device identity
===============

``lo`` 的 ifindex 为 1。硬件接口从 ifindex 2 开始递增，名称为
``eth<ifindex-2>``。接口在一次启动内保持名称和索引，移除后保留索引空洞。
例如卸载拥有 eth0、eth1 的驱动后，仍存在的 eth2 继续使用原来的编号。
重新加载驱动时，新设备获得新的索引和名称。

私有 ``include/reliefnt/net_device.h`` 的 ``driver_register_netdev`` 接收
版本化回调表、每设备上下文和索引输出。管理器复制回调表，将其与原驱动 owner
绑定，回调前固定 owner，释放服务锁后执行回调。初始化成功后发布接口。
驱动关闭回调接入、排空引用并停止自身全部设备后，管理器移除对应接口。
停止失败的设备保留 DMA 和模块代码，后续卸载可以重试。

e1000 和 e1000e 的链路状态查询在每个设备、每个时钟 tick 内复用一次硬件采样，避免短时间内反复读取同一个 MMIO
寄存器。e1000e 发送前另行检查当前链路。收包轮询和协议定时器照常运行。

e1000 把帧提交到 DMA 环后立即返回，仅在环满时等待可重用的描述符。
e1000 和 e1000e 每回收 8 个接收描述符更新一次硬件队列尾指针，队列排空时立即归还余下的描述符。
e1000e 优先使用 MSI 收包。IRQ 只应答硬件并安排任务上下文收包。任务发现
队列已空时重新打开通知并复查描述符，以处理这段时间到达的数据。MSI
分配失败时继续轮询，卸载时先关闭 IRQ 并等待回调退出，再停止 DMA。

同步收包在完整一轮网卡都没有新数据或协议工作时结束，每次最多处理 32 轮。
收到丢弃的描述符、推进 TCP 发送或投递 loopback 数据时继续处理。
UDP 单播通过轮询网卡发出后，如果随即检查收包且队列为空，内核会再检查
一次出站网卡。每次最多使用约 180 微秒的检查预算，所有接口每个时钟
tick 合计最多 2 毫秒，并有尝试次数上限。IRQ 网卡通过现有的就绪通知唤醒
等待 ``poll()`` 的任务。

旧 ``e1000_*`` 服务入口和 ReliefOS 旧网络管理请求查询首个存活接口。
旧驱动 API 表和公开用户结构继续使用原布局。新设备接口属于 ReliefNT 私有
内核接口，原生模块通过精确构建 ABI 关联。

Configuration and routing
=========================

每张网卡拥有独立的行政状态、IPv4 地址、掩码、广播地址和默认网关。
IPv4 路由优先使用最长前缀，再比较 metric 和接口索引。绑定本机源地址和
``SO_BINDTODEVICE`` 的 socket 按其约束选路。ARP 缓存按接口和下一跳地址
区分。TCP 路由变化时重新检查下一跳 MAC，向本机 NIC 地址发送的 TCP、UDP
保留目标接口身份。

IPv6 地址、路由、邻居、多播成员、待发包、重组和 PMTU 按网络空间隔离，并携带该空间的 ifindex。逐链路状态通过动态分配管理，RA、RS、DAD、MLD 和发现定时分别推进。不同链路可以使用相同 link-local 地址，socket 的作用域与设备绑定须一致。IPv6 表和队列的容量按网络空间分别计量，耗尽时返回错误。

Linux 网络管理入口覆盖按名称、索引查询，IPv4/IPv6 地址和路由操作，以及行政状态开关。查询使用 socket 创建时保留的网络，接口配置修改需要该网络 user owner 的 ``CAP_NET_ADMIN``。首次设置 ``SO_BINDTODEVICE`` 允许普通进程，更改已有设备绑定需要该 owner 的 ``CAP_NET_RAW``。AF_PACKET 和 raw socket 的创建同样要求该 owner 的 ``CAP_NET_RAW``。

设备直接接收软件提交的帧，发送队列交由各设备的有界 DMA 环管理。
``SIOCGIFTXQLEN`` 报告的软件队列长度为 0。硬件 MTU 为 1500。

.. code-block:: sh

   ip link show
   ip addr show dev eth1
   ip link set dev eth1 up
   ip addr add 192.0.2.10/24 dev eth1
   ip route add default via 192.0.2.1 dev eth1 metric 100
   ip -6 addr add 2001:db8:1::10/64 dev eth1
   ip -6 route add default via fe80::1 dev eth1
   networkctl renew eth1  # Interface managed by systemd-networkd with DHCP enabled.
   cat /proc/net/dev /proc/net/route /proc/net/arp /proc/net/if_inet6

``/proc/net/dev`` 列举所有已登记接口，包括未分配 IPv4 地址或行政关闭的设备。
``SIOCGIFCONF`` 按 Linux 的 IPv4 地址列表语义输出 loopback 和有地址的接口。
枚举硬件接口可使用 rtnetlink 或 ``/proc/net/dev``，并按名称查询 ifindex。

IPv6 host controls
==================

``/proc/sys/net/ipv6/conf/<all|default|interface>/`` 提供 ``disable_ipv6``、``accept_ra``、``hop_limit``、``addr_gen_mode`` 和 ``use_tempaddr``。配置和协议状态由网络空间持有。打开的文件保留目标网络和稳定 ifindex，接口改名或调用者切换网络后继续操作原目标，接口移除后返回 ``ENODEV``。

控制文件为 0644，读取公开，写入按当前凭据检查全局 root 身份或目标网络 user owner 的 ``CAP_NET_ADMIN``，只读挂载仍拒绝写入。整数输入接受符号、十六进制、八进制及首尾 ASCII 空白，溢出和非法输入返回 ``EINVAL``。非零偏移写入消耗输入而不改变配置。

默认值为启用 IPv6、``accept_ra=1``、``hop_limit=64``、``addr_gen_mode=0`` 和 ``use_tempaddr=0``。修改 ``default`` 影响随后创建的接口，已有接口包括行政关闭的接口保留原值。写入 ``all/disable_ipv6`` 或 ``all/addr_gen_mode`` 同时更新默认值和现存接口，其他 ``all`` 控制保留独立值。

``disable_ipv6`` 接受 0 和 1，禁用时清理链路 IPv6 状态并停止收发。重新启用时按链路配置恢复自动地址。``accept_ra`` 接受 0、1 和 2，0 停止内核 RA 处理和 RS，1 与 2 启用当前主机模式的 RA 处理。官方 networkd 将该值设为 0 后，通过自己的发现协议处理 RA。``hop_limit`` 接受 1 至 255，供未指定跳数的实际发包使用，内核接收的有效 RA 可以更新该值。

``addr_gen_mode`` 支持 EUI64 模式 0 和关闭自动链路本地地址的模式 1，切换为 1 保留已有地址。模式 2、3 和正数 ``use_tempaddr`` 返回 ``EOPNOTSUPP``，稳定隐私地址和临时地址生成仍待实现。``RTM_SETLINK`` 和 ``RTM_NEWLINK`` 接受 ``IFLA_AF_SPEC`` 下的 ``AF_INET6/IFLA_INET6_ADDR_GEN_MODE``，查询和链路通知回报实际模式，嵌套属性允许 ``NLA_F_NESTED`` 标记。

启用控制先检查地址、路由和多播容量，再更新配置及协议表。分配或容量失败保留可见配置和协议状态，可在资源释放后重试。普通 Ethernet 链路在自动地址表耗尽时仍可用于手动地址配置。IPv4 次地址提升控制 ``promote_secondaries`` 仍待接入。

IPv6 raw and ping errors
========================

IPv6 raw socket 和 ICMPv6 ping socket 支持 ``IPV6_RECVERR``，每个 socket 独立保存最多 32 条扩展错误。错误记录持有被引用报文的上层载荷、原目标地址、``sock_extended_err`` 和产生错误的节点地址，按创建网络、接口、作用域、本地地址及连接目标匹配。ping socket 还校验 Echo Request 类型、code 和 identifier。

``recvmsg(MSG_ERRQUEUE)`` 返回扩展错误控制消息，``recvfrom(MSG_ERRQUEUE)`` 返回载荷和原目标地址。外部 ``MSG_PEEK`` 仍消费一条错误，空错误队列返回 ``EAGAIN``。内部换页探测保留记录，输出内存准备成功后才消费。普通收包队列独立保留。``SO_ERROR`` 清除待报告 errno 后，未读扩展错误仍产生 ``POLLERR``。

关闭 ``IPV6_RECVERR`` 清理扩展错误队列并保留待报告 errno。队列满或分配失败保留已有记录及待报告错误，最后关闭 socket 时释放全部队列和网络引用。

Validation
==========

``tools/test_net_device.py`` 验证多个 owner、独立回调、计数和索引生命周期。
``tools/test_net_rx_budget.py`` 验证 64 包中断收包预算、公平调度、同步空轮询退出和 UDP
收包复查预算。e1000 与 e1000e 的宿主测试检查 DMA 环、描述符发布及 MSI 回退。
``tools/test_net_multi_interface.py`` 验证 ioctl、rtnetlink 和逐接口选路。
``tools/test_net_multinic_data.py`` 验证 ARP、UDP 输出和 AF_PACKET 隔离。
既有 TCP、UDP 和 IPv6 定向套件覆盖对应传输的设备绑定、作用域与资源清理。

``tools/test_ipv6_protocol.py`` 覆盖控制值、协议副作用、默认继承、网络隔离和容量失败重试。``tools/test_ipv6_control.py`` 覆盖 networkd 嵌套地址生成属性、查询及权限。``tools/test_procfs.py`` 覆盖控制文件的 VFS 生命周期、当前凭据、解析、只读挂载、改名、移除和内存失败。

``tools/test_ipv6_transport.py`` 使用实际 raw/ping 实现验证扩展错误、identifier 和网络隔离、队列容量、分配失败与关闭清理，并通过实际 ``recvmsg`` 入口验证辅助数据和换页重试期间的安全消费。

``tools/tests/multinic_guest.c`` 是标准 socket 用户程序探针，由 ReliefOS 的
``tools/test_multi_nic_qemu.py`` 放入私有来宾执行。来宾使用两张 e1000 和
一张 e1000e，验证独立 DHCP、IPv4/IPv6、并发 TCP/UDP，以及模块卸载期间
另一 owner 的活动 TCP 连接。完整桌面镜像与实体硬件的运行验证分别记录。
VMware 验证未完成。

References
==========

* `Linux network device socket interface <https://man7.org/linux/man-pages/man7/netdevice.7.html>`_
* `Linux packet sockets <https://man7.org/linux/man-pages/man7/packet.7.html>`_
* `IPv6 scoped address architecture, RFC 4007 <https://www.rfc-editor.org/rfc/rfc4007>`_

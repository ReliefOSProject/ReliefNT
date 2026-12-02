==========
IPv6 双栈
==========

接口与报文
==========

IPv6 与 IPv4 共用描述符、等待队列、权限和网络执行上下文。应用使用 Linux
x86-64 socket ABI 和 POSIX socket 调用，不需要 ReliefNT 私有 IPv6 调用。
``AF_INET6`` 为 10，``sockaddr_in6`` 大小为 28 字节；地址和端口为网络字节序，
``sin6_scope_id`` 是接口索引。默认 ``lo`` 为 1，首个物理接口 ``eth0`` 为 2。
链路本地地址需要正确的区域标识。

TCP、UDP 和 raw socket 的 ``bind`` 与 Linux 一样，只对需要区域标识的地址
使用 ``sin6_scope_id``。绑定 ``::``、``::1``、IPv4 映射地址或其他无此需求的
地址时忽略该字段，避免将旧版 Netty 留下的未初始化值误判为不存在的网卡。
链路本地地址及接口／链路本地多播地址仍校验接口；``SO_BINDTODEVICE``
指定的设备绑定继续生效。

实现包含 UDP、TCP、ICMPv6 raw socket、回环、以太网 IPv6、邻居发现、重复地址
检测、路由器发现和 SLAAC。地址与默认路由按通告有效期维护；SLAAC 地址遵守
RFC 4862 的两小时有效期保护。处理 IPv6 校验和、扩展首部、源端分片、乱序重组、
重叠分片拒绝及 Packet Too Big。IPv6 路由器不应在转发路径代替发送端分片。
协议维护在可调度的任务上下文执行，不在原始中断中进行阻塞内存回收。

IPv6 socket 默认允许 IPv4 映射地址；应用可在绑定前使用 ``IPV6_V6ONLY``
限制为 IPv6。``IPV6_RECVPKTINFO`` 和 ``IPV6_RECVHOPLIMIT`` 提供接收接口、
目标地址和 hop limit，便于实现标准协议客户端。保留 Linux 客户端使用的兼容
hop-limit 辅助数据及 raw ICMPv6 checksum/filter 选项。未知选项返回错误，
不能将未实现功能报告为设置成功。

``SOL_SOCKET`` 的 ``SO_BINDTODEVICE`` 在 socket 创建网络中按名称查找设备，空名称解除绑定。``SO_BINDTOIFINDEX`` 的编号为 62，按 ``int`` 接口索引设置或查询同一绑定。正索引允许对应尚不存在或已删除的设备，负值返回 ``EINVAL``，0 解除绑定。两者的绑定均属于 socket 创建网络，任务切换网络或传递 FD 后继续使用该网络。当前已有非零绑定时，修改绑定或解绑需要创建网络 user owner 的 ``CAP_NET_RAW``。

IPv4 选项与 UDP 消息
================================

UDP 和 packet socket 的 ``SO_PRIORITY`` 保存有符号整数优先级，默认 0。0 至 6 可直接设置，其他值需要 socket 创建网络 user owner 的 ``CAP_NET_RAW`` 或 ``CAP_NET_ADMIN``。用户内存或权限检查失败保留原值。

UDP 的 ``IP_TOS`` 默认 0，保存输入低八位并写入实际 IPv4 首部，包含 DSCP 和 ECN 位。TOS 变化同时按 Linux 的 TOS 映射更新 socket 优先级。``IP_FREEBIND`` 默认关闭，开启后允许绑定尚未配置的 IPv4 地址及 IPv4 映射地址。端口冲突、设备绑定、特权端口授权和创建网络范围仍按原规则检查，发送继续要求有效路由。

UDP 的 ``IP_UNICAST_IF`` 和 ``IPV6_UNICAST_IF`` 分别保存 IPv4 和 IPv6 的默认单播出口。设置与查询均使用网络字节序的 32 位接口索引，设置长度必须恰好为 4 字节。0 清除配置，非零索引必须存在于 socket 创建网络中，否则返回 ``EADDRNOTAVAIL``。已有设备绑定时设置非零索引返回 ``EINVAL``。普通用户可设置这些选项，接收筛选继续使用原有设备绑定。消息级接口、显式 scope 和设备绑定优先于默认单播出口；IPv4 映射发送使用 IPv4 配置。

UDP 的 ``SO_TIMESTAMP_OLD`` 和 ``SO_TIMESTAMP_NEW`` 返回 realtime 微秒时间戳，支持原生 IPv4、IPv6 和 IPv4 映射报文。启用时在入队采样，接收前才启用则在首次接收时采样。``MSG_PEEK`` 和切换时间戳格式保留已有样本，关闭选项后停止交付时间戳。时间戳通过 ``SOL_SOCKET`` 辅助消息返回，可与 IP packet info 和 TTL 同时使用。输出内存准备失败保留队列，控制区不足设置 ``MSG_CTRUNC``。

UDP 和 TCP 的 IPv4 及 IPv4 映射通信支持 ``SOL_IP`` 的 ``IP_TTL``、``IP_PKTINFO``、``IP_RECVTTL`` 和 ``IP_MTU_DISCOVER``。TTL 默认 64，接受 1 至 255，设置 -1 恢复默认值。接收辅助信息选项默认关闭。MTU discovery 默认 ``IP_PMTUDISC_WANT``，接受从 ``IP_PMTUDISC_DONT`` 到 ``IP_PMTUDISC_OMIT`` 的 0 至 5。当前 IPv4 输出仅在 ``DO`` 或 ``PROBE`` 时设置 DF，其余模式清除 DF。这些模式的设置与查询支持有上述报文效果，完整 IPv4 PMTU 探测与分片仍有实现边界。

TCP 被动建立的子连接继承上述四项 IPv4 选项，IPv6 hop limit 与 PMTU 配置独立保存。TCP 上的 ``IP_PKTINFO`` 和 ``IP_RECVTTL`` 保存配置并由子连接继承，接收辅助数据由 UDP 路径提供。

TCP IPv6 socket 支持 ``IPV6_RECVPKTINFO`` 和 ``IPV6_RECVHOPLIMIT`` 的独立状态，默认关闭，任意非零设置值查询为 1，零查询为 0。原生 IPv6 和 IPv4 映射的被动子连接继承这两项，建立后各自保存状态。TCP 保存这些接收配置，当前 ``recvmsg()`` 仅交付流数据，UDP 提供上述接收辅助数据。

TCP 开放文件描述的最后一个引用关闭时，未连接的绑定端点及 listener 立即释放端口、缓冲区和创建网络引用，服务可立即重新绑定监听地址。已有关联对端的端点继续按协议状态回收，排队数据、FIN 和 TIME_WAIT 保留各自的生命周期。

UDP IPv4 多播提供 ``IP_MULTICAST_IF``、``IP_MULTICAST_TTL``、``IP_MULTICAST_LOOP``、``IP_MULTICAST_ALL`` 及 ``IP_ADD_MEMBERSHIP`` / ``IP_DROP_MEMBERSHIP``。接口选择支持 ``in_addr``、``ip_mreq`` 和 ``ip_mreqn``，成员操作支持后两种布局。多播 TTL 默认 1，-1 恢复默认值，0 仅本地投递。loop 和 all 默认开启。接收按创建网络、组地址、入站接口、端口和已连接对端筛选，并向所有匹配的 socket 投递。``IP_MULTICAST_ALL=1`` 可使用同网络其他 socket 的组成员资格，设置 0 后仅使用本 socket 成员资格。

多播发送在创建网络中选择路由和源地址，以太网目的地址使用 ``01:00:5e`` 加组地址低 23 位的映射。TTL 为 0 或选择 loopback 时仅按 loop 设置进行本地投递。非初始网络的发送受其可见接口限制。当前成员资格用于本地接收筛选，尚未实现 IGMP 报告与查询，启用 IGMP snooping 的网络可能需要额外配置才能转发流量。

UDP ``recvmsg()`` 在启用 IPv4 选项后通过 ``SOL_IP/IP_PKTINFO`` 和 ``SOL_IP/IP_TTL`` 返回实际入站接口、目的地址和 TTL，IPv4 映射报文也使用该布局。``in_pktinfo.ipi_addr`` 为报文目的地址，``ipi_spec_dst`` 为接收接口的本地 IPv4 地址，``ipi_ifindex`` 为入站接口索引。原生 IPv6 使用 ``IPV6_PKTINFO`` 和 hop-limit 辅助数据。控制缓冲区不足设置 ``MSG_CTRUNC``，载荷截断设置 ``MSG_TRUNC``，支持 ``MSG_PEEK``。向量 I/O 保持单个 UDP 数据报的边界。

UDP ``sendmsg()`` 可用 ``SOL_IP/IP_PKTINFO`` 的 ``ipi_ifindex`` 与 ``ipi_spec_dst`` 为单条消息选择接口和源地址，用 ``SOL_IP/IP_TTL`` 设置 1 至 255 的 TTL。IPv6 socket 还支持 ``IPV6_PKTINFO`` 与 hop-limit 辅助数据。发送前导入并校验控制信息，消息覆盖值不改变持久选项，接口和源地址仍受创建网络及 ``SO_BINDTODEVICE`` 约束。

UDP 扩展错误队列
--------------------

``IP_RECVERR`` 和 ``IPV6_RECVERR`` 默认关闭。启用后，经过校验的 IPv4 ICMP 或 ICMPv6 错误按 socket 创建网络、接口及原始 UDP 地址和端口关联到独立错误队列。记录保存 ``sock_extended_err`` 的 errno、origin、type、code 和 MTU，以及错误发送者、原始目的地址和被引用的 UDP 载荷。IPv4 映射 socket 返回原生 IPv6 地址布局。

``recvmsg(MSG_ERRQUEUE)`` 通过 ``msg_name`` 返回原始目的地址，通过 ``SOL_IP/IP_RECVERR`` 或 ``SOL_IPV6/IPV6_RECVERR`` 辅助消息返回扩展错误及其发送者，并设置输出 ``MSG_ERRQUEUE``。队列为空时立即返回 ``EAGAIN``，设置 ``MSG_PEEK`` 仍消费该条错误。载荷和控制区不足分别报告 ``MSG_TRUNC`` 和 ``MSG_CTRUNC``。用户输出内存准备失败保留记录，成功读取后按下一条错误更新待处理 errno。

错误记录与普通数据报分别持有存储，待处理 errno 或错误队列可触发 ``POLLERR``。查询 ``SO_ERROR`` 清除待处理 errno，已排队记录继续可读。关闭相应 RECVERR 选项会清空错误队列，保留普通数据和待处理 errno。分配失败或队列达到上限时保留已有记录并继续报告 socket 错误。最后关闭释放全部记录及创建网络引用。

packet socket 与链路接收
========================================

``AF_PACKET`` 的 ``SO_ATTACH_FILTER`` 与 ``SO_DETACH_FILTER`` 复用 classic BPF 校验和执行器。过滤结果为 0 时丢弃报文，正值限制保留长度。替换失败保留旧过滤器。``bind()`` 的零 ``sll_protocol`` 保留创建时选择的协议。

``SOL_PACKET`` 的 ``PACKET_ADD_MEMBERSHIP`` 与 ``PACKET_DROP_MEMBERSHIP`` 支持按创建网络、接口及六字节地址管理 ``PACKET_MR_MULTICAST``，重复加入按引用计数回收。最后关闭或设备移除释放订阅。额外链路组播按同网络、同接口的订阅执行软件接收筛选。当前其他成员类型返回 ``EINVAL``。

``PACKET_AUXDATA`` 在 ``recvmsg()`` 返回 ``tpacket_auxdata``，包括过滤前长度、保留长度及链路偏移。RAW 报文的网络偏移为 14，DGRAM 为 0。``SO_TIMESTAMP_OLD`` 与 ``SO_TIMESTAMP_NEW`` 提供 realtime 微秒时间戳，排队时采样，接收前才启用时延迟采样，重复 ``MSG_PEEK`` 保留同一样本。输出内存准备失败保留队列，控制缓冲区不足设置 ``MSG_CTRUNC``。

配置与观测
==========

``AF_NETLINK`` / ``NETLINK_ROUTE`` 按 socket 创建时的网络 scope 提供链路、IPv4/IPv6 地址和路由查询及修改，传递 FD 后继续使用该 scope。修改需要该网络 scope 的 user owner 的 ``CAP_NET_ADMIN``。``getifaddrs()`` 通过标准查询获取该空间的 IPv6 地址。IPv6 地址和路由 ioctl 使用对应网络的状态与 owner 权限，根据 socket family 选择参数布局。UDP、TCP、raw 和 AF_PACKET socket 的接口 ioctl，以及 IPv6 socket 的地址和路由 ioctl，均使用创建网络。

``RTM_GETNEIGH`` dump 从 socket 创建网络的 ARP 和 NDP 快照输出邻居，支持 ``AF_UNSPEC``、``AF_INET``、``AF_INET6`` 及接口索引筛选。IPv4 的 ``NDA_DST`` 转为网络字节序，缓存地址映射以 ``NUD_STALE`` 表示，IPv6 保留现有 NUD 状态。回复包含接口、目的地址及可用的链路层地址。``AF_BRIDGE`` 和 ``NTF_PROXY`` 查询返回空表及 ``NLMSG_DONE``，邻居新增、修改和删除请求返回 ``EOPNOTSUPP``。

``AF_BRIDGE`` 的 ``RTM_GETLINK`` dump 返回空表及 ``NLMSG_DONE``。

独立单路径 nexthop 按 socket 创建网络保存。``RTM_NEWNEXTHOP`` 和 ``RTM_DELNEXTHOP`` 按非零 ``NHA_ID`` 创建、替换或删除 IPv4/IPv6 对象，支持 ``NHA_OIF``、``NHA_GATEWAY`` 和 ``RTNH_F_ONLINK``。``RTM_GETNEXTHOP`` 支持按 ID 查询，以及按地址族、ID 和接口筛选的 dump，dump 以 ``NLMSG_DONE`` 结束。路由通过 ``RTA_NH_ID`` 引用同网络、同地址族的对象。替换对象同步更新依赖路由，删除对象或接口同时删除依赖路由，网络销毁释放全部对象。分配失败保留对象和路由状态。nexthop group、blackhole 和封装请求返回 ``EOPNOTSUPP``。

``NETLINK_GENERIC`` 提供标准控制族 ``nlctrl``，family ID 为 16，版本为 2。``CTRL_CMD_GETFAMILY`` 支持按 ``CTRL_ATTR_FAMILY_NAME`` 或 ``CTRL_ATTR_FAMILY_ID`` 查询，同时提供时优先名称。dump 返回已注册族及独立的 ``NLMSG_DONE``，回复公布查询操作和 ``notify`` 组 16。未知族通过 ``NLMSG_ERROR`` 返回 ``ENOENT``，未实现的控制命令返回 ``EOPNOTSUPP``。当前注册族仅有 ``nlctrl``，无线 ``nl80211`` 族尚未提供。socket 保留创建网络并复用端口、队列、ACK 和错误处理语义。

IPv4 地址查询和新增、删除通知携带 ``ifaddrmsg.ifa_flags``、32 位 ``IFA_FLAGS``、scope、``IFA_CACHEINFO`` 及可选的 ``IFA_RT_PRIORITY``。每个接口保存一个主 IPv4 地址，支持 ``IFA_F_PERMANENT``、``IFA_F_DEPRECATED`` 和 ``IFA_F_NOPREFIXROUTE``。有限有效期清除 PERMANENT，首选期到期设置 DEPRECATED，有效期到期删除地址。NOPREFIXROUTE 抑制自动前缀路由，IFA_RT_PRIORITY 设置其 metric。省略有效期时地址永久有效。

IPv6 地址使用相同的租期和前缀 metric 属性，支持 NODAD、PERMANENT、DEPRECATED、NOPREFIXROUTE 和 MANAGETEMPADDR。MANAGETEMPADDR 要求 /64 前缀并保存配置标志，临时隐私地址的自动生成仍待实现。自动前缀路由随地址、metric、标志和有效期维护，同时保留同前缀的其他有效地址及 RA 路由贡献。

IPv4/IPv6 的 ``RTM_NEWADDR`` 允许仅携带 ``NLM_F_REPLACE`` 创建地址。已有地址遇 ``NLM_F_EXCL`` 或缺少 REPLACE 时返回 ``EEXIST``，校验失败保留原配置。``RTM_NEWROUTE`` 接受 ``NLM_F_APPEND``，新增路由保留同优先级存活路由的插入顺序。修改请求的 ``NLM_F_ECHO`` 和其他修改消息上的 APPEND 返回 ``EOPNOTSUPP``。

IPv4/IPv6 路由支持 ``RTA_PREFSRC`` 及 ``RTNH_F_ONLINK``，首选源地址须已配置在同网络。IPv6 还支持 ``RTA_PREF`` 的低、中、高优先级与 ``RTA_EXPIRES`` 秒级有效期，到期发布删除通知。IPv6 路由身份包含目的前缀、接口、网关、nexthop ID 和 metric，同路径不同 metric 可共存。选路依次比较最长前缀、较低 metric 和较高 preference，完全相同时保留先插入路由。REPLACE 更新匹配条目，目标缺失且未携带 CREATE 时返回 ``ESRCH``。

IPv4 地址的 ``RTM_NEWADDR`` / ``RTM_DELADDR`` 通知投递到 ``RTNLGRP_IPV4_IFADDR``，IPv4 路由的 ``RTM_NEWROUTE`` / ``RTM_DELROUTE`` 通知投递到 ``RTNLGRP_IPV4_ROUTE``。订阅与通知均沿用 socket 创建网络。

路由多播发布链路、IPv4/IPv6 地址和路由的新增、变更与删除。IPv4 路由包含直连、默认及显式路由，metric 替换发布旧路由删除和新路由添加。接口删除时，地址通知保留原接口名称与地址。每个网络空间独立维护订阅快照，全部捕获成功后替换，最后一个订阅关闭或退订时释放。快照捕获失败保留旧基线并报告 overrun，后续变更重新捕获。变更通知和 overrun 按网络 scope 投递，接收队列溢出报告 ``ENOBUFS``，调用者应重新查询。

路由 socket 接受 Linux 6.12 的标准组编号 1 至 36，支持 networkd 和 resolved 的订阅组合。实际事件由对应子系统提供，具体请求仍按其实现能力校验。``sockaddr_nl.nl_groups`` 表示低 32 位，``NETLINK_ADD_MEMBERSHIP`` 和 ``NETLINK_DROP_MEMBERSHIP`` 按组编号操作。初始化后的 ``NETLINK_LIST_MEMBERSHIPS`` 返回 8 字节位图，短缓冲区复制可容纳的完整 32 位字并报告完整所需长度；uevent 位图长度为 4 字节。

``NETLINK_GENERIC`` 的 ``NETLINK_LIST_MEMBERSHIPS`` 返回 4 字节位图，控制族 ``notify`` 使用组 16。

netlink socket 的 ``SO_SNDBUF`` 和 ``SO_RCVBUF`` 默认有效大小均为 65536 字节。
设置值按无符号整数裁剪到 65536 后乘二，发送和接收的最小有效值分别为 4608
和 2304 字节，查询返回有效大小。发送数据报同时受 8192 字节硬上限及有效发送
缓冲区减 32 字节的限制，超过时返回 ``EMSGSIZE``。短设置值、错误用户指针和
负长度返回错误并保留原设置。

初始用户命名空间中拥有 ``CAP_NET_ADMIN`` 的调用者可通过
``SO_RCVBUFFORCE`` 请求更大的接收缓冲区。设置时无需预分配内存，仍通过
``SO_RCVBUF`` 查询有效大小。

``NETLINK_KOBJECT_UEVENT`` 按消息头和过滤后的实际数据长度计费。
路由和控制数据报各计 8192 字节，多部分查询预留数据和结束标记两个
位置。预留失败时返回 ``ENOBUFS``，请求尚未修改网络状态。缩小接收缓冲区保留
已排队消息，新消息等待预算恢复；读取释放预算，扩容更新可写状态。缓冲区设置
属于实际 socket，传递 FD 或切换网络后继续保留。

路由请求按顺序处理数据报中的有效消息前缀，忽略首个无效或不完整消息及后续
字节。末条完整消息可以省略对齐填充。发送成功返回整个数据报的字节数，包含
被忽略的尾部；全部消息无效时不生成回复。预扫描和实际处理使用同一前缀边界。

多部分查询的数据与 ``NLMSG_DONE`` 结束标记分开发送为数据报；结束标记保留
请求序号和接收端口 ID。即使查询没有数据，也会发送结束标记。接收方仍应遍历
每个数据报内的全部消息，直到收到对应序号的 ``NLMSG_DONE`` 或错误。

``/proc/net/if_inet6``、``ipv6_route``、``tcp6``、``udp6``、``raw6`` 使用 Linux 文本布局，其中地址 scope 的编码与 rtnetlink 的 scope 值不同。地址、路由、UDP、TCP 和 raw 表按调用者当前网络 scope 输出。快照复制出内部状态，跨等待仅保留副本。

raw IPv6 套接字独立保留创建网络，创建需要该网络 user owner 的 ``CAP_NET_RAW``。地址绑定、路由、收发、多播成员、ICMPv6 错误、ping ID 冲突和设备选项按创建网络隔离，传递 FD 后继续使用同一网络。最后关闭时在原网络退出多播并释放引用，物理设备移除只向初始网络的相关套接字报告错误。

每个网络空间独立持有接口、loopback、IPv4 路由，以及 IPv6 地址、路由、邻居、多播、待发包、分片重组、PMTU、分片编号和 ICMP 错误限速状态。新空间的 ``lo`` 默认 down 且无 IPv6 地址，首次 up 配置 ``::1/128`` 和 host route。各表及队列分别计量容量，空间销毁时释放协议资源。物理 NIC 注册和 ingress 仍归初始空间。用户态通过 ``clone()``、``clone3()`` 或 ``unshare()`` 的 ``CLONE_NEWNET`` 创建网络，通过 ``/proc/<pid>/ns/net`` 句柄和 ``setns()`` 切换网络。授权与失败语义见 :doc:`abi`，内部生命周期与 proc 范围见 :doc:`../core-api/mount-namespaces`。

网络 sysfs 与设备事件
============================

sysfs 挂载保留创建时捕获的网络空间，后续 lookup、readdir、read 和 write 均使用该视图。任务执行 ``setns()``、``unshare()`` 或传递挂载句柄后，已有挂载继续观察原网络。``fsopen("sysfs")`` 的网络与 owner 捕获及 CREATE 授权见 :doc:`abi`。

``/sys/class/net/<name>`` 是指向 canonical 设备节点的符号链接。loopback 位于 ``/sys/devices/virtual/net/lo``，物理接口位于对应 PCI function 下的 ``net/<name>``，``device`` 链接指向 PCI 父节点，``subsystem`` 链接指向 ``/sys/class/net``。属性包含 ``ifindex``、``iflink``、``address``、``broadcast``、``type``、``mtu``、``flags``、``operstate``、``carrier`` 和 ``uevent``。物理接口仅在初始网络中可见。接口移除后，持有的旧 inode 在重新打开、读取或写入时返回 ``ENOENT``。

``RTM_SETLINK`` 与 ``RTM_NEWLINK`` 在提供正接口索引和 ``IFLA_IFNAME`` 时执行重命名，索引为 0 时按名称选择已有接口。``SIOCSIFNAME`` 使用相同的创建网络与 ``CAP_NET_ADMIN`` 授权。重命名保留接口索引和 UP 状态，更新 ioctl、socket 设备绑定查询及 sysfs 名称，并发布同网络的 ``RTM_NEWLINK`` 与携带 ``DEVPATH_OLD`` 的 ``move`` 事件。名称最长 15 字节，空白、斜线、冒号、``.`` 和 ``..`` 返回 ``EINVAL``，同网络名称冲突返回 ``EEXIST``。单个 ``%d`` 模板选择 0 至 32767 内首个空闲编号，同名请求不发布事件。``name_assign_type`` 对枚举物理名称报告 1，重命名后报告 4。

网络 ``uevent`` 文件由 root 所有，模式为 0644，写入遵循常规 DAC 与挂载只读策略。只读挂载也阻止 root 写入。读取提供 ``INTERFACE`` 和 ``IFINDEX``。写入接受 ``add``、``remove``、``change``、``move``、``online``、``offline``、``bind`` 或 ``unbind``，可在一个空格后附加 36 字符的十六进制 UUID，连字符位于标准位置，末尾可带一个换行。无 UUID 时事件使用 ``SYNTH_UUID=0``，提供 UUID 时按输入传递。无效 action、UUID 或 embedded NUL 返回 ``EINVAL``，并保持事件队列不变。

``NETLINK_KOBJECT_UEVENT`` 的网络设备事件按订阅 socket 的创建网络筛选。物理接口注册和移除分别发布 ``add`` 和 ``remove``，移除事件保留注册时的设备身份。sysfs 合成事件使用挂载捕获的网络，事件携带 action、设备路径、``SUBSYSTEM=net``、``INTERFACE`` 和 ``IFINDEX``，合成事件还携带 ``SYNTH_UUID``。其他网络的订阅者不会收到该网络事件，任务随后切换网络也保留已有 socket 的订阅范围。

block、PCI 和 DRM 已公开的设备 ``uevent`` 控制同样接受上述 action 与可选 UUID，权限和即时写入语义见 :doc:`abi`。事件属性取自同一设备的当前真实 inventory，``SUBSYSTEM`` 取自该设备的 ``subsystem`` 链接，并附带 ``SYNTH_UUID``。这些 global 设备事件仅投递给初始 user namespace 所拥有的网络空间中的订阅者，包含永久初始网络。网络设备事件继续严格按 socket 创建网络与挂载捕获网络隔离。

范围与标准
==========

这是 IPv6 主机实现，不提供 IPv6 路由转发、IPsec、MLDv2 源特定组播过滤或
Redirect 路由更新。DNS 策略、RDNSS 和 DHCPv6 客户端属于用户态。接收和发送
缓存有资源上限，资源不足返回错误；并不宣称覆盖 Linux 的全部网络功能或全部
IPv6 扩展。

依据 RFC 8200、4291、4443、4861、4862、8201、3493、3542 以及 Linux
``ipv6(7)``、``rtnetlink(7)``。POSIX 规定应用接口，线上 IPv6 协议细节由
相应 IETF 标准规定。宿主定向测试与完整系统 VM 测试是不同证据；VMware 和
真实硬件结果不能由 QEMU 结果替代。

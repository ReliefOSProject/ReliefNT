==========
IPv6 双栈
==========

接口与报文
==========

IPv6 与 IPv4 共用描述符、等待队列、权限和网络执行上下文。应用使用 Linux
x86-64 socket ABI 和 POSIX socket 调用，不需要 ReliefNT 私有 IPv6 调用。
``AF_INET6`` 为 10，``sockaddr_in6`` 大小为 28 字节；地址和端口为网络字节序，
``sin6_scope_id`` 是接口索引。当前 ``lo`` 为 1，``eth0`` 为 2。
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
目标地址和 hop limit，便于实现标准协议客户端。保留 BusyBox 使用的旧版
hop-limit 辅助数据及 raw ICMPv6 checksum/filter 选项。未知选项返回错误，
不能将未实现功能报告为设置成功。

配置与观测
==========

``AF_NETLINK`` / ``NETLINK_ROUTE`` 按 socket 创建时的网络 scope 提供链路、IPv4/IPv6 地址和路由查询及修改，传递 FD 后继续使用该 scope。修改需要该网络 scope 的 user owner 的 ``CAP_NET_ADMIN``。``getifaddrs()`` 通过标准查询获取该空间的 IPv6 地址。IPv6 地址和路由 ioctl 使用对应网络的状态与 owner 权限，根据 socket family 选择参数布局。UDP、TCP、raw 和 AF_PACKET socket 的接口 ioctl，以及 IPv6 socket 的地址和路由 ioctl，均使用创建网络。

路由多播支持链路、IPv6 地址和 IPv6 路由组，IPv4 地址及路由多播尚未实现，相应订阅返回 ``EOPNOTSUPP``。每个网络空间独立维护订阅快照，全部捕获成功后发布，最后一个订阅关闭或退订时释放。变更通知和 overrun 按网络 scope 投递，接收队列溢出报告 ``ENOBUFS``，调用者应重新查询。

netlink socket 的 ``SO_SNDBUF`` 和 ``SO_RCVBUF`` 默认有效大小均为 65536 字节。
设置值按无符号整数裁剪到 65536 后乘二，发送和接收的最小有效值分别为 4608
和 2304 字节，查询返回有效大小。发送数据报同时受 8192 字节硬上限及有效发送
缓冲区减 32 字节的限制，超过时返回 ``EMSGSIZE``。短设置值、错误用户指针和
负长度返回错误并保留原设置。

接收队列按每个数据报 8192 字节保守计费，多部分查询预留数据和结束标记两个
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

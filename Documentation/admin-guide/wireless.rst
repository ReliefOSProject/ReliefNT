================
无线 station
================

启用 ``CONFIG_WLAN`` 后，内核为注册的 FullMAC provider 提供 station
生命周期、扫描缓存、异步关联和标准 Linux nl80211 控制接口。
``CONFIG_QEMU_WLAN`` 选择 WLAN，并注册用于系统验证的 PCI 传输驱动。
发行版默认配置内置所有当前实体网卡驱动，包括有线驱动和 Intel AC 9462，
不包含 QEMU 虚拟 Wi-Fi 测试驱动。显式启用 QEMU provider 时，探测过程
会同时核对 ivshmem PCI 身份、共享区签名与版本。

管理员操作
==========

接口注册为 ``wlanN``，初始处于 administrative down，关联成功后才提供 carrier。
使用 ``CAP_NET_ADMIN`` 执行扫描、关联及断开，状态查询按当前网络命名空间工作::

    ip link set wlan0 up
    iw list
    iw dev wlan0 scan
    iw dev wlan0 connect ReliefQA
    iw dev wlan0 link
    iw dev wlan0 disconnect

成功关联后，由用户态网络管理服务获取 IP 配置。
``/sys/class/net/wlanN/uevent`` 和对应 uevent 包含 ``DEVTYPE=wlan``，
供 systemd-networkd 的 ``Type=wlan`` 匹配使用。

nl80211 范围
============

generic-netlink 动态发现 family 与 ``scan``、``mlme``、``config`` multicast groups。
实现 GET_WIPHY、GET_INTERFACE、SET_INTERFACE、GET_STATION、SET_STATION、
GET_SCAN、TRIGGER_SCAN、CONNECT、DISCONNECT 与 GET_PROTOCOL_FEATURES。
NEW_KEY、DEL_KEY、SET_KEY 使用异步 provider 回调，实际操作完成后才返回 ACK。
REGISTER_FRAME、FRAME 和 EXTERNAL_AUTH 为支持 SAE 的 provider 提供外部认证接口。
认证帧按 socket 注册的帧类型与 body prefix 单播，认证启动事件发送给 CONNECT owner。
FRAME 接受带 DONT_WAIT_FOR_ACK 的 SAE 认证帧，返回零 cookie。
Wiphy 频率、逐频段速率和安全能力来自 provider。
GET_WIPHY 和 dump 都在 ``NL80211_BAND_ATTR_RATES`` 下使用不带 nested flag
的连续编号条目，每个条目通过 U32 ``NL80211_BITRATE_ATTR_RATE`` 报告
100 kbit/s 单位的速率，与 Linux cfg80211 一致。provider 可提供自身支持的
速率子集，未公布频道的频段不会出现在回复中。登记时拒绝频道所属频段的空速率表。
AC 9462 的 2.4 GHz 频段公布 12 个 legacy CCK/OFDM 速率，5 GHz 公布 8 个
OFDM 速率。wpa_supplicant 据此核对 AP 要求的基本速率，再发起 CONNECT。
扫描保留二进制 SSID、BSSID、频率、mBm 信号、capability 与关联状态。
接口只暴露已实现的 managed station 类型和命令。
关联超时事件携带 ``NL80211_ATTR_TIMED_OUT`` 与 ``NL80211_ATTR_TIMEOUT_REASON``，
并保留请求的 BSSID，用户态可据此显示连接超时。

CONNECT 接受有界的关联 IE、WPA 版本、认证类型、pairwise/group cipher、
AKM 和 MFP 策略。关联完成事件提供原始请求及响应 IE，内部发现的 AP 信息可
原子更新扫描缓存。provider 应在发出认证帧前拒绝自身未实现的安全策略。

使用 CONTROL_PORT 或 WPA 安全策略的关联，在用户态完成认证并通过
SET_STATION 设置 AUTHORIZED 前，仅准许 EAPOL 数据。链路关联、受控端口、
IFF_RUNNING、IFF_DORMANT、carrier 与 operstate 分别按其实际状态更新。
SOCKET_OWNER 将关联归属于发起 socket，最终关闭时取消连接并回收待完成的密钥操作。

Intel AC 9462
=============

``CONFIG_IWL9000`` 提供开发中的 CNVi 驱动。发行版默认将其内置于内核。
当前匹配 PCI ``8086:a370``、子系统 ``8086:42a4``、revision ``0x10``。
使用 ReliefNT 的独立构建入口，默认配置启用并内置该驱动。

驱动从系统挂载命名空间的 ``/lib/firmware`` 读取
``iwlwifi-9000-pu-b0-jf-b0-46.ucode``，同时支持对应的 ``.zst`` 文件。
固件及解压后映像受 4 MiB 上限约束。映像由发行版的
``linux-firmware-intel`` 软件包提供，并使用其固件许可证。
内核校验 API 版本、长度、TLV 和 section 布局。

NVM 读取先校验响应身份和固件状态，再解释成功响应的数据长度。
固件拒绝某个节时，可仅返回错误头并保留请求长度。缺失的可选节保留为空，
SW、PHY_SKU、监管信息及 HW/MAC override 身份节仍须通过完整性检查。
Intel 9000 的硬件 MAC 优先读取 STRAP CSR，地址无效时读取 OTP CSR，
两个来源均无效时返回 ``EADDRNOTAVAIL``。

源码实现包含 PCI 电源与 MMIO/MSI/DMA 生命周期、INIT/runtime 固件启动、
校准和 NVM、监管频道、扫描、开放网络、WPA2-PSK/CCMP 与 WPA3-SAE 关联、Ethernet TX/RX。
安全关联核对 CONNECT suites、请求 RSN IE 和 AP RSN 广告。
四次握手及 PSK 管理由用户态 wpa_supplicant 负责，内核提供异步密钥安装与
受控端口。系统通过已有 ``Type=wlan`` 的 systemd-networkd 配置获取 IP。

SAE 通过 CONNECT 的 EXTERNAL_AUTH_SUPPORT 与标准外部认证事件接入
wpa_supplicant。驱动复制发送帧，核对接收帧的身份、频道和关联代次，并在外部
认证成功后进入关联阶段。SAE 运算和密码管理由 wpa_supplicant 执行，返回的
可选 PMKID 写入关联 RSN IE。取消、超时和 socket 释放会撤销待完成认证。

CCMP 使用独立 PTK 和四个 GTK 槽。固件负责 CCM 加解密及 MIC，主机检查
固件完成状态、密钥身份、ExtIV 和每个 QoS TID/非 QoS 队列的递增 PN。
相同密钥重装和删除后重装保留计数器，关联资源排空后擦除密钥。
安全关联中的普通 TX 在 PTK 安装后使用 CCMP，未安装 PTK 时仅允许面向
认证者的 EAPOL。RX 拒绝明文普通数据，CONTROL_PORT_NO_ENCRYPT 控制 EAPOL TX。

PMF 支持 optional/required 策略、独立 IGTK 4/5、BIP-CMAC-128、IPN 检查、
单播管理帧 CCMP、受保护主动断开与 SA Query。相同 IGTK 重装保留 IPN。
SA Query 使用已完成可信播种的内核随机源和有界重试，队列满及离开服务频道
均受原始截止时间约束。仅在固件提供密钥 ABI 和 MFP 能力时公布 PMF 与 SAE。

固件错误撤销链路并触发有界重启。失败 STOP 保留 DMA 所有权供重试，自动
恢复最多尝试三次，间隔一秒，管理员 down/up 可重新启动恢复预算。
重启建立新的关联，旧密钥及旧 association 数据在生命周期边界回收。

接收路径在修改重放计数器前核对当前关联的频道。单播数据按每个 QoS TID 和
非 QoS 队列保留最后一个 sequence control，丢弃具有相同编号的 Retry 重传。
组播数据保留交付，关联代次切换时清空去重状态。

PHY 使用 legacy 20 MHz。关联完成后按最终协商的速率建立递减重试表，
按照实际 Mbps 排序 CCK/OFDM，并在后续重试中保留最低支持速率。
管理帧与组播使用最低基本速率。QoS TX、聚合和基于链路反馈的速率自适应仍待实现。

非聚合发送完成遵循 Linux ``iwl_mvm_rx_tx_cmd_single()``，从 RX 包头取得
发送队列及描述符编号，按响应末尾的 SCD SSN 回收连续已完成槽位。
逐帧聚合状态中的 sequence 字段不要求回显非聚合包的队列及编号。
回收前检查响应长度、单帧计数、槽位所有权和 SSN 的有效前进范围，覆盖队列
回绕、重复通知与批量回收。宿主夹具包含 DQA 管理队列 5 的零聚合 sequence
完成通知，以及超过两轮队列回绕的连续发送。

关联前的信道保护使用 Intel ``TIME_EVENT_CMD``，遵循 Linux iwlwifi 的
``iwl_mvm_time_event_response()``。命令响应通过长度、类型和 MAC 代次校验后
提供事件 UID。固件的响应状态原样保留在诊断中。只有当前 UID 的成功开始通知
允许发送认证帧，开始通知允许先于命令响应到达。调度失败或等待超时会回收本次
关联资源并报告连接失败，网卡保持可用以便重试。截断、身份不符或传输错误进入
STOP 回收路径。``time-event-response`` 和 ``time-event-notification`` 日志
记录原始状态、动作、UID 与实际的信道保护状态。

PHY 命令版本与信道字段格式分别协商，遵循 Linux iwlwifi 的
``iwl_mvm_phy_ctxt_apply()`` 和 ``iwl_mvm_set_chan_info()``。
固件设置 ``ULTRA_HB_CHANNELS`` 时使用 40 字节 PHY 命令和 32 位信道字段，
其余固件使用 36 字节命令。此能力标记同样适用于 AC 9462 的 2.4/5 GHz
固件。初始化诊断记录协商版本和信道格式，便于定位固件 ABI 错误。

扫描命令使用 UMAC group 1，完成通知使用 legacy group 0 的
``SCAN_COMPLETE_UMAC``，与 Linux iwlwifi 的通知分发表一致。
``SCAN_EXT_CHAN_VER`` 同时选择扩展信道条目和 probe tail。扩展信道条目
包含独立的频段、迭代次数和间隔，2.4 GHz 的频段值为 1，5 GHz 为 0。
旧格式保留原有迭代字段。完成通知可以先于命令 ACK 到达。
``scan-start``、``scan-complete`` 和 ``scan-timeout`` 日志保留请求版本、
信道格式、状态和结果数量，可用于排查扫描超时与自动重置。

系统挂起恢复依赖尚待实现的平台睡眠/唤醒调用链和通用设备电源生命周期。
当前系统电源入口覆盖关机和重启，系统挂起恢复仍待实现与验收。
协议夹具覆盖 WPA2、SAE、PMF、命令与数据封装。真实固件的射频加密互通、
Dell 实机扫描、连接、DHCP、长流量、重启及电源恢复均待硬件验收。
VMware 场景尚待验收。

初始化诊断
----------

生产构建默认将 ``[iwl9000]`` 阶段日志写入内核日志。日志记录 PCI 身份、
固件名称与版本、PCI 电源、DMA/MSI、INIT/runtime 启动、NVM 分段请求、
校准、监管频道与扫描配置。``result=-115`` 表示进入阶段，``result=0``
表示该步骤完成，其他负值为 errno。初始化和自动重置失败时，驱动在回收前记录
transport、命令几何、NVM 字段和最后一次 RX 头部。可直接收集实机输出::

    modprobe iwl9000
    dmesg | grep '\[iwl9000\]'

``diagnostics=3`` 标识此日志格式。INIT 和 runtime 固件上传与 ALIVE 等待分别
报告阶段结果。失败快照附带最后一个 CPU、节、字节范围、已完成块数及仍可安全读取的
CSR/FH 状态，用于区分 DMA 块完成超时和固件 ALIVE 超时。完成信号中断确认只清除
由已采样主中断原因指示的 FH 通道，避免清除同时到达的其他通道原因。重试前还会重置
状态并恢复扩展地址窗口。诊断保留有界元数据，直接从保留的内存状态生成。

异步与生命周期
==============

provider 通过 ``reliefnt_wlan_ops`` 提交命令、读取完成事件并提供不可变无线能力。
``net_wlan_capabilities.bitrates`` 按 Linux 频段编号索引，元素单位为 100 kbit/s，
零元素在输出时跳过。每个已公布频道的频段至少提供一个速率。
调用在网络所有权保护的任务上下文执行，回调应复制输入并及时返回。
provider owner 引用覆盖活动接口，注销前排空其资源和回调。

每个命令携带单调 token，数据与链路事件使用对应 association token。
过期完成事件和旧会话数据会被过滤。扫描缓存仅在完整成功时替换。
管理关闭、关联超时及 provider 故障会撤销 carrier 并发送真实断开通知。
停止请求的准入失败与确认丢失进行有界间隔重试，收到匹配的停止确认后才接受
新命令，期间返回 EBUSY。扫描超时为二十秒，普通控制操作超时为五秒。
provider 可将包含发现扫描的 CONNECT 超时设为五至三十秒。

密钥请求绑定当前 association token，预留 netlink ACK 容量后才交给 provider。
固件操作完成、超时、设备移除或 socket 关闭都会回收预留容量。
临时命令、mailbox 和已完成的 TX DMA 槽及时擦除密钥材料。

外部认证请求绑定待完成 CONNECT 的 token。认证帧使用有界复制队列，成功
状态在已排队的 confirm 发送后进入关联。CONNECT owner、管理帧注册 socket
及命令 socket 可独立存在，操作同时受网络命名空间与 CAP_NET_ADMIN 检查。

QEMU 传输与回归
===============

项目 AP 夹具通过 QEMU ``ivshmem-plain`` 的 64 KiB BAR2 共享区与来宾通信。
commands、events、TX、RX 使用各自的 16 槽 SPSC ring，按 acquire/release
规则转移槽位所有权。每个来宾启动使用新的共享区和独立 AP 进程。
该夹具提供成功、拒绝与无响应热点，并可控制成功热点的消失和恢复。

宿主状态机回归独立编译实际实现，可通过 ``make test-host`` 运行，或指定
独立输出目录执行::

    python3 tools/test_wlan_station.py

回归覆盖扫描、拒绝、超时、队列满、取消重试、确认丢失、过期事件、管理关闭、
provider 失败与双 station 隔离。``tools/tests/wlan_guest.c`` 供完整 OS 编排
使用，测试真实 iw、权限、DHCP、绑定接口的 TCP 回显、AP 消失及重连。
``wlan-probe wlan0 --tcp-only`` 可检查由外部网络管理器配置的关联数据路径。
完整桌面、镜像和 QEMU 编排由 ReliefOS 父仓持有。

AC 9462 的独立宿主夹具使用实际驱动实现并启用 ASan/UBSan。
``tools/test_iwl9000_firmware.py`` 校验固件 TLV，
``tools/test_iwl9000_transport.py`` 覆盖命令、关联、CCMP、重放计数器、
PMF/SA Query、SAE 外部认证与 STOP，
``tools/test_iwl9000_platform.py`` 覆盖资源获取失败、回收、能力门控及
debug/release 优化等级下的驱动栈帧编译检查。
``tools/test_nl80211_control.py`` 覆盖 GET_WIPHY 与 dump 的逐频段速率、
U32 编码和单位、provider 速率子集、真实 netlink 编解码、异步密钥 ACK、
关联 IE、受控端口、外部认证、管理帧注册与单播及 socket 释放。
QEMU ivshmem provider 使用固定的 version-two wire 布局，并提供开放网络回归。
虚拟 FullMAC 接受 wpa_supplicant 在开放网络 CONNECT 中附带的单个完整
Supported Operating Classes IE，仍拒绝安全策略与其他未实现的关联 IE。

``tools/tests/iwl9000_module_probe.c`` 供完整 OS 编排在无匹配 PCI 设备的
QEMU 中加载实际 ``iwl9000.ko``，执行八轮加载、重复加载错误、卸载及
卸载后状态检查，覆盖模块符号解析与驱动注册资源回收。

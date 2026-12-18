================
无线 station
================

启用 ``CONFIG_WLAN`` 后，内核为注册的 FullMAC provider 提供 station
生命周期、扫描缓存、异步关联和标准 Linux nl80211 控制接口。
``CONFIG_QEMU_WLAN`` 选择 WLAN，并注册用于系统验证的可选 PCI 传输驱动。
该测试驱动默认关闭，探测时同时核对 ivshmem PCI 身份、共享区签名与版本。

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
实现 GET_WIPHY、GET_INTERFACE、GET_STATION、GET_SCAN、TRIGGER_SCAN、
CONNECT、DISCONNECT 与 GET_PROTOCOL_FEATURES。Wiphy 频率能力来自 provider。
扫描保留二进制 SSID、BSSID、频率、mBm 信号、capability 与关联状态。
接口只暴露已实现的 managed station 类型和命令。
关联超时事件携带 ``NL80211_ATTR_TIMED_OUT`` 与 ``NL80211_ATTR_TIMEOUT_REASON``，
并保留请求的 BSSID，用户态可据此显示连接超时。

当前支持开放网络的 FullMAC 关联。WPA2/WPA3、SoftMAC、真实射频和固件接口
尚待实现，真实无线网卡驱动与 VMware 无线场景尚待验收。

异步与生命周期
==============

provider 通过 ``reliefnt_wlan_ops`` 提交命令、读取完成事件并提供不可变频道能力。
调用在网络所有权保护的任务上下文执行，回调应复制输入并及时返回。
provider owner 引用覆盖活动接口，注销前排空其资源和回调。

每个命令携带单调 token，数据与链路事件使用对应 association token。
过期完成事件和旧会话数据会被过滤。扫描缓存仅在完整成功时替换。
管理关闭、关联超时及 provider 故障会撤销 carrier 并发送真实断开通知。
停止请求的准入失败与确认丢失进行有界间隔重试，收到匹配的停止确认后才接受
新命令，期间返回 EBUSY。控制操作超时为五秒。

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

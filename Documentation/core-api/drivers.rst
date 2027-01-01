==============
驱动与存储部件
==============

职责
====

drivers/ 按 console、tty、video、storage、net、input、usb、sound 等设备族
组织；sound/core 实现 PCM、mixer 及 ALSA/OSS 路线。block/ 负责块 I/O、GPT/MBR 与
设备身份，fs/ 各文件系统负责自己的元数据、缓存和同步。
默认生产配置全部内置；下表中的部件可选择 ``m``，使用相同的原生注册、
探测和撤销入口。模块针对匹配的 ReliefNT 构建，不兼容 Linux 原版二进制
模块。构建、安装和树外模块 SDK 见 :doc:`../kbuild/modules`。

模块边界
========

.. list-table:: 可模块化生产部件
   :header-rows: 1
   :widths: 28 24 48

   * - Kconfig
     - 模块
     - 归属与约束
   * - ``SATA_AHCI`` / ``PATA_IDE`` / ``BLK_DEV_NVME``
     - ``ahci`` / ``ide`` / ``nvme``
     - 原生控制器、IRQ 和 DMA；根设备引用阻止卸载。
       NVMe/AHCI 的中断、读取接续及验证边界见 :doc:`storage-completion`。
   * - ``VIRTIO_BLK``
     - ``virtio_blk``
     - 现代 VirtIO PCI 块设备，提供 ``/dev/vd*``。传输、4Kn 与根设备支持范围见
       :doc:`virtio-blk`。
   * - ``E1000``
     - ``e1000``
     - PRO/1000 设备；网络协议栈和回调入口保留内置。
   * - ``E1000E``
     - ``e1000e``
     - Intel 82574L/82574IT、82583V PCIe 千兆网卡；每个 PCI 功能独立注册
       网络接口。设备范围和验证边界见 :doc:`e1000e`。
   * - ``I225_V``
     - ``i225``
     - Intel I225-V（8086:15f3）和 I226-V（8086:125c）PCIe 2.5GbE 网卡。
       单队列收发，优先 MSI 通知，无 MSI 时退回轮询。验证范围见 :doc:`i225`。
   * - ``R8169``
     - ``r8169``
     - Realtek RTL8111/8168 千兆与 RTL8125 2.5GbE PCIe 网卡；每个 PCI 功能
       独立注册网络接口。芯片版本、固件来源和验证范围见 :doc:`realtek`。
   * - ``VMXNET3``
     - ``vmxnet3``
     - VMware 半虚拟化 Ethernet 网卡；每个 PCI 功能独立注册网络接口。
       描述符、协商能力、DMA 生命周期和验证范围见 :doc:`vmxnet3`。
   * - ``RTL8139``
     - ``rtl8139``
     - Realtek RTL8139 10/100 PCI 网卡，使用经典模式、DMA32 和任务轮询；
       每个 PCI 功能独立注册接口。范围与恢复语义见 :doc:`rtl8139`。
   * - ``MOUSE_PS2`` / ``USB_UHCI_HCD``
     - ``mouse`` / ``uhci``
     - PS/2、VMware 鼠标与 UHCI HID；键盘基础输入和分发入口内置。
   * - ``USB_EHCI_HCD``
     - ``ehci``
     - USB 2.0 高速主机、BOT/SCSI 存储与 boot HID；挂载或打开的块设备固定模块。
       低速/全速根端口设备使用 UHCI companion，详见 :doc:`usb`。
   * - ``SERIAL_8250``
     - ``serial``
     - COM1 终端提供者；早期诊断与 panic 输出不依赖模块。
   * - ``SND``
     - ``snd``
     - ALSA/OSS、PCM 与 mixer；通用字符设备入口内置。
   * - ``SND_HDA_INTEL`` / ``SND_INTEL8X0`` / ``SND_ENS1371``
     - ``hda`` / ``ac97`` / ``es1371``
     - 依赖 sound core，Kconfig 限制驱动的链接等级不高于 core。
   * - ``DRM``
     - ``drm``
     - DRM/KMS 与可选 VirtIO-GPU 服务、资源与映射；启动 framebuffer
       和文本控制台内置。VirtIO 的能力与生命周期见 :doc:`virtio-gpu`。
   * - ``FAT_FS`` / ``EXFAT_FS`` / ``ISO9660_FS``
     - ``vfat`` / ``exfat`` / ``isofs``
     - 对应文件系统；ISO9660 只读，格式化仅在对应实现支持时提供。
   * - ``EXT2_FS`` / ``EXT3_FS`` / ``EXT4_FS``
     - ``ext2`` / ``ext3`` / ``ext4``，共同依赖 ``ext_common``
     - 各自注册文件系统类型，共用实际 ext 引擎。隐藏公共选项取所需最高链接等级。

所有表中生产选项在 defconfig 中为 ``y``。``MODULE_TESTS`` 的 provider、
consumer、参数和故障模块只供显式测试，不作为生产设备或默认加载策略。
``allmodconfig`` 会同时打开测试选项；生成了测试模块不表示它们应自动加载。

调度、物理内存、页表、模块加载器、VFS/挂载树、通用设备注册与设备映射、
IRQ、DMA 分配及网络协议栈保持内置。初始 newc 根、内存块设备、tmpfs、proc、
sysfs 和 devfs 为启动与模块管理提供基础，也保持内置。这些核心没有独立的
可卸载生命周期，不提供无法安全使用的 ``m`` 选项。

``net/services/`` 的 DHCP、DNS、NTP 和旧同步 HTTP 客户端辅助代码仍属于
内置网络栈。这里没有独立的 HTTP 服务注册入口；HTTP 文件还提供普通 TCP
连接使用的地址解析帮助函数，不能把整个文件改成 ``m`` 后留下内置调用者。
因此它不属于上述生产模块集合，也不显示尚不能安全装卸的配置选项。

生命周期与引用
==============

设备注册记录包含实现 owner，外部引用与正在执行的回调分别固定原始模块。
注册动作本身不建立永久自引用，未发现硬件时允许模块注册成功但不绑定设备。
是否激活硬件应查看驱动和设备状态，不能只看 ``/proc/modules`` 的 LIVE。

卸载先拒绝新的使用者，再停止 IRQ/DMA、排空回调并释放资源，最后释放代码。
硬件未确认停止时保留代码和 backing，报告失败并允许诊断或重试。打开文件、
挂载、用户映射、fork 后的映射、异步音频工作与 GPU fence 都必须保留对应
实现；不通过强制卸载绕过这些引用，也不将模块静态区直接当作连续 DMA 内存。

I²C 触摸板
==========

HID over I²C 设备意外重置或输入传输失败时，驱动清除旧触点与按键，重新设置
多点触控模式。恢复期间暂停派发触点，配置失败时最多尝试五次，两次尝试之间
的等待从 100 毫秒逐步增加至 800 毫秒。

初始化失败会记录读取描述符、发送重置命令、等待中断或设置输入模式的阶段。
DesignWare 控制器的传输故障日志记录耗时、FIFO、原始中断和硬件中止状态。

磁盘与显示
==========

原始块写入遵守打开时 DAC、描述符模式与权限；重读分区表要求 CAP_SYS_ADMIN。
FAT 目录按需有界分配，长文件名按 UTF-16 wire 数据处理，不能使用未对齐主机读取。
默认 root 的 PARTUUID 选择与磁盘编号分开。

framebuffer 提供基本显示。DRM 的 VirtIO-GPU 后端使用现代 VirtIO PCI、
2D/VirGL 协议及 Linux VirtGPU UAPI。
未得到设备能力时不能伪造 render 节点或成功状态。

Bochs VBE 后端在启动初始化时将可编程的 24 位表面切换为原尺寸的 XRGB8888，
使 fbdev 首次公布的像素布局与后续模式设置保持一致。固定固件表面保留原生
24 位布局。原启动表面与 VBE 显存的物理预留范围均保留到稀疏映射完成。

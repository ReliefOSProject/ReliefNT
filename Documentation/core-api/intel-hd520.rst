=====================
Intel HD Graphics 520
=====================

启用与探测
==========

实验性驱动仅匹配 Skylake Intel HD Graphics 520（PCI ``8086:1916``）。
在内核配置中打开 ``CONFIG_DRM_INTEL_HD520``，该选项默认关闭。
ReliefOS 源码树可使用 ``make kernel-menuconfig`` 编辑对应输出目录的内核配置。
驱动随 ``CONFIG_DRM=y`` 内置，随 ``CONFIG_DRM=m`` 打包到 ``drm.ko``。
VirtIO-GPU 和 VMware SVGA II 在同一 DRM 提供者中优先探测。

使用由 UEFI 初始化的 eDP 内屏。驱动接管固件在 Pipe A 上留下的线性
XRGB8888 模式，并用 ACPI PM 计数器测量帧周期。固件模式必须匹配启动
framebuffer。探测还检查显示电源、GGTT 映射和 BCS 命令环所有权，
并在私有缓冲区中通过硬件复制和像素回读自检。
设备通过探测后，内核日志出现 ``[intel-hd520]`` 和
``BCS self-test passed``，DRM 暴露 ``/dev/dri/card0`` 和
``/sys/class/drm/card0-eDP-1``。探测未通过且硬件能安全停止时保留固件
framebuffer，日志记录拒绝接管的阶段。

桌面与显示范围
==============

DRM/KMS 提供一个固件模式、32 bpp dumb buffer、``DIRTYFB`` 更新和
legacy page-flip 完成事件。更新合并后由 BCS 复制到私有的双缓冲区，
显示控制器锁存地址后才完成翻页。ReliefOS 的 Xorg 启动脚本选择
``modesetting`` 和软件渲染，经 ``DIRTYFB`` 使用硬件复制。
这一版本仅加速向内屏提交画面的复制。OpenGL、Vulkan 和 Minecraft
的 GPU 渲染需要额外的渲染驱动及用户态支持。

关闭 DRM 会话或切回文本 VT 时恢复固件画面。拷贝引擎或显示控制器仍可能
访问的页会继续保留，直到分别确认 fence 完成和固件扫描地址恢复。
固件模式决定分辨率和刷新率。本驱动的显示范围为单个 eDP 内屏，
外接输出、热插拔、动态模式切换和待机恢复尚待实现。

源码来源为 XJ380m-gpu 的 Skylake 后端，固定于提交
``339e78b55823877ccdb09ba9485a512e64ab715c``。许可证与归属见仓库根目录的
``NOTICE``。宿主 DRM 测试验证固件帧时序、损伤更新、翻页事件和超时后的
映射保留，实际输出和 VT 切换由 HD 520 实机验证。

=================
进程跟踪与 ptrace
=================

``ptrace(2)`` 是 Linux 扩展，不属于 POSIX。内核实现 x86-64 Linux ptrace syscall
入口，调试器应使用 libc 提供的 ``ptrace()`` 包装，使 PEEK 请求的返回值和 errno
按 libc 约定处理。

跟踪关系与停止
==============

支持 ``PTRACE_TRACEME``、``PTRACE_ATTACH``、``PTRACE_SEIZE``、
``PTRACE_INTERRUPT`` 和 ``PTRACE_DETACH``。访问权限按目标的 dumpable 状态、UID/GID
匹配和目标 user namespace 中的 ``CAP_SYS_PTRACE`` 检查。attach 目标进入
``SIGSTOP`` 停止；seize 不立即停止目标，interrupt 产生 ``PTRACE_EVENT_STOP``。
跟踪者通过 ``waitpid()`` 或 ``waitid()`` 观察停止状态。

``PTRACE_CONT``、``PTRACE_SYSCALL`` 和 ``PTRACE_SINGLESTEP`` 可恢复停止的目标，
信号递送停止允许抑制、保留或替换信号，``PTRACE_DETACH`` 也遵循这一规则。
``PTRACE_GETSIGINFO`` 保留原始信号的发送者、来源和附带数据。
事件停止和 syscall 停止忽略恢复请求中的信号参数。``SIGKILL`` 直接终止目标。
单步陷阱和 syscall 进入/退出停止通过 wait 状态报告。
``PTRACE_O_TRACESYSGOOD`` 将 syscall 停止信号标记为 ``SIGTRAP | 0x80``。
exec 产生 ``SIGTRAP``；设置 ``PTRACE_O_TRACEEXEC`` 时报告
``PTRACE_EVENT_EXEC``，事件消息返回跟踪者 PID 命名空间中的 exec 前线程 ID。

``PTRACE_O_TRACEFORK``、``PTRACE_O_TRACEVFORK`` 和 ``PTRACE_O_TRACECLONE``
按 clone 标志和退出信号报告创建事件，并自动跟踪新建的进程或线程。
``PTRACE_GETEVENTMSG`` 返回跟踪者 PID 命名空间中的新任务 ID。新任务在
执行用户代码前停止，seize 关系报告 ``PTRACE_EVENT_STOP``，普通关系报告
``SIGSTOP``。使用 ``CLONE_UNTRACED`` 时跳过自动跟踪。
``PTRACE_O_TRACEVFORKDONE`` 在子任务 exec 或退出并解除共享地址空间后，
于父任务返回用户态前报告完成事件。

跟踪关系由发起请求的线程持有。跟踪者线程组可以等待被跟踪线程的停止和退出，
无需指定 ``__WALL``。``__WNOTHREAD`` 将等待限制为调用线程持有的跟踪关系。
跟踪者与自然父进程不同时，退出先报告给跟踪者，然后由自然父进程回收。

``PTRACE_O_TRACEEXIT`` 在退出清理前报告 ``PTRACE_EVENT_EXIT``，正常退出、
信号终止、线程组退出和 exec 清理兄弟线程均经过此停止。
``PTRACE_GETEVENTMSG`` 返回 Linux wait 编码的退出状态，并包含已生成 core 文件的标志。
停止期间保留寄存器、地址空间和打开的文件，跟踪者恢复或脱离后完成退出。
退出事件已固定的状态在停止期间收到 ``SIGKILL`` 后继续保留。

非主线程 exec 会接管原主线程的进程 ID，并使原线程 ID 消失。
跟踪者可依次观察原主线程的退出停止、新进程 ID 下的 exec 事件和后续退出。
``vfork`` 子任务的退出停止完成并释放共享地址空间后，父任务才报告
``PTRACE_EVENT_VFORK_DONE``。

``PTRACE_O_EXITKILL`` 使跟踪者线程退出时向仍由它跟踪的目标发送 ``SIGKILL``。
可在 ``PTRACE_SEIZE`` 时设置，也可通过 ``PTRACE_SETOPTIONS`` 设置或清除。

寄存器与内存
============

支持 ``PTRACE_GETREGS``、``PTRACE_SETREGS``、``PTRACE_GETFPREGS``、
``PTRACE_SETFPREGS``、``PTRACE_GETREGSET`` 和 ``PTRACE_SETREGSET``。
``NT_PRSTATUS`` 的 216 字节布局与 x86-64 Linux ``user_regs_struct`` 一致。
通用寄存器读取也返回 GS 基址和选择子；写入基址在被跟踪线程恢复时生效。
``NT_PRFPREG`` 提供 512 字节的 FXSAVE 映像。在启用 XSAVE 的机器上，
``NT_X86_XSTATE`` 还提供标准 XSAVE 格式的全部已启用状态，包括 AVX 寄存器。
``PTRACE_PEEKDATA``、
``PTRACE_PEEKTEXT`` 和对应的 POKE 请求访问目标任务地址空间；写入会保留 VMA
原保护，并对私有文件映射执行 COW。

``PTRACE_PEEKUSER`` 和 ``PTRACE_POKEUSER`` 支持对齐的 x86-64 通用寄存器字。
通过 ``struct user.u_debugreg`` 可设置四个指令断点或数据监视点。命中时调试器
收到 ``SIGTRAP``，可通过 ``PTRACE_GETSIGINFO`` 读取 ``TRAP_HWBKPT``，并通过
DR6 确定命中的槽。调试寄存器在用户态返回时装载，在进入内核时禁用。
不可写的段寄存器和无法识别的请求返回 ``EIO``。``PTRACE_SETOPTIONS`` 的无效
选项位返回 ``EINVAL``。``PTRACE_SEIZE`` 的无效选项位或非零地址返回 ``EIO``。

``PTRACE_O_TRACESECCOMP``、``PTRACE_LISTEN`` 和
``PTRACE_SETSIGINFO`` 尚未实现。

进程崩溃转储
============

默认处置包含转储的信号终止进程时，内核可在故障线程的当前目录中生成
Linux x86-64 ELF ``core`` 文件。文件包含各线程的通用寄存器和浮点寄存器、
故障信号信息、辅助向量和文件映射。程序的堆栈、匿名映射和符合默认筛选
条件的文件页可由 GDB 读取。可通过 ``MADV_DONTDUMP`` 排除映射中的页，
再通过 ``MADV_DODUMP`` 恢复默认筛选。

内核检查进程的 dumpable 状态、目录权限、``RLIMIT_CORE`` 和
``RLIMIT_FSIZE``，并验证输出文件的类型、所有者和权限。完成转储后，
``waitpid()`` 的状态包含 ``WCOREDUMP``，``waitid()`` 返回 ``CLD_DUMPED``。
目前文件名固定为 ``core``，尚无 ``core_pattern``、管道处理器或
``/proc/PID/coredump_filter`` 接口。

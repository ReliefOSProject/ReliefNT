================
PID 命名空间
================

PID 命名空间是 Linux 扩展，不属于 POSIX。它为任务提供分层 PID/TID 编号，
不改变内核内部任务身份。命名空间层级最多 32 层，每层的 PID 上限为
4,194,304。

创建与加入
==========

``clone()`` 和 ``clone3()`` 的 ``CLONE_NEWPID`` 为子任务创建新的 PID 命名空间。
创建要求当前用户命名空间中的 ``CAP_SYS_ADMIN``，或在同一次 clone 中创建
``CLONE_NEWUSER``。新命名空间内的第一个任务编号为 1，父任务仍在原命名空间，
并以原命名空间可见的编号接收 clone 返回值。后续子任务继承该命名空间。
``CLONE_NEWPID`` 不能与 ``CLONE_THREAD`` 组合。

``unshare(CLONE_NEWPID)`` 和 ``setns(fd, CLONE_NEWPID)`` 只选择未来子任务使用的
命名空间，不改变调用任务现有 PID。创建需要当前用户命名空间的
``CAP_SYS_ADMIN``。加入需要当前和目标 PID 命名空间 owner 用户命名空间中的
``CAP_SYS_ADMIN``，且目标必须是当前 PID 命名空间或其后代。``CLONE_NEWUSER``
要求调用进程为单线程；单独使用 ``CLONE_NEWPID`` 不要求这一条件。PID 命名空间
切换不要求 ``CLONE_FS`` 状态独占。

编号可见性
==========

每个任务在从自身 PID 命名空间直到初始命名空间的每一级均有 PID/TID 映射。
父命名空间可见子命名空间中的任务，子命名空间不能通过数字 PID 查找父级或
兄弟命名空间中的任务。``getpid()``、``gettid()``、``getppid()``、进程组与会话
接口、等待接口、信号接口、pidfd 和 ``/proc`` 任务编号按调用者的命名空间转换。
``/proc/<pid>/status`` 的 ``NStgid``、``NSpid``、``NSpgid`` 和 ``NSsid`` 列出
可见层级编号。

命名空间内 PID 1 作为子进程回收者。其退出会向命名空间内剩余任务发送
``SIGKILL``，并阻止继续创建该命名空间中的任务。父命名空间中的调用者仍可等待
子命名空间 init。

当前不支持 ``clone3()`` 的 ``set_tid`` 数组、PID 命名空间专用 pidfs ioctl，
也不提供 cgroup namespace。``/proc`` 进程编号按挂载该 procfs 实例时关联的 PID
命名空间解析。

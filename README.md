# ntsync-android-bionic

Linux `ntsync` 内核驱动（`drivers/misc/ntsync.c`）的用户态替代实现，面向
Android。提供 NT 信号量、可递归/可遗弃互斥量、自动/手动重置事件，支持
`WAIT_ANY` / `WAIT_ALL` 与超时。跨进程：对象放在共享内存里，等待走 futex。

目标是给 Proton/Wine 的 ntdll（`dlls/ntdll/unix/sync.c`）提供 ntsync 快速路径，
用在没有 `/dev/ntsync` 设备的 Android 上。

## 为什么需要它

Wine 的 ntsync 后端依赖内核驱动 `/dev/ntsync`。Android 的 GKI 内核不编译这个
驱动，没有 root 也没法加载外部模块，所以这条路径在设备上直接不可用，所有同步
原语只能退回 wineserver 往返。

本库用共享内存 + futex 实现了同一套语义，C ABI 与 `<linux/ntsync.h>` 的 ioctl
一一对应，Wine 侧只要把 `ioctl(fd, NTSYNC_IOC_*)` 换成 `ntsync_*()` 调用即可。

## 架构（内核概念 → bionic 原语）

| 内核 ntsync | 本库实现 |
|---|---|
| 全局对象表（`ntsync_device`） | 文件映射里的固定槽表 |
| `dev->wait_all_lock` | 自己实现的进程共享 robust 锁（bionic 没有这个能力） |
| 每对象等待队列 + `wake_up_process` | 每对象一条侵入式等待链；每个等待者睡在自己节点的 futex 字上 |
| 唤醒后重检（`try_wake_any/all`） | 等待者被唤醒后重算条件；链表为空时整条唤醒遍历直接跳过 |
| fd 生命周期 / 关闭即回收 | 创建者 pid + holder 集合 + `ntsync_sweep_dead()` |
| `get_task` 所有者死亡检查 | 显式 `ntsync_mutex_kill`（与内核一致） |

区域在首次使用时初始化；路径优先取 `ntsync_init(path)` 参数，其次 `$NTSYNC_SHM`，
最后 `$TMPDIR/ntsync_userspace.shm`（调用方需要导出 `TMPDIR`；Termux 给每个进程
都导，所以所有 Wine 进程自动共用同一区域）。第一个打开者用 `flock` 串行化创建
与初始化，后续进程只 `mmap`。容量为 16384 个对象、8192 个等待节点、2048 个
holder 集合。

`NTSYNC_SHM` 是为容器化环境准备的（比如 GameNative）：那里 wineserver 和游戏进程
的 `TMPDIR` 不同，不指定就看不到同一个区域。

每个槽的对象状态（信号量计数、事件标志、互斥量所有者/递归层数/遗弃标记）压进
一个 `u64`，用无锁 CAS 修改，所以信号操作和已满足的等待都不需要抢锁。一个槽正好
一个 64 字节缓存行。区域锁只保护等待者登记、唤醒遍历，以及创建/关闭。

### 为什么锁不是 pthread 互斥量

bionic 没有 robust 互斥量。`pthread_mutexattr_setrobust`、`pthread_mutex_consistent`
和 `PTHREAD_MUTEX_ROBUST` 在 `libc.map.txt`、`pthread.h`、`pthread_mutex.cpp` 里
一个都没有；bionic 自己在 `pthread_mutexattr_setpshared` 的注释里就写着共享互斥量
「进程持锁死掉时不会清理」。

用普通共享 pthread 互斥量的话，第一个在持锁时被杀的 Wine 进程就会把整个区域永久
锁死，前缀里所有其他进程接下来都会卡在 ntsync 里。所以锁在 `src/lock.c` 里自己
实现：

- 快路径一次 CAS，不产生系统调用
- 竞争者带 2 ms 超时睡在 futex 上，醒来检查持有者进程与线程是否还活着
- 持有者已死就窃锁，窃锁者在别人拿到锁之前先跑 `ntsync_region_repair()`

修复逻辑是照着「对任意中断点都安全」写的，不是只针对某一个崩溃点：它从权威的
`in_use` / `registered` 标志重建等待节点池和 holder 池，不去信任崩溃时可能留下
悬空指针的空闲链表；丢弃所有者已死的等待节点；然后回收创建者和所有 holder 都已
死的对象（并唤醒等在它们上面的人，让这些等待以 `-EINVAL` 失败而不是永久阻塞）。

在区域操作中间随机时刻杀子进程验证过：60 次里 60 次区域都仍然完全可用，哨兵对象
没有被误回收。

崩溃的代价：持锁进程死掉后，第一次 ntsync 调用会先阻塞约
`STEAL_CONFIRMATIONS × LOCK_PARK_NS` = 4 ms，才窃锁并修复区域。这是确认「持有者
真的死了、而不是只是被抢占」的代价，每次崩溃只付一次，不是每个操作都付。设备上
表现为 `lock_survives_dead_holder` 这一项约 4 ms，而空载运行时约 0 ms；之后所有
操作恢复正常。把这个值调小恢复更快，但会提高「从只是被抢占的持有者手里抢锁」的
概率，那比多等 4 ms 糟糕得多，所以两次探测保留。

## 构建

只用 Android NDK 工具链，不用宿主机编译器：本库面向 bionic（没有 robust 互斥量、
有 `gettid()`、Android 链接器），拿 glibc 编会恰好掩盖掉这些差异。

**工具链路径不写死。** 脚本不猜 NDK 装在哪，也不提供默认值，由调用方通过
`--cc` 或 `CC` 指定：

```sh
# 指定交叉编译器（必填）
./build-android.sh --cc /path/to/ndk/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android28-clang

# 或用环境变量
export CC=/path/to/ndk/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android28-clang
./build-android.sh
```

`AR` / `llvm-readelf` / `llvm-nm` 缺省时从编译器同目录推导（NDK 的布局就是这样），
也可以用 `--ar` / `--readelf` 单独指定。换别的 bionic 工具链同样适用。

### 常用命令

```sh
./build-android.sh --cc <编译器>                  # 编译动态库（默认动作）
./build-android.sh --cc <编译器> --test           # 编译设备测试程序
./build-android.sh --install <目录>               # 安装 .so 与头文件
./build-android.sh --clean                        # 清理产物目录
./build-android.sh --help                         # 完整选项说明
```

### 多 ABI

`--target` 可重复，每个三元组一份产物目录：

```sh
NDK_BIN=/path/to/ndk/toolchains/llvm/prebuilt/linux-x86_64/bin

./build-android.sh --cc "$NDK_BIN/aarch64-linux-android28-clang" \
                   -t aarch64-linux-android
./build-android.sh --cc "$NDK_BIN/armv7a-linux-androideabi28-clang" \
                   -t armv7a-linux-androideabi
./build-android.sh --cc "$NDK_BIN/x86_64-linux-android28-clang" \
                   -t x86_64-linux-android

./build-android.sh --install ./out     # 按 ABI 分目录拷出去
```

产物布局：

```
build/<三元组>/libntsync_android.so
build/<三元组>/test_ntsync
build/<三元组>/test_stress
```

`--install` 会把 `.so` 按 ABI 分到 `lib/arm64-v8a`、`lib/armeabi-v7a`、
`lib/x86_64`，头文件放到 `include/`。

### 16 KB 页对齐

Google Play 要求 64 位原生库按 16 KB 页对齐。NDK 29 默认就是 `0x4000`，脚本每次
构建后仍会校验一遍。armeabi-v7a 是 32 位、只有 4 KB 页，对它跳过这项检查。

手动校验：

```sh
$NDK_BIN/llvm-readelf -lW build/aarch64-linux-android/libntsync_android.so | grep LOAD
# 最后一列必须是 0x4000
```

## 环境变量

- `NTSYNC_SHM` — 覆盖共享区域路径。
- `NTSYNC_NO_SIGUSR1_BLOCK=1` — 取区域锁时不再延迟 SIGUSR1。默认会屏蔽
  SIGUSR1（每次取锁两次 `pthread_sigmask` 系统调用）：Wine 用 SIGUSR1 挂起线程，
  一个持着共享锁被挂起的线程会把区域上所有进程一起卡死。只有宿主进程从不安装
  SIGUSR1 处理函数时（也就是不在 Wine 里跑）才可以设这个开关。
- `NTSYNC_DEBUG=1` — 输出到 stderr、stdout 和 `$TMPDIR/ntsync_debug.log`（文件是
  游戏内诊断的可靠通道）；每 10 秒打印一次进程统计（等待次数、快路径命中、取锁
  次数、唤醒遍历次数、信号到被调度的唤醒延迟）；等待卡住时打印对象状态。
- `NTSYNC_SWEEP_INTERVAL_SEC` — 死进程清理的自动扫描间隔，默认 30。内核驱动靠
  fd 释放回收死进程的对象，用户态没有这个钩子，所以本库自己跑，全区域限频。
  只从等待路径触发（睡之前、以及等待超时），这些线程有空闲，扫描不会落在延迟
  敏感的发送方身上。`0` 关闭。
- `NTSYNC_SPIN_ITERS` — 睡眠前的有界自旋，默认 `0`（关闭）。大于 0 时，快路径
  没满足的等待者会在睡到 futex 之前，在只读的可获取性检查上自旋 N 次。自旋按线程
  自适应（JVM 式信用：赢了加预算、空转双倍扣、没信用的线程每 8 次才探测一次）。
  只对短交接负载有用：信号在几微秒内到达才有收益，会合型等待（生产者-消费者
  节流、vsync 轮询）只会白烧 CPU。判据是 `NTSYNC_DEBUG` 统计里 `wake_walks` 与
  `signal_ops` 的比值——比值低说明多数信号是空响、等待通常很短，那才是自旋有
  收益的象限。
- `NTSYNC_SPIN_TAIL_US` — 截止前的自旋尾，默认 `0`（关闭），上限 2000。等待有
  超时时，最后 N 微秒用自旋代替停泊。futex 超时不可能比进程的 timer slack 更准
  （bionic 下 50 us），而帧节奏等待正是拿这个做判据，所以这是「正好落在帧边界」
  和「晚 60-100 us」的区别。如果程序自己能控制进程，更省的办法是
  `prctl(PR_SET_TIMERSLACK, 1)`。
- `NTSYNC_SPIN_TAIL_BUDGET_PCT` — 自旋尾最多占一个核多少，默认 15，`0` 表示不限。
  按线程的令牌桶按这个速率补充，所以调错（尾巴比帧还长）时会在几帧内被限流，
  而不是把一个核钉死。

## 源码布局

- `src/region.c` — 打开 / mmap / 初始化 / 版本校验，惰性稀疏布局
- `src/lock.c` — 进程共享 robust 锁（bionic 没有等价物）
- `src/object.c` — 槽/节点/holder 分配、等待链、唤醒遍历、状态打包、无锁获取与回滚
- `src/wait.c` — 等待引擎（快路径、登记、自旋、futex、超时、自旋尾）
- `src/sweep.c` — 死进程回收与崩溃修复
- `src/diag.c` — 诊断、统计、可调项
- `src/api.c` — 导出的 C ABI
- `include/ntsync_user.h` — C 头文件（结构体布局与 `<linux/ntsync.h>` 一致）
- `src/exports.map` — 版本脚本：只导出 C ABI

## API

C API 与内核 ioctl 一一对应：对象用 `uint32_t` handle 标识而不是 fd，所有函数成功
返回 `0`、失败返回负 errno（`-EINVAL`、`-EPERM`、`-EOVERFLOW`、`-ETIMEDOUT`、
`-EOWNERDEAD`、`-EFAULT`），与内核完全一致。

```c
ntsync_init(NULL);                  /* 或 ntsync_init("/path/to/region") */

uint32_t sem;
ntsync_create_sem(&sem, &(struct ntsync_sem_args){ .count = 0, .max = 4 });

uint32_t objs[] = { sem };
struct ntsync_wait_args wait = {
    .timeout = UINT64_MAX,          /* 绝对时间，纳秒，CLOCK_MONOTONIC */
    .objs = (uintptr_t)objs,
    .count = 1,
    .owner = gettid(),
};
int ret = ntsync_wait_any(&wait);   /* 成功返回 0 并写 wait.index；
                                       取到被遗弃的互斥量返回 -EOWNERDEAD */
uint32_t prev = 1;
ntsync_sem_release(sem, &prev);     /* prev 被改写成旧计数 */
ntsync_close(sem);
```

handle 就是普通整数，进程间怎么传都行（共享内存、环境变量、你自己的服务器协议），
不需要传 fd。handle 0 永远不会被分配（槽 0 保留），因为它是
`ntsync_wait_args.alert` 里「无 alert」的哨兵值。

### 门铃 fd 与武装等待（给 wineserver 这类 poll 循环）

对象身份是 u32 handle，不是 fd，所以单线程的 select()/poll() 消费者（wineserver）
没法直接睡在对象上。库为每个对象提供一个进程内的门铃 eventfd：

- `ntsync_obj_fd(handle, &fd)`：取得本进程的门铃（首次调用创建）；对象变为可满足
  的每一次边沿都会写入一个 token（单调计数，读干由消费者负责）。
  `ntsync_bind_fd(fd, handle)`：接收经 `SCM_RIGHTS` 中继来的门铃；
  `ntsync_unbind_fd(handle)`：放掉一个引用，归零即关。
- 消费者协议：poll 门铃 → drain → `ntsync_try_wait`（0 超时的原子获取）或直接
  `ntsync_armed_probe`。`ntsync_arm` 把等待节点长期挂在对象上（等价内核的
  wait_queue_entry），脉冲这类不留状态的交付也能送达；`ntsync_disarm` 退订。
- 门铃是提示不是真相：token 与对象状态允许短暂不一致（多余的 token 无害），
  获取永远走 try_wait/arm 的原子路径。
- 区域脑裂防护：`ntsync_region_nonce(&n)` 返回本区域的随机身份；跨进程传 handle
  时把 nonce 一起传，对不上就拒绝使用，别猜。

### 区域布局版本

共享内存文件名带 `.vN` 布局版本后缀（`ntsync_userspace.v3.shm`），布局不同的构建
永远不会打开同一个区域。残留的过期文件会被 unlink 后重建，绝不原地 truncate 或
清零——那会让还映射着旧文件的进程 SIGBUS 或读到脏数据（旧映射者保留自己的幽灵
inode，不受影响）。v2 起区域头带随机 nonce，等待节点带脉冲交付标记，等待节点池
扩到 16384（武装等待会长期占用节点）。v3 起每个对象带引用计数、持有点按
`(pid, count)` 记数，`ntsync_close` 只减自己那一个引用。

### 对象生命周期

与内核的 fd 引用计数一致：

- `ntsync_create_*` 返回的句柄带一个引用。`ntsync_dup` 加一个，`ntsync_close`
  减一个，归零才释放槽并唤醒等待者（它们看到 `-EINVAL`）。
- 一个进程可以同时持有同一个对象的多个句柄，每个都要各自 close。持有点按
  `(pid, count)` 记数而不是只记 pid，就是因为这个：只记 pid 时第一个
  `close` 会把别的仍活着的句柄所依赖的记录一起抹掉。
- `ntsync_retain` / `ntsync_release` 是接手中继句柄时用的加/减引用，语义与
  `dup`/`close` 相同，只是 `release` 即使减到零也不销毁对象（调用方只表示
  「不再跟踪这个对象」，所有权还在创建者那边）。
- 创建者进程退出后，创建者那份引用随之消失；对象由仍然活着的持有者保活，
  最后一个持有者也消失后由 sweep 回收。

### 语义细节（与内核一致）

- `sem_release` 在会超过 `max` 时返回 `-EOVERFLOW`，计数保持不变。
- 互斥量按所有者 tid 递归（tid 是系统范围的，所以跨进程的所有权也能工作）；
  `mutex_unlock` 把之前的递归层数写回 `args->count`；`mutex_kill(handle, owner)`
  把互斥量标记为遗弃（调用者不是所有者时返回 `-EPERM`）。取到被遗弃的互斥量会
  成功，等待/读取调用返回 `-EOWNERDEAD`。
- 自动重置事件被一个等待者消费；手动重置事件保持有信号直到
  `ntsync_event_reset`；`ntsync_event_pulse` 与内核一致：自动重置事件把脉冲交付给
  恰好一个已排队的等待者，手动重置事件唤醒全部排队等待者，之后事件回到无信号，
  任何后来者都看不到脉冲发生过（交付记在等待者自己的节点上）。
  `ntsync_event_set` / `_reset` / `_pulse` 把之前的信号状态写进 `*prev`
  （非 NULL 时），与内核 ioctl 一致。
- 可警报等待遵循内核契约：`alert` 非 0 时它指定一个事件对象，该事件有信号就中止
  等待，等待返回成功且 `index == count`。对象与 alert 同时就绪时对象优先
  （内核的判定顺序）。
- `timeout == UINT64_MAX` 表示无限等待；否则是 `CLOCK_MONOTONIC` 上的绝对纳秒
  截止时间（带 `NTSYNC_WAIT_REALTIME` 时用 `CLOCK_REALTIME`）。
- 单次等待最多 64 个对象（`NTSYNC_MAX_WAIT_COUNT`）。`wait_any` 允许重复句柄
  （取最小命中下标），`wait_all` 拒绝重复（`-EINVAL`），与内核一致；
  `count == 0`：wait-any 睡到超时，wait-all 立即成功。
- 等待参数校验与内核对齐：`pad != 0`、未知 `flags` 位、`owner == 0`（哪怕集合里
  没有互斥量）都返回 `-EINVAL`。
- 持区域锁期间默认屏蔽 SIGUSR1（Wine 用它挂起线程，挂起在临界区里会把整个区域
  卡死）；不需要这层保护的宿主进程可以用 `NTSYNC_NO_SIGUSR1_BLOCK=1` 关掉。

### 与内核的差异

- 关闭一个还有别的线程/进程在等待的对象，会让那些等待以 `-EINVAL` 失败（内核靠
  fd 引用让对象存活）。
- 崩溃进程泄漏的对象不会自动回收（用户态没有 fd 关闭钩子）。在子进程退出后由
  启动器或服务器进程调用 `ntsync_sweep_dead()`。
- 等待不会被信号以 `-ERESTARTSYS` 语义打断；`EINTR` 唤醒会被吸收，等待继续。

## 测试

### autotools 构建

```sh
./autogen.sh                     # 或让构建系统自己跑 autoreconf -fi
./configure --host=aarch64-linux-android --enable-shared --disable-static
make                             # 只编库
make tests                       # 编测试程序
```

`make` 默认不编测试程序：它们不是库的一部分，也不该进安装树。

### 测试程序

两个测试程序都是给设备编的：要验证的正是 bionic，编成宿主程序验证的是另一个
libc，没有意义。

它们直接编库源码、不链接 `libntsync_android.so`，所以产物是自足的——没有
RUNPATH、没有对库的依赖，push 一个文件就能跑，不受部署位置影响。

```sh
# 方式一：autotools
make tests

# 方式二：独立脚本（不需要 autotools）
./build-android.sh --cc <编译器> --test

# 推到设备上跑（Termux 或 bionic rootfs 里都行）
adb push test_ntsync /data/local/tmp/
adb shell /data/local/tmp/test_ntsync /data/local/tmp/ntsync-test.shm

adb push test_stress /data/local/tmp/
adb shell /data/local/tmp/test_stress /data/local/tmp/ntsync-stress.shm all
```

`test_ntsync` 一次只验证一个操作的语义（445 项检查）。`test_stress` 并发地压同一
批路径，这是唯一能让登记/唤醒竞态和 `WAIT_ALL` 回滚真正被跑到的方式：16 线程
× 2000 次令牌交接、4 进程 × 1000、8 线程 × 5000 次互斥交接（带互斥破坏计数器）、
5000 次创建/使用/关闭、以及 40 轮子进程在等待中死亡、每轮在每次扫描两侧校验哨兵
对象。

两个都必须串行跑：若干测试会 fork，而 fork 落在另一个线程持着区域锁的时候，会让
子进程拿到一把「所有者不存在于其中」的锁。

## 接入 Proton / Wine

本库只构建动态库。Wine 把 `libntsync_android.so` 链接进 ntdll 的 unix 侧（或者
`dlopen` 它），然后把 `dlls/ntdll/unix/sync.c` 里的 ntsync 调用改到 `ntsync_*`
函数上，不再走 `ioctl(fd, NTSYNC_IOC_*, ...)`。所有打开同一个区域路径的进程看到的
是同一批对象；进程退出后由服务器/启动器调用 `ntsync_sweep_dead()` 兜底回收。

推荐的接线形状（与 esync 后端同构，避免状态两存）：

- 对象由 wineserver 拥有：NT 句柄引用计数就是对象生命周期，最后一个句柄关闭时
  server 析构里调 `ntsync_close(handle)`。客户端 NtClose 只清自己的缓存，不碰
  共享槽，引用计数问题因此不存在。客户端若确实要长期持有一个中继来的句柄，
  用 `ntsync_retain` 加引用、`ntsync_release` 减引用（两者按进程计数，同一进程
  多个句柄各记一份）。
- 客户端拿身份：create/open/get 请求的回包里带 u32 handle（`fsync_shm_idx` 字段）
  和区域 nonce（`NTSYNC_ANDROID_USED_BY_SERVER` 是 server 放在
  `init_first_thread` 回包 `inproc_device` 里的哨兵值，告诉客户端走用户态
  ntsync）。客户端把 handle 缓存进句柄表，所有操作直达库。
- wineserver 自己的等待循环不阻塞：对它需要观察的对象 `ntsync_obj_fd()` 拿门铃、
  为排队条目 `ntsync_arm()`，select 唤醒后 `ntsync_armed_probe()` 收割；server→
  client 方向的信号由库内部门铃广播，client→server 方向靠门铃 + try_wait，
  两边看到的是同一份状态，不需要镜像。

## 许可

GNU Lesser General Public License v3.0，见 [LICENSE](LICENSE)。LGPL-3.0 通过引用
并入 GPL-3.0 的条款（<https://www.gnu.org/licenses/gpl-3.0.txt>）。这允许把
`libntsync_android.so` 链接进 Wine（LGPL-2.1+）或其他程序而不影响它们自身的许可，
同时本库本身保持 copyleft。

`include/ntsync_user.h` 的结构体布局与内核的
GPL-2.0-with-syscall-exception uapi 头文件 `<linux/ntsync.h>` 相同；注意上游那个
头文件的许可不同。

## 参考

- [linux-7.3.8](https://www.kernel.org/)
- [joshuatam/ntsync-android](https://github.com/joshuatam/ntsync-android.git)

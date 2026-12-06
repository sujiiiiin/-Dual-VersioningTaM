# dual-versioning STM

实现位于 `template/tm.cpp`，保持 `include/tm.hpp` 的 C ABI。依据
`cc-project.pdf` §1.2、§1.3.2、§1.3.3、§2.2 以及 docs 中三份讲义。

## 执行与同步

- 每个 region 有一个 Batcher。`gate` 是自旋锁，只保护 batch 成员计数、
  segment 注册和 epoch 边界处理；等待下一 epoch 的事务在原子 `epoch`
  计数上自旋（长时间等待时 `yield`），不进入内核睡眠。最后离开的事务完成
  边界处理后以 release 语义推进 `epoch`，一次放行全部等待者。
- 放宽的准入（讲义 Optimization 1）：没有事务排队时，RO 可以加入正在运行的
  epoch，直到本 epoch 有 RW 提交；RW 可以加入，直到本 epoch 有 RW 结束
  （提交或 abort）。一旦有事务排队，新事务一律排队，保证 epoch 能结束。
- 每个 aligned word 有两个副本：`copies[0]` 是已提交状态，在 epoch 内不变；
  `copies[1]` 存放本 epoch 的暂定写入。RO 直接从 `copies[0]` 连续拷贝，
  合法的 RO 读取不会因冲突 abort。epoch 结束时只把已提交事务写过的 word
  从 `copies[1]` 拷回 `copies[0]`，工作量与写操作数成正比。
- word 元数据是一个 64 位原子字：epoch（40 位）、首个访问者 ID（21 位）、
  多访问者标记和 written 标记，用 CAS 修改，RO 不访问它。只有本 epoch 的
  唯一访问者可以写入；其他 RW 对已写 word 的访问会 abort。多个 RW 可以共同
  读取尚未写入的 word。旧 epoch 的元数据按需视为未占用。
- abort 的事务立即释放它写过的 word：这些 word 只被它独占访问过，释放后
  同一 epoch 的其他 RW 不必与一次已作废的写入冲突。
- 频繁写入的控制字段（`gate`、`epoch`、事务 ID 计数）各占一条缓存行，与每次
  访问都读取的 segment 表分开，避免 false sharing。

同一 batch 可以按“所有 RO 在先，成功 RW 在后”线性化：RO 只见上一
epoch 的快照，且只在本 epoch 尚无 RW 提交时才能加入；成功 RW 对其他成功
RW 写入或释放的 word 不存在读取依赖，所以 RW 的成功修改可以按任意顺序串行化。
任何 RW 提交之后，新事务都要等到下一 epoch，保证已返回的提交对后续事务可见。

## 地址及内存生命周期

共享地址是 opaque token：高 16 位为 segment slot，低 48 位为字节偏移。
支持指针加偏移；不能直接解引用。首段使用 slot 1，slot 0 保留。
最多同时存在 65,534 个动态 segment；耗尽时 `tm_alloc` 返回 `nomem`。
slot 只在 epoch 边界回收后复用。

分配同时创建两个零填充 payload 和 word 元数据。新 segment 在本 epoch
只对创建事务可见，提交后可供后续 epoch 使用，abort 则在边界回收。
`nomem` 不终止事务。

`tm_free` 保守地取得整个 segment 的所有 word 的独占访问权，防止 RW 的
read/free 和 free/free 冲突；RO 仍可使用其快照。仅成功提交的 free 在边界
真正回收内存；abort 的 free 不生效。同一事务 alloc 后 free 可以正常提交。
`tm_destroy` 回收全部尚存 segment，包括首段。

任一操作返回 abort 前会完成事务退出和资源登记；调用方无需、也不能再对
该事务调用 `tm_end`。这符合接口规定。

## 验证与运行

所有编译及执行均放在 Slurm 计算节点，不在登录节点做性能测试。例如：

```bash
srun --qos=build --nodes=1 --ntasks=1 --cpus-per-task=4 --mem=4G \
  --time=00:30:00 --pty bash
# 必要时使用集群 GCC 工具链：module load gcc/11.3.0
make -C template build
make -C tests check
make -C reference build
make -C grading build
mkdir -p tests/logs
./grading/grading 453 ./reference.so ./template.so > tests/logs/grading-453.log 2>&1
```

`tests/dual_versioning.cpp` 使用白盒方式只观察 Batcher 的等待数来安排确定性
并发，读写和提交仍通过公开 API。覆盖自身写入可见性、重复写、RO/RW 快照、
读写冲突、多 word 中途 abort、alloc/free 回滚、非冲突 RW 同时运行、重试计数、
跨 region 隔离、多种 alignment 和超过 65,536 次 slot 轮换。

内存和未定义行为检查：

```bash
g++ -O1 -g -std=c++17 -Iinclude -pthread -fsanitize=address,undefined \
  -fno-omit-frame-pointer tests/dual_versioning.cpp -o /tmp/dual-asan
ASAN_OPTIONS=detect_leaks=0 /tmp/dual-asan
```

当前环境的 LeakSanitizer 无法执行所需的 ptrace；上述命令关闭 leak 检查，
只验证地址错误及 UB。已另外通过 Valgrind 检查泄漏。

本次验证（GCC 11.3）：

- 确定性并发测试及重试/回收测试通过，包括放宽准入（RO/RW 中途加入）的场景。
- ASan + UBSan 通过；ThreadSanitizer 通过。
- Valgrind（`--fair-sched=yes`）：0 errors，全部分配已释放。
- 官方 grader 三个 seed 均通过全部检查。
- 原始日志保存在 `tests/logs/`（不纳入版本控制）。

可以在计算节点复现另外两项检查。实现使用自旋等待，Valgrind 需要
`--fair-sched=yes`，否则线程串行调度会让自旋极慢：

```bash
g++ -O1 -g -std=c++17 -Iinclude -pthread -fsanitize=thread \
  tests/dual_versioning.cpp -o /tmp/dual-tsan
/tmp/dual-tsan
valgrind --fair-sched=yes --leak-check=full --show-leak-kinds=all \
  --errors-for-leak-kinds=all --error-exitcode=1 ./tests/dual_versioning
```

## 限制

等待采用自旋：线程数不超过 CPU 数时最快（官方 grader 按
`hardware_concurrency()` 取线程数）；超额订阅时依靠周期性 `yield` 退让。
数据 payload 共占原始大小的两倍，另有每 word 8 bytes 元数据。`tm_free`
仍逐 word 登记写入，大型 segment 的释放与其大小成正比。

## 独占节点性能测试

Slurm 作业 `3278430`（debug QoS，节点 `i33`，40 CPU，affinity 覆盖全部
40 个 grader 线程）运行 `python tests/performance.py 453 2026 454`，
使用原版官方 grader，每个 seed 7 次测量：

| seed | reference (ms) | 本实现 (ms) | 加速比 |
|---|---|---|---|
| 453 | 2188.72 | 703.79 | 3.11 |
| 2026 | 2225.37 | 708.03 | 3.14 |
| 454 | 2198.52 | 755.30 | 2.91 |

此前的第一版（严格 Batcher、condvar 唤醒、分条 mutex）在同类节点上
仅为 1.09–1.17。主要瓶颈是每个 epoch 结束时全部线程经 condvar 唤醒并
依次争抢 mutex；其次是 RO 读取与 batch 控制字段的 false sharing。

作业输出为 `tests/logs/performance-3278430.log`，结果目录为
`tests/logs/performance-3278430-20261206T224714Z/`。

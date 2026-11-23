# 第一版 dual-versioning STM

实现位于 `template/tm.cpp`，保持 `include/tm.hpp` 的 C ABI。依据
`cc-project.pdf` §1.2、§1.3.2、§1.3.3、§2.2 以及 docs 中三份讲义。

## 执行与同步

- 每个 region 有独立的严格 Batcher。第一个事务直接进入，其余事务排队；
  当前 batch 的最后一个事务退出时，发布修改并唤醒全部排队事务。
- 每个 aligned word 有两个副本。RO 始终读取本 epoch 不变的 readable 副本，
  合法的 RO 读取不会因冲突 abort；RW 可以读取自己的 writable 副本。
- word 元数据记录 epoch、首个访问者、多访问者标记、written 标记和 readable
  副本编号。只有本 epoch 的唯一访问者可以写入；其他 RW 对已写 word 的访问
  会 abort。多个 RW 可以共同读取尚未写入的 word。
- 元数据为 16 bytes/word；每个 segment 的 64 个标准 mutex 按 word 下标分条，
  只保护单个 word 操作，不跨用户代码或整个事务持锁。RO 不获取这些锁。
- epoch gate 仅保护 batch 状态、segment 注册及 epoch 边界处理。
  所有事务离开后才切换副本及回收内存；mutex 的同步同时发布下一批所需的数据。
- 每个 RW 记录首次写入的 word。只有已提交事务的 word 会切换副本，重复写入
  只切换一次。旧 epoch 的冲突元数据按需重置；abort 的写入保留为本 epoch 的
  冲突标记，但永不发布。

同一 batch 可以按“所有 RO 在先，成功 RW 在后”线性化：RO 只见上一
epoch 的快照；成功 RW 对其他成功 RW 写入或释放的 word 不存在读取依赖，
所以 RW 的成功修改可以按任意顺序串行化。新 begin 在上一 batch 有事务运行时
必须等待，保证已返回的提交对后续事务可见。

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

本次验证（计算节点 `i28`，GCC 11.3）：

- 确定性并发测试及重试/回收测试通过。
- ASan + UBSan 通过；ThreadSanitizer 通过。
- Valgrind：0 errors，退出时 0 bytes / 0 blocks，全部分配已释放。
- 官方 grader seed 453、2026 均通过全部检查，包括 1 GiB segment、首段和动态段反复回收。
- 原始日志保存在 `tests/logs/`（不纳入版本控制）。

可以在计算节点复现另外两项检查：

```bash
g++ -O1 -g -std=c++17 -Iinclude -pthread -fsanitize=thread \
  tests/dual_versioning.cpp -o /tmp/dual-tsan
/tmp/dual-tsan
valgrind --leak-check=full --show-leak-kinds=all \
  --errors-for-leak-kinds=all --error-exitcode=1 ./tests/dual_versioning
```

## 第一版的限制

这是正确性优先的基础方案。严格 batch 的唤醒和 gate 争用、分条锁以及大型
segment 的逐 word free 仍有开销；尚未实现 relaxed batcher 或原子控制字。
数据 payload 共占原始大小的两倍，另有每 word 16 bytes 元数据。

官方 grader 使用 `hardware_concurrency()` 决定线程数：在本次节点上为 40，
超过申请的 4 CPU。其时间结果仅作运行记录，不能作为正式性能结论。

## 独占节点性能测试

已提交 Slurm 作业 `3239748`：normal QoS、独占 1 节点、40 CPU、16 GiB
内存、15 分钟。normal QoS 要求 GPU 资源，故同时预留该节点的 2 GPU；
程序只用 CPU。提交时作业因 Priority 排队，尚无性能结果。

节点分配后自动调用 `python tests/performance.py`，用原版官方 grader
分别测试 seed 453、2026、454（每个 seed 自带 7 次测量）。脚本检查 CPU
分配及 affinity 是否覆盖 grader 的线程数，编译并保存二进制快照、校验和、
CPU/编译器/Slurm 信息、逐次完整日志和 `summary.csv`。

作业输出为 `tests/logs/performance-3239748.log`，具体结果目录为
`tests/logs/performance-3239748-<UTC timestamp>/`。这些运行产物不纳入版本控制。

```bash
squeue -j 3239748
sacct -j 3239748 --format=JobID,State,Elapsed,ExitCode
```

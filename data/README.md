# 实验数据与核验方法

[返回 OSFair](../README.md) · [设计哲学](../docs/philosophy.md) · [复算程序](../bench/report.py)

在仓库根目录执行 `python3 bench/report.py`，可用 Python 标准库重算各批指标、配对变化和派发样本计数。四份 TSV 仅包含实验编号、策略、负载、计量值和调度事件。第 1 轮在本目录中统一记作 1。

## 八核外部对照与关键消融

[runs.tsv](runs.tsv) 收录 308 批实验，[jobs.tsv](jobs.tsv) 收录对应的 1,232 条作业记录。每批有四项作业，按 `experiment` 和 `order` 关联。`order` 表示实际执行顺序。相同实验、负载和轮次构成一组配对。各组轮换策略顺序，每个实验各自保留完整策略作为参照。

| 实验 | 轮数 | 负载 | 配置 | 批次 |
|---|---:|---|---|---:|
| external | 4 | short、wide、mix、cg4、cg4p | full、fair、nativecg、baseline | 80 |
| ablation | 8 | wide、mix、cg4 | full、proportional、no_predict、no_pref、no_borrow、no_serial、no_retain、baseline | 192 |
| locality | 6 | wide、mix、cg4 | full、no_local | 36 |

测试运行在 VMware x86_64 虚拟机的八个虚拟 CPU 上，内核为 Linux 7.0.0-56-generic。sysbench 1.0.20 使用 CPU 测试，素数上限为 10,000，记录事件 P99。NAS Parallel Benchmarks 3.4.4 使用 OpenMP CG A，关闭动态线程数和绑核。默认等待实验清除 `OMP_WAIT_POLICY`，被动等待将其设为 `PASSIVE`。

| 负载 | 四项作业的工作线程数 | 执行内容 |
|---|---|---|
| short | 1、2、4、8 | 每项 sysbench 作业完成线程数乘以 350 个事件 |
| wide | 3、4、6、8 | 四项 sysbench 作业各运行一秒 |
| mix | 1、4、4、4 | 首项为单线程 sysbench，完成 1,600 个事件，其余为 CG |
| cg4 | 4、4、4、4 | 四项 CG 均使用默认等待 |
| cg4p | 4、4、4、4 | 四项 CG 均使用被动等待 |

### 对照策略

- `fair` 与 `nativecg` 都采用 Linux 默认调度。前者共用一个控制组，后者为每项作业独立设组，CPU 权重均为 100，不设配额。
- `full` 对应 [policy.bpf.c](../src/policy.bpf.c)。`baseline` 取消单线程保护与整组续跑，保留原有借核规则。
- `proportional` 将核时结算与预测比例改为可运行线程数占比。首选核区间、时间片和借核上限仍依赖最大最小公平份额。
- `no_predict` 将预测时长置零。`no_pref` 跳过作业的本核首选层。`no_local` 将组内线程回核与续跑的两项容差置零。
- `no_serial` 只取消单线程保护。`no_retain` 只取消整组续跑。`no_borrow` 关闭借核，也使整组续跑失去触发条件。

**借核的独立作用**取 `no_retain` 对 `no_borrow` 的同轮差异。两者均保留单线程保护、关闭整组续跑。四组 CG 的八轮周转配对变化中位数为 −87.07%。完整策略对 `no_borrow` 的变化还包含整组续跑的贡献。

### 指标口径

- `wall_ms` 从统一放行计到该作业结束。`batch_ms` 取四项的最大值，`avg_ms` 取均值。`solo_ms` 是混合负载中单线程作业的周转时间。装卸耗时另计，未放入表内。
- `cpu_ms` 为各作业 `user_ms` 与 `sys_ms` 之和。`util_pct` 为累计 CPU 用时除以八倍整批周转时间，再乘以 100。
- `migrations` 来自 perf 迁移事件。`switches` 汇总自愿和非自愿上下文切换。`loans` 统计本核首选作业仍可派发时，跨首选区补齐的次数。
- `eps` 为每秒事件数。整批吞吐量只对 wide 求和。`p99_ms` 在每批取所有 sysbench 作业各自事件 P99 的最大值。`skew_pp` 在 wide 中取各项 CPU 时间占比与 25% 之间的最大绝对差，单位为百分点。空白表示该项不适用。
- 配对变化先在同轮计算（试验值 ÷ 参照值 − 1）× 100，再取中位数。两个中位数的比值可能与此不同。结果描述本机观测，不给出其他硬件的效果保证。

## 文章中的独立实验

[paired.tsv](paired.tsv) 是文章采用的六轮对照，九种场景、两种配置，共 108 批。`baseline` 和 `full` 的差别为两项保护。八核 mix 的整批周转配对变化中位数为 −64.17%。六核 six 的单线程事件 P99 中位数从 0.27 ms 增至 0.34 ms。这组数据和后来的八轮消融独立计量。

除上述同名场景外，back 将 mix 的单线程作业排在最后，dual 使用 1、1、4、4 个线程，triple 和 six 使用 1、3、3、3 个线程，small 在四核上使用 1、2、2、2 个线程。six 用六核，其余使用八核。mixp 将 mix 的 CG 等待策略改为被动等待。

[dispatch.tsv](dispatch.tsv) 是四轮八核 mix 的独立派发追踪，记录首选结果，未混入关闭追踪时的运行时间。`t` 为单次试验内的单调时钟读数，单位纳秒。`b0` 至 `b3` 为四组累计核时差额，`w0` 至 `w3` 为借核门槛，单位均为纳秒。只保留门槛为 0、6,533,333、6,533,333、6,533,333 的样本。`team` 为满足补齐资格的作业位图。

文章中的快照对应第 1 轮 `baseline` 的 `t = 106322801002778`。当三个并行组的累计差额都达到相应门槛且 `team = 0` 时，计入文中的受限样本。该情形在两种配置下分别出现 5,325 / 6,214 次和 0 / 6,130 次。派发采样频率会随策略改变，样本比例无法代表墙钟时间比例。

## 重新运行八核基准

先按[运行环境说明](../README.md)准备专用测试虚拟机。自行构建 NPB OpenMP 的 CG A，将 `CG_BIN` 设置为该可执行文件的绝对路径。构建和复测入口如下。

```sh
make variants
bash bench/run.sh external
bash bench/run.sh ablation
bash bench/run.sh locality
```

脚本为每轮实验创建独立的 `build/runs.*` 目录，记录运行顺序、计时、程序输出和调度器启停状态。每次复测会重新生成测量数据，仓库内的 TSV 不会被改写。[复算程序](../bench/report.py)仅核验随仓库发布的记录。有关文章和数据的使用范围，参见[权利说明](../RIGHTS.md)。

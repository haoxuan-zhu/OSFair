# 实验数据与核验方法

[返回 OSFair](../README.md) · [设计哲学](../docs/philosophy.md) · [复算程序](../bench/report.py)

在仓库根目录执行 `make check`，可检查分配、借核准入和候选选择，并在本地复算公开数据。所有数字都区分实验批次。轮次在表中从 1 开始。配对变化以同轮、同场景的试验值除以参照值，减一后换算为百分比，再取中位数。

## 当前策略与核时补偿实验

[credit.tsv](credit.tsv) 包含 509 批汇总。389 批关闭观测，用来比较性能。120 批单独观测，用来查明核时差额与组内等待。每批有一行，仓库不包含虚拟机、原始进程日志或锁定读取的完整快照。

| 数据标记 | 实际策略 |
|---|---|
| `combo` | 当前默认实现。扩大保护范围，并在借核准入时扣除共同超前量。 |
| `full` | [上一版 OSFair](https://github.com/haoxuan-zhu/OSFair/tree/e6f9bbd)。保护应得一核的单线程，保留整组续跑。 |
| `capacity` | 相对上一版，只把保护扩大到当前没有额外并行能力的作业。 |
| `floor` | 相对上一版，只调整借核准入。 |
| `keep` | 只扩大续跑保护，首选核保护仍沿用上一版。 |
| `fair`、`nativecg` | Linux 默认调度，共用一个控制组或按作业建立等权控制组。 |

列 `series` 表示批次组，`seq` 是组内执行顺序，`round` 是配对轮次，`mode` 是策略。`case` 的首项为可用核数，其他项为作业线程数。混合负载首项作业用 sysbench CPU，事件总数为线程数乘以 1,600，其他作业用四线程或三线程 NAS CG A。若第二个数字为 0，其余数字都表示 CG 线程数。两组持续计算试验全部使用 sysbench，四组分别为 1、2、4、8 个线程，每项运行一秒。

| 批次组 | 负载与设置 | 轮数 | 批数 |
|---|---|---:|---:|
| fundcheck | 六个场景，分别切换保护与借核修正 | 4 | 96 |
| fundrepeat | 五个场景，加入两种 Linux 配置 | 5 | 125 |
| fundstress | 八核混合负载，分别以一线程和两线程程序开头 | 10 | 40 |
| fundwide | 1 至 8 核持续计算，对比上一版和当前版 | 4 | 64 |
| fundtail | 五、六核持续计算，四种消融配置 | 8 | 64 |
| cashtrace | 在用户态读取带锁账本，检查欠收和超前量 | 6 | 72 |
| fundevent | 由就绪与运行状态变化累计各阶段时长 | 4 | 48 |

### 同时检验速度与分配

八核 2/4/4/4 的四轮消融显示，单独放宽借核会把一部分等待转给不能额外并行的作业。前两列来自 `fundcheck`，后两列来自 `fundevent`，各取本组四轮中位数。

| 策略 | 整批周转 ms | 首项事件 P99 ms | 首项未占满两核的时间比例 | 没有任何 CG 组全员在核的时间比例 |
|---|---:|---:|---:|---:|
| full | 873.99 | 0.30 | 0.04% | 100.00% |
| capacity | 477.73 | 0.29 | 0.21% | 15.45% |
| floor | 679.33 | 6.81 | 82.01% | 12.36% |
| combo | 487.67 | 0.30 | 0.13% | 20.96% |

这个场景中，仅扩大保护的周转中位数略短。七核 2/4/4/4 的另一组五轮复测中，`capacity` 为 1,081.72 ms，`combo` 为 810.20 ms。六核 2/4/4 中，`combo` 相对上一版的首项自身周转从 398.29 ms 增至 418.56 ms。选择策略时应同时检查整批和个体。

持续计算的八档核数中，吞吐量的同轮变化中位数介于 −0.07% 和 +1.09%。五核、六核在首轮测试中的最高 P99 有回退。独立八轮复测中，五核的中位数从 6.80 ms 降至 6.32 ms，六核从 5.75 ms 升至 6.21 ms，六核迁移次数的同轮变化中位数增加 14.35%。

### 数据字典

- `batch`、`avg`、`first` 和 `other` 分别表示整批周转、平均周转、首项周转和其余作业最晚完成时间，单位均为毫秒。`first_cpu` 与 `cpu_ms` 分别为首项和整批 CPU 毫秒数，`util` 为总 CPU 用时除以可用核数与整批周转的乘积，再换算成百分数。
- `p99` 是混合负载中首项的事件 P99，持续计算时取四项各自事件 P99 的最大值，单位为毫秒。`eps` 为各组事件速率之和。`skew_pp` 为各作业 CPU 时间占比与最大最小公平目标之间的最大绝对差，单位为百分点。
- `moves` 为 perf 迁移次数，`switches` 为上下文切换次数，`loans` 为首选作业仍可派发时由其他组跨区补齐的次数。空白表示无对应观测。
- `cashtrace` 中，`samples` 是全组就绪且读取延迟不超过 100 微秒的样本数，`cores_seen` 为这些样本的平均在核数。`sample_ms` 和 `peak_ms` 分别为首项核时差额中位数和最大欠收。采样线程本身需要运行，不能据此估计组内等待时间。
- `fundevent` 仅统计首项达到目标宽度、各 CG 均有四个可运行线程的最长连续阶段。`phase_ms` 为该阶段时长。`missing_pct`、`none_pct` 分别为首项未占满所需核数、没有 CG 组全员在核的时间百分比。它们不能直接换算为屏障耗时。
- 两类诊断中的 `a_start` 和 `a_end` 以核毫秒表示首项在观测起止时刻的服务差额，负值为欠收。事件追踪中的 `loss` 为起点差额减终点差额。

### 在实验虚拟机上复测

先准备[运行环境](../README.md)。构建对照需要 patch，混合测试还要求将 `CG_BIN` 设置为 NPB 3.4.4 OpenMP 的 `cg.A.x` 绝对路径。`smoke` 为单轮功能检查。后五条命令分别运行表中的五组计时，按需选择。两组内部诊断仅提供汇总数据和口径。

```sh
make variants
bash bench/run.sh smoke
bash bench/run.sh fundcheck
bash bench/run.sh fundrepeat
bash bench/run.sh fundstress
bash bench/run.sh fundwide
bash bench/run.sh fundtail
```

## 首次公开版本的实验

下列 308 批、六轮对照和四轮派发采样来自提交 [e6f9bbd](https://github.com/haoxuan-zhu/OSFair/tree/e6f9bbd)。`full` 在所有数据文件中始终指该提交的策略。`make variants` 从当前源码分别撤销两个改动，核对上一版源码的 SHA-256，再构建原先的消融组。`bench/run.sh` 的 `external`、`ablation`、`locality` 入口继续使用这一版。

### 八核外部对照与关键消融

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
- `full` 对应[首次公开的调度器](https://github.com/haoxuan-zhu/OSFair/blob/e6f9bbd/src/policy.bpf.c)。`baseline` 取消单线程保护与整组续跑，保留原有借核规则。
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

### 文章中的独立实验

[paired.tsv](paired.tsv) 是文章采用的六轮对照，九种场景、两种配置，共 108 批。`baseline` 和 `full` 的差别为两项保护。八核 mix 的整批周转配对变化中位数为 −64.17%。六核 six 的单线程事件 P99 中位数从 0.27 ms 增至 0.34 ms。这组数据和后来的八轮消融独立计量。

除上述同名场景外，back 将 mix 的单线程作业排在最后，dual 使用 1、1、4、4 个线程，triple 和 six 使用 1、3、3、3 个线程，small 在四核上使用 1、2、2、2 个线程。six 用六核，其余使用八核。mixp 将 mix 的 CG 等待策略改为被动等待。

[dispatch.tsv](dispatch.tsv) 是四轮八核 mix 的独立派发追踪，记录首选结果，未混入关闭追踪时的运行时间。`t` 为单次试验内的单调时钟读数，单位纳秒。`b0` 至 `b3` 为四组累计核时差额，`w0` 至 `w3` 为借核门槛，单位均为纳秒。只保留门槛为 0、6,533,333、6,533,333、6,533,333 的样本。`team` 为满足补齐资格的作业位图。

文章中的快照对应第 1 轮 `baseline` 的 `t = 106322801002778`。当三个并行组的累计差额都达到相应门槛且 `team = 0` 时，计入文中的受限样本。该情形在两种配置下分别出现 5,325 / 6,214 次和 0 / 6,130 次。派发采样频率会随策略改变，样本比例无法代表墙钟时间比例。

### 重新运行首次公开版本的八核基准

先按[运行环境说明](../README.md)准备专用测试虚拟机。自行构建 NPB OpenMP 的 CG A，将 `CG_BIN` 设置为该可执行文件的绝对路径。构建和复测入口如下。

```sh
make variants
bash bench/run.sh external
bash bench/run.sh ablation
bash bench/run.sh locality
```

脚本为每轮实验创建独立的 `build/runs.*` 目录，记录运行顺序、计时、程序输出和调度器启停状态。每次复测会重新生成测量数据，仓库内的 TSV 不会被改写。[复算程序](../bench/report.py)仅核验随仓库发布的记录。有关文章和数据的使用范围，参见[权利说明](../RIGHTS.md)。

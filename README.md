# 确定性撮合与回测引擎（Matching Engine）

面向策略验证的 C++20 撮合与回测内核：价格优先、同价 FIFO 的订单簿，FullBook 可控仿真与 QuoteReplay 历史行情近似两套成交模型，整数账务、确定性调度、共享内存/磁盘回放、快照恢复，以及 Python 独立对账。

代码按 `domain / full_book / quote_replay / ledger / strategy / event_source / snapshot / trace` 拆分为 `sim_core` 静态库；`apps/` 提供回放、共享内存导出与性能基准入口，`analysis/` 提供 Python 对账与统计，`tests/` 覆盖标准撮合、生命周期、随机参考模型、恢复与回放一致性。

## 0. 项目描述

- 确定性撮合与回测引擎
  - 简介：面向策略验证的撮合与回测基础设施，提供限价/市价、GFD/IOC、价格优先与同价 FIFO 撮合，历史行情驱动的 QuoteReplay 近似成交，整数账务与 PnL，确定性事件调度、共享内存/磁盘回放、快照恢复和可审计事件轨迹。
  - 挑战：
    - (1) 撮合正确性与状态一致性：多档吃单、部分成交、撤单终态、重复订单、自成交和非法字段都必须有明确结果；拒单不能留下半更新的订单簿或账务状态。
    - (2) 确定性回测与防未来函数：相同输入必须在不同读取块大小、快照切点和运行轮次下产生相同事件轨迹、账务与结果哈希；策略发单最早在下一逻辑纳秒生效，不能看到未来行情。
    - (3) 回测真实性边界：FullBook 与 QuoteReplay 必须分离；历史行情只能按显式可见深度、`impact_ticks` 和 `queue_ahead` 近似成交，不能把“价格被触及”当作真实被动成交。
    - (4) 多载体一致性：共享内存直接回测、`shm_export` 落盘后回测与实时录盘回测必须得到相同的规范事件流；缺口、覆盖、CRC 或版本错误必须失败，不能静默跳过。
  - 设计：
    - (1) 单一调度写者 + 全局 `event_seq`：行情、订单、撤单和内部命令进入同一调度器；多源输入按 `(event_time_ns, source_id, source_sequence, record_index)` 固定排序，输出记录 `cause_event_seq`，不依赖容器遍历顺序。
    - (2) 订单簿结构：`map<Price, PriceLevel>` 维护价格档，档内 `list` 维护 FIFO，订单索引保存档位与迭代器；最优档 `O(1)`，已知订单撤单均摊 `O(1)`，每笔撮合 `O(F)+O(log P)`。
    - (3) 两套成交模型：FullBook 的全部流动性来自显式订单；QuoteReplay 只使用当时已交付的盘口可见量，并用 `impact_ticks`、`queue_ahead` 明确标记近似假设。
    - (4) 整数账务：价格、数量、金额均为整数，成交额使用 checked `__int128`；费用为每手固定值加成交额费率（向上取整）；减仓按比例移除持仓 basis；权益恒等式与 Python 独立重算对账。
    - (5) 回放与恢复：带 magic/version/length/CRC 的磁盘事件日志，2048 字节 slot 的单写多读共享内存 journal，原子快照写入，以及只读流式 `shm_export`。
  - 工作 & 成果：
    - (1) Release 下 10/10 CTest 通过；100 万条固定种子随机命令与参考模型 0 差异，双轮轨迹哈希与最终状态哈希一致；ASan/UBSan/TSan 各 9/9 通过。
    - (2) 本机 5 轮、每轮 100 万条混合命令：中位吞吐 1.68M commands/s，延迟 P50 311ns、P99 2.06μs、P999 5.10μs；2026-11-27 低负载复测为 2.30M/s、P50 231ns、P99 1.07μs、P999 9.19μs。
    - (3) 同一 SHM 序号区间直接回测、导出后磁盘回测与原始事件流哈希一致；market_data_feed 行情发布器联调 7/7、oms 网关联调 7/7 通过。

## 1. 架构总览

```
输入载体                         确定性内核                         输出
┌─────────────────────┐   ┌───────────────────────────┐   ┌─────────────────────┐
│ market_data_feed SHM │──▶│ ShmReplaySource            │   │ events.log          │
│ shm_export / 实时录盘│──▶│ DiskReplaySource           │   │ orders.csv          │
└─────────────────────┘   └─────────────┬─────────────┘   │ trades.csv          │
                                        ▼                 │ equity.csv          │
┌─────────────────────┐   ┌───────────────────────────┐   │ summary.json        │
│ maker / taker 策略   │──▶│ DeterministicScheduler     │──▶│ trace_hash          │
│ 订单 / 撤单 / 行情    │   │ 单写者 + 固定 tie-break     │   │ book/ledger hash    │
└─────────────────────┘   └───────┬───────────┬───────┘   └──────────┬──────────┘
                                  ▼           ▼                      ▼
                          ┌────────────┐ ┌──────────────┐   ┌─────────────────────┐
                          │ FullBook   │ │ QuoteReplay  │   │ Python analyze.py   │
                          │ 可控撮合    │ │ 行情近似成交  │   │ 独立对账 / 统计      │
                          └─────┬──────┘ └──────┬───────┘   └─────────────────────┘
                                └───────┬───────┘
                                        ▼
                          ┌───────────────────────────┐
                          │ EventTrace + AccountLedger │
                          │ 事件轨迹/哈希 + 整数账务     │
                          └───────────────────────────┘
```

数据流：

1. **输入层**从共享内存 journal 或磁盘事件日志读取固定序号区间，启动时可把当前提交高水位捕获为固定终点。
2. **调度层**把多源输入按规范事件键归并；策略提交的订单/撤单进入内部队列，生效时间为 `max(current_time + latency, current_time + 1ns)`。
3. **撮合层**按模式选择 FullBook 或 QuoteReplay，输出 `Accepted/Rejected/Trade/Canceled/CancelRejected/BookChanged/SelfTradePrevented` 事实。
4. **账务层**对账户归属的成交逐笔应用，更新现金、费用、带符号净仓位与 basis，并维护标记价估值。
5. **输出层**生成事件轨迹、规范哈希、CSV/JSON 结果；快照可原子写入并在恢复后继续回放。

### 术语说明

| 名词 | 含义 |
| --- | --- |
| `FullBook` | 可控订单簿仿真：全部流动性来自显式订单，严格按价格优先、同价 FIFO 撮合，成交价为被动单价格；市价单不进入 resting book。 |
| `QuoteReplay` | 历史行情驱动的近似成交模型：主动单只能吃掉当时可见盘口数量，`impact_ticks` 做不利价格调整；被动单先扣减 `queue_ahead` 才可能成交。 |
| `event_seq` / `cause_event_seq` | 全局输出事件序号 / 触发该事件的输入事件序号；用于把回报、成交和账务串成可审计因果链。 |
| `ReplayLifecycle` | 每个输入事件处理前写入的轨迹事件，标记输入序号、时间和标的，不参与业务状态修改。 |
| `SHM journal` | POSIX 共享内存环形日志：64 字节对齐段头、2048 字节 slot、`committed/oldest` 原子游标、每 slot CRC32，单写多读。 |
| 磁盘事件日志 | `P3EVLOG1` 文件头 + 变长记录（长度 + CRC32 + 负载），带 schema 版本；支持尾部不完整与中段损坏的明确区分。 |
| `snapshot` | 订单簿、订单索引、FIFO 顺序、事件/成交序号与输入游标的持久化恢复点；临时文件写完后原子替换。 |
| `trace_hash` / `final_hash` | 事件轨迹规范哈希 / 订单簿与账务最终状态哈希；不含墙钟、指针、线程调度等非确定字段。 |
| `queue_ahead` | QuoteReplay 被动单的显式初始排队量假设；历史成交量先扣减它，剩余部分才计为策略成交。 |
| `CancelAggressor` | 自成交处理策略：遇到首个将发生自成交的对手单时，保留此前合法成交，撤销主动单剩余量，不跳过该挂单去吃更差价格。 |
| `impact_ticks` | QuoteReplay 独有的不利价格调整，默认 0；与 FullBook 互斥，不重复计算。 |

### 关键设计

- **确定性总序**：所有输入进入同一调度器，由单写者应用；多源按键归并，同一来源相同时间由原始 `record_index` 稳定排序。
- **防未来函数**：策略只能看到 `StrategyView` 和当前回调事件；提交的命令最早下一逻辑纳秒生效，调度器拒绝把内部命令安排到当前事件之前。
- **拒单原子性**：先完整校验再修改状态；重复订单 ID、非法 tick/lot、非正数量、未知合约、非法市价单价格字段均拒绝，不留下档位或索引残留。
- **档内 FIFO 与被动价成交**：主动单从最优对手档开始逐笔成交，成交价取被动单价格；部分成交同时更新双方 `filled/leaves`。
- **自成交固定处理**：以 `owner_id` 判定；保留自成交前的合法成交，撤销主动单余量，并输出 `SelfTradePrevented` 与 `Canceled`。
- **两套成交模型隔离**：FullBook 不把历史快照伪装成真实挂单；QuoteReplay 不因价格触及自动成交被动单，且没有逐笔成交时默认关闭被动成交。
- **整数账务**：成交额 `price * lots * volume_multiple * amount_scale / price_scale` 使用 checked `__int128`；无法整除或溢出则拒绝入场，不在部分成交后以拒单掩盖状态破坏。
- **可重复证据**：输出只包含规范业务事实；快照恢复后重放日志后缀，结果与不间断运行一致。
- **多载体一致**：共享内存与磁盘是同一规范事件流的两种载体；直接回测与导出后回测的事件流哈希、业务轨迹和最终状态必须一致。

## 2. 目录与实现映射

### 2.1 公共契约与构建

| 文件 | 职责 |
| --- | --- |
| `include/sim/domain.h` | 领域类型：`Price/Quantity/Money/TimeNs`、订单命令、行情、成交、输出事件与拒绝原因；价格/数量用整数加 scale 表示 |
| `include/sim/full_book.h` | `FullBook` 订单簿与快照接口：提交、撤单、最优档、活动订单、不变量校验、最终哈希 |
| `include/sim/quote_replay.h` | `QuoteReplay` 行情近似模型：可见深度吃单、`impact_ticks`、`queue_ahead`、快照 |
| `include/sim/ledger.h` | `AccountLedger`：预检、逐笔成交应用、标记价、估值、快照与哈希 |
| `include/sim/strategy.h` | `Strategy`/`StrategyView`/`StrategyContext`、`DeterministicScheduler`、maker/taker 示例策略 |
| `include/sim/event_source.h` | 统一 `IEventSource`、磁盘日志读写、SHM journal 读写与 `shm_export` 契约 |
| `include/sim/snapshot.h` | 订单簿快照的原子写入与读取 |
| `include/sim/trace.h` | `EventTrace`、规范哈希、`events.log`/`orders.csv`/`trades.csv` 输出 |
| `CMakeLists.txt` | `sim_core` 静态库、`sim_benchmark`/`sim_replay`/`shm_export`、8 个 C++ 测试、benchmark smoke 与 Python 测试 |

### 2.2 撮合与成交模型 `src`

| 文件 | 职责 |
| --- | --- |
| `full_book.cpp` | 限价/市价、GFD/IOC、多档吃单、部分成交、自成交 `CancelAggressor`、不变量校验、快照与最终哈希 |
| `quote_replay.cpp` | 主动单按可见盘口成交、IOC/市价余量撤销、`impact_ticks` 价格调整、被动单 `queue_ahead` 扣减、历史成交量不重复使用 |

### 2.3 调度、策略与账务 `src`

| 文件 | 职责 |
| --- | --- |
| `strategy.cpp` | 多源归并、内部命令队列、策略可见性、命令生效时间、maker/taker 示例策略 |
| `ledger.cpp` | 现金、费用、带符号净仓位与 basis、平仓/反手核算、标记价估值、幂等成交应用 |
| `trace.cpp` | 事件轨迹与规范哈希、`events.log`/`orders.csv`/`trades.csv` 输出 |

### 2.4 回放、共享内存与快照 `src`

| 文件 | 职责 |
| --- | --- |
| `event_source.cpp` | 规范事件编解码、CRC32、`DiskLogWriter`/`DiskReplaySource`、`export_shm` 流式导出与原子替换 |
| `shm_journal.cpp` | POSIX 共享内存 journal：`shm_open` 创建、`mmap` 映射、slot 发布、`committed/oldest` 游标、越界/覆盖检测 |
| `snapshot.cpp` | 订单簿与恢复游标的二进制快照，版本校验、损坏检测、临时文件原子替换 |

### 2.5 应用与分析

| 文件 | 职责 |
| --- | --- |
| `apps/replay.cpp` | 从磁盘或共享内存回放固定区间，运行 taker 策略并输出 `events.log`、`orders.csv`、`trades.csv`、`equity.csv`、`summary.json` |
| `apps/shm_export.cpp` | `shm_export --shm NAME --from-seq N --to-seq M --output PATH`，只读流式导出共享内存区间 |
| `apps/benchmark.cpp` | 单标的混合新单/撤单基准，输出吞吐、P50/P95/P99/P999、峰值 RSS 与多轮确定性哈希 |
| `analysis/analyze.py` | 标准库实现的订单/成交/费用/PnL 统计与独立账务重算 |
| `analysis/test_analyze.py` | Python 对账工具单元测试 |

### 2.6 测试

| 文件 | 覆盖 |
| --- | --- |
| `tests/full_book_tests.cpp` | 价格优先/FIFO/被动价、拒单原子性、IOC/市价/滑点保护、自成交、快照 FIFO、事件因果与哈希 |
| `tests/quote_replay_tests.cpp` | 多档吃单与 IOC、`impact_ticks`、被动 `queue_ahead`、快照不自动成交、成交量不重复使用 |
| `tests/ledger_tests.cpp` | 开平仓、费用、标记价、反手、快照、失败原子性 |
| `tests/event_source_tests.cpp` | 磁盘日志 CRC/版本/尾部损坏、SHM 区间读取、高水位、覆盖、并发覆盖、导出与磁盘回放一致 |
| `tests/strategy_tests.cpp` | 多源确定性归并、策略延迟、maker、非法源、QuoteReplay 调度、快照恢复一致 |
| `tests/snapshot_tests.cpp` | 快照写入/读取、版本与损坏失败 |
| `tests/trace_tests.cpp` | 事件轨迹哈希稳定性 |
| `tests/random_model_tests.cpp` | 100 万条固定种子随机命令与参考模型逐事件对照，双轮轨迹/最终状态哈希一致 |

## 3. 构建与测试

环境要求：Linux、CMake ≥ 3.24、C++20 编译器（本机 GCC 14.3 实测）、Python 3（`analysis_tests` 需要）。

从零构建并运行 Release 测试：

```bash
cmake -S . -B build/release -DCMAKE_BUILD_TYPE=Release
cmake --build build/release -j
ctest --test-dir build/release --output-on-failure
```

默认注册 10 个 CTest：8 个 C++ 测试可执行文件、`benchmark_smoke` 与 `analysis_tests`。`random_model_tests` 默认跑 100 万条命令，可用 `SIM_RANDOM_COMMANDS` 调整。

构建选项：

| 选项 | 默认 | 说明 |
| --- | --- | --- |
| `CMAKE_BUILD_TYPE` | `RelWithDebInfo` | 性能测量使用 `Release` |
| `SIM_BUILD_TESTING` | ON | 构建测试并注册 CTest |
| `SIM_SANITIZER` | 空 | `address` / `undefined` / `thread` |

Sanitizer 示例：

```bash
cmake -S . -B build/asan -DCMAKE_BUILD_TYPE=RelWithDebInfo -DSIM_SANITIZER=address
cmake --build build/asan -j
ctest --test-dir build/asan --output-on-failure
```

回放示例：

```bash
# 从磁盘事件日志回放
./build/release/sim_replay --input events.log --output out --latency-ns 1000

# 直接从共享内存回放固定序号区间
./build/release/sim_replay --shm /p3_events --from-seq 1 --to-seq 100000 --output out

# 导出共享内存区间，再用磁盘日志回放
./build/release/shm_export --shm /p3_events --from-seq 1 --to-seq 100000 --output exported.log
./build/release/sim_replay --input exported.log --output out
```

Python 独立对账：

```bash
python3 analysis/analyze.py --input-dir out --initial-cash 100000000
```

输出字段：`summary.json` 包含 `inputs/outputs/cash/fees/realized_gross_pnl/equity/valuation_complete/trace_hash/book_hash/ledger_hash`；`analyze.py` 会重算 `cash/fees/realized_gross_pnl` 并给出 `reconciliation_difference` 与 `reconciled`。

## 4. 核心指标现状

以下数值来自本机 Release 实测。撮合吞吐/延迟为 **2026-12-09** 复测；确定性、Sanitizer 与联调结果来自 **2026-11-27** 的完整验证记录。

### 4.0 测试环境

| 项目 | 实测值 |
| --- | --- |
| 机器 | HP ZBook Studio 15 G8 移动工作站（笔记本，非机架服务器） |
| CPU | 11th Gen Intel Core i7-11800H @ 2.30GHz，8 核 16 线程，单路 1 NUMA 节点 |
| 缓存 | L1d 384 KiB、L1i 256 KiB、L2 10 MiB、L3 24 MiB |
| 内存 | 31 GiB |
| 内核 | Linux 7.0.0-44-generic，x86_64 |
| 编译器 | GCC 14.3.0，C++20 |
| 构建 | Release，`-O3 -DNDEBUG`；警告开启 `-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion` |
| 调频 | `powersave`；复测时系统 1 分钟负载约 5.2，存在背景负载 |
| 口径 | 单进程、单标的、单线程；不含磁盘、Python 和外部网络 |

### 4.1 撮合吞吐与延迟

基准命令混合：约 71.9% 新单、28.1% 撤单；每轮约 387,044 笔成交；市价单约占新单 10%，IOC 约占新单 20%；限价单分布在 5 个价格档（tick size 10）。

| 日期 | 轮次 × 每轮命令 | 中位吞吐 | P50 | P95 | P99 | P999 | 峰值 RSS |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 2026-12-09 | 5 × 1,000,000 | 1.68M commands/s | 311ns | 1,161ns | 2,056ns | 5,103ns | 161,980 KiB |
| 2026-11-27 | 5 × 1,000,000 | 2.30M commands/s | 231ns | 610ns | 1,072ns | 9,188ns | 161,880 KiB |

五轮最终状态哈希均为 `4075714390697146335`，说明相同输入在不同轮次产生相同订单簿状态。2026-12-09 复测受背景负载影响，吞吐低于低负载的 11-27 记录，但 P99/P999 仍满足设计目标（P99 ≤ 5μs、P999 ≤ 20μs）。

### 4.2 确定性与正确性

| 项目 | 结果 |
| --- | --- |
| Release CTest | 10/10 通过（2026-12-09 复跑） |
| 随机参考模型 | 100 万条固定种子命令，与简单参考模型 0 差异；双轮事件轨迹哈希与最终状态哈希一致 |
| 标准撮合 | 价格优先、同价 FIFO、多档吃单、被动价、部分成交、GFD/IOC、拒单原子性全部断言通过 |
| 自成交 | 首笔即自成交与部分成交后自成交均只执行 `CancelAggressor` |
| 账务 | 开平仓、反手、费用舍入、缺失标记价、快照恢复与 Python 独立重算一致 |
| 事件顺序 | 多源同时间按固定键归并；策略命令不早于下一逻辑纳秒；不同读取块与快照切点轨迹一致 |

### 4.3 回放与存储

| 项目 | 结果 |
| --- | --- |
| 磁盘日志 | 文件头/版本/长度/CRC 校验；尾部不完整与中段损坏明确区分 |
| SHM journal | 固定序号区间读取、提交高水位、慢读者覆盖检测、并发覆盖测试通过 |
| 多载体一致 | 同一 SHM 区间的直接回放、`shm_export` 导出后磁盘回放与原始事件流哈希一致 |
| 快照恢复 | 快照 + 日志后缀恢复与不间断运行的事件轨迹、订单簿和账务一致 |
| 导出原子性 | 先写临时文件，成功后原子替换；损坏或缺口返回非零并删除临时文件 |

### 4.4 Sanitizer 与项目联调

| 项目 | 结果 |
| --- | --- |
| ASan | 9/9 通过（并发 SHM 覆盖场景包含在内） |
| UBSan | 9/9 通过 |
| TSan | 9/9 通过（包含并发 SHM 覆盖/越界测试） |
| market_data_feed 发布器 | 7/7 通过：market_data_feed SHM 发布、matching_engine 只读回放与导出路径可用 |
| oms 网关 | 7/7 通过：Accepted/部分成交/全成/撤单/IOC 余量撤销映射正确 |

联调适配器不包含在本仓库：行情发布器位于 `market_data_feed`，订单网关位于 `oms`。本仓库核心测试不依赖外部柜台或产品运行时。

### 4.5 测量口径与边界

- 吞吐/延迟是单标的、单线程的撮合基准，不是全市场或完整策略回测吞吐；不能把该数字外推为生产撮合容量。
- 延迟使用 `steady_clock` 在每条命令前后取时间，包含测试循环内的事件 `vector` 构造与统计开销，不是生产级端到端延迟。
- 100 万条随机命令的参考模型对照验证的是本项目实现与简化模型的一致性，不代表真实交易所撮合规则全集。
- 2026-12-09 复测在系统负载约 5.2 的环境下完成；11-27 记录为低负载复测。两组数据都保留，避免只披露较好一组。
- QuoteReplay 的 `queue_ahead`、`impact_ticks` 是显式近似参数，回测结果不声称恢复真实交易所排队位置。

复现命令：

```bash
cmake -S . -B build/release -DCMAKE_BUILD_TYPE=Release
cmake --build build/release -j
ctest --test-dir build/release --output-on-failure
./build/release/sim_benchmark --commands 1000000 --rounds 5 --output build/release/benchmark.json
```

## 5. 与 market_data_feed / oms 的关系

三个项目共享同一条可验证交易链路，但各自保持独立构建和职责边界：

```text
market_data_feed：行情接入 / 归一化 / 分发 / 录盘
   ├─→ matching_engine：共享内存或磁盘行情回放 → 策略 → 撮合/成交/回测分析
   └─→ oms：风险计算所需的标准化行情
oms：策略订单 → 实时风控 → OMS → 撮合网关 → matching_engine
matching_engine：Accepted/Trade/Canceled → ExecutionReport → oms 账务
```

- 本项目核心库不链接 market_data_feed/oms，独立 CMake 与 CTest 可完成核心标准测试。
- market_data_feed 通过可选 SHM publisher 发布归一化 `MarketEvent`；本项目通过 `ShmReplaySource` 只读消费，不修改 market_data_feed 生产游标。
- `shm_export` 属于三项目公共数据工具：输入来自 market_data_feed 共享内存，输出标准事件日志供 matching_engine 磁盘回放。
- oms 通过可选撮合网关把订单/撤单意图映射到本项目，并把接受、成交、撤单事实映射为带稳定 `report_id` 的 `ExecutionReport`；oms 仍是订单管理、风控、幂等和预留的唯一权威。
- 本项目不发起任何外部报单，也不重复实现 oms 的风控与订单管理状态。

## 6. 边界与未实现

明确暂不支持的能力边界：

- **订单类型**：不实现 FOK/AON、改单、止损/跟踪止损、冰山单、竞价和复杂撮合算法。
- **账户与保证金**：首版单账户、净仓位，不实现多账户、跨品种组合保证金、今昨仓和 oms 生产级风控。
- **行情真实性**：QuoteReplay 只是可重复的近似回测；没有逐笔成交时默认关闭被动成交，不能据此宣称真实排队位置或收益真实性。
- **并发模型**：首版由单一调度写者修改订单簿与账务；不支持多线程同时修改同一订单簿。
- **共享内存生命周期**：单写者、多个独立只读游标；挂载、扩容和销毁由外部控制面负责，回测读者不隐式创建或清理生产共享区。
- **外部接入**：不含真实交易所柜台、真实历史行情样本和 market_data_feed/oms 源码；联调适配器在各自仓库中维护。
- **性能边界**：基准为单标的、单线程、特定订单混合；不含磁盘回放吞吐、Python 分析耗时和网络延迟。
- **长稳验收**：未执行 24 小时/72 小时长稳、内存泄漏与多标的规模压测。
- **构建选项**：`SIM_BUILD_INTEGRATION` 为预留开关，当前默认 OFF 且不参与默认构建；跨项目联调需在 market_data_feed/oms 仓库中启用对应目标。

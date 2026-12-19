# CachePilot 模拟实验记录

## 实验目的

比较四种请求调度策略在不同到达速度、前缀热度和缓存容量下的表现：

- Random
- Round Robin
- Least Loaded
- Cache SLO Adaptive

所有延迟均来自离散事件模拟，不是真实大模型推理测量。

## 模拟设置

- 每轮请求数：500
- 节点数：4
- 每个请求的 Prompt：2048 Token，其中可复用前缀为 1792 Token
- 前缀组数：8
- 热请求比例：80%
- Prefill 成本：每个未缓存 Token 0.08 ms
- TTFT SLO：180 ms
- 工作负载种子：2026、2027、2028、2029、2030
- Random 策略内部种子：42
- 缓存使用 LRU 淘汰
- 新缓存从模拟请求执行完成时开始生效

表中的数值是五轮结果的算术平均值。`Hit%` 表示成功请求中，命中 Token 数占 Prompt Token 数的平均比例。

## 实验一：热点前缀下的到达速度

前缀组权重为 `{35, 20, 13, 10, 8, 6, 5, 3}`，每节点缓存容量为 2 组。

| 到达间隔 | 策略 | 平均模拟 TTFT | SLO 违约率 |
| --- | --- | ---: | ---: |
| 32 ms | Random | 849.92 ms | 84.60% |
| 32 ms | Round Robin | 432.00 ms | 82.32% |
| 32 ms | Least Loaded | 184.45 ms | 52.96% |
| 32 ms | Cache SLO Adaptive | 79.37 ms | 2.32% |
| 24 ms | Random | 2134.45 ms | 96.80% |
| 24 ms | Round Robin | 2006.74 ms | 98.40% |
| 24 ms | Least Loaded | 2023.34 ms | 98.96% |
| 24 ms | Cache SLO Adaptive | 115.41 ms | 18.28% |
| 20 ms | Random | 3167.26 ms | 98.92% |
| 20 ms | Round Robin | 2948.03 ms | 99.20% |
| 20 ms | Least Loaded | 2871.07 ms | 99.20% |
| 20 ms | Cache SLO Adaptive | 193.76 ms | 45.72% |
| 16 ms | Random | 4128.74 ms | 99.20% |
| 16 ms | Round Robin | 4036.82 ms | 99.20% |
| 16 ms | Least Loaded | 4035.23 ms | 99.20% |
| 16 ms | Cache SLO Adaptive | 1734.92 ms | 99.20% |

自适应策略在这些模拟场景中平均延迟最低。请求到达速度增加时，四种策略的排队和违约情况都会恶化。16 ms 间隔下，所有策略均有 99.20% 的请求超过 SLO。

## 实验二：前缀热度

到达间隔为 32 ms，每节点缓存容量为 2 组。

| 前缀分布 | 策略 | 平均模拟 TTFT | SLO 违约率 | 平均命中比例 |
| --- | --- | ---: | ---: | ---: |
| 等概率 | Random | 1247.03 ms | 91.76% | 16.35% |
| 等概率 | Round Robin | 766.32 ms | 95.60% | 16.17% |
| 等概率 | Least Loaded | 771.29 ms | 98.60% | 15.82% |
| 等概率 | Cache SLO Adaptive | 94.09 ms | 4.16% | 52.71% |

等概率分布使用权重 `{1, 1, 1, 1, 1, 1, 1, 1}`。四种策略在每一轮使用相同的请求集合。自适应策略在此场景中仍有较高命中比例，但这些结果依赖当前的缓存、排队和 Prefill 模型。

## 实验三：缓存容量

到达间隔为 32 ms，8 组前缀等概率出现。

| 每节点容量 | 策略 | 平均模拟 TTFT | SLO 违约率 | 平均命中比例 |
| --- | --- | ---: | ---: | ---: |
| 2 组 | Least Loaded | 771.29 ms | 98.60% | 15.82% |
| 2 组 | Cache SLO Adaptive | 94.09 ms | 4.16% | 52.71% |
| 8 组 | Least Loaded | 70.97 ms | 7.16% | 62.06% |
| 8 组 | Cache SLO Adaptive | 63.35 ms | 2.24% | 65.28% |

容量增加后，节点更容易保留请求所需前缀，各策略的命中比例和延迟均有改善。Least Loaded 与自适应策略的差距明显缩小。这里的容量是模拟器中的前缀组数量，不对应具体服务器内存规格。

## 复现方式与限制

前三份原始数值文件保留在 benchmark/results 中。当前支持通过场景名切换参数，不需手工修改源代码。默认 32 ms、等概率、容量 2。16 ms 场景采用上文的偏斜权重。

```bash
build/normal/cachepilot_bench 2026 arrival_16ms
build/normal/cachepilot_bench 2026 arrival_32ms_uniform_capacity2
build/normal/cachepilot_bench 2026 arrival_32ms_uniform_capacity8
python3 benchmark/verify.py build/normal/cachepilot_bench --out build/replay
```

复核按归档显示精度比较 60 行 360 个数值，原始汇总没有每条请求的样本。随机分布实现可能因标准库不同而变化，基线使用 GCC 12 和 libstdc++。偏斜分布 32、24、20 ms 只有文档汇总。详见 REVIEW.md 第四部分。

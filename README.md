# CachePilot

C++20 多节点推理路由模拟项目。一个请求可能在繁忙节点上命中前缀缓存，也可能在空闲节点上重新计算前缀。CachePilot 用可重复的模拟比较两种选择对首字延迟（TTFT）的影响。

## 请求路径

```mermaid
flowchart TD
    HTTP["POST /v1/route"] --> Router[CachePilotRouter]
    Router --> Query[CacheQuery]
    Query --> Local[PrefixCacheIndex]
    Query --> Remote[Mooncake Conductor]
    Router --> Registry[NodeRegistry]
    Router --> Metrics[MetricsCollector]
    Router --> Scheduler[SchedulingEngine]
```

- [路由器](src/gateway/cachepilot_router.cpp) 整合节点状态、负载和缓存信息。
- [分片前缀索引](src/prefix/prefix_cache_index.cpp) 支持本地查询，也可通过 [Conductor 适配器](src/conductor/conductor_cache_query.cpp) 使用 HTTP 和 MessagePack 查询远端缓存。
- [调度引擎](src/scheduler/scheduling_engine.cpp) 支持随机、轮询、最少负载与缓存感知自适应策略。

## 历史模拟结果

固定 4 个节点，每轮 500 个请求，使用 5 组随机种子。请求到达间隔 32 ms，前缀均匀分布，每个节点缓存容量为 2 组。

| 策略 | 平均模拟 TTFT | 延迟目标违约率 |
| --- | ---: | ---: |
| 最少负载 | 771.29 ms | 98.60% |
| 缓存感知自适应 | 94.09 ms | 4.16% |

在该负载下，考虑前缀复用降低了排队和重复计算的综合成本。上述结果仅适用于该模拟场景，不能直接推算真实 GPU 集群吞吐量。

## 构建和测试

完整构建需要 CMake 3.20+、C++20、线程库、GoogleTest、Python 3.9+、pkg-config、cpp-httplib 0.11.4+、libcurl 7.84.0+ 和 nlohmann_json。详见 [CMakeLists.txt](CMakeLists.txt)。

```bash
cmake -S . -B build -DBUILD_TESTING=ON -DCACHEPILOT_BUILD_HTTP=ON
cmake --build build -j 2
ctest --test-dir build --output-on-failure
```

只验证调度和 HTTP 接口时，请确保本机 8080 端口空闲，然后执行

```bash
ctest --test-dir build -R 'SchedulingEngineTest|http_gateway_smoke' --output-on-failure
```

[调度单元测试](tests/unit/scheduling_engine_test.cpp) 覆盖无候选回退、轮询、负载选择、缓存命中、热点避让和存储层成本。[Python 接口测试](tests/integration/http_gateway_smoke.py) 自动启动和回收网关，检查 8192 与 8193 个令牌的输入边界、无健康节点和异常 JSON。

### 运行时检查

分别构建内存与未定义行为检查版本、数据竞争检查版本。检查结果以各自的 CTest 输出为准。

```bash
set -e
for mode in address-undefined thread; do
  cmake -S . -B "build-$mode" -DBUILD_TESTING=ON -DCACHEPILOT_SANITIZER="$mode"
  cmake --build "build-$mode" -j 2
  ctest --test-dir "build-$mode" --output-on-failure
done
```

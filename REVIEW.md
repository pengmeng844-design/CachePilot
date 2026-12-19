# CachePilot 深度审查与重构交付

## 1. 深度缺陷诊断

**审查基线**为用户提供的 `cachepilot_src.zip`，SHA-256 为 `87678584e1d73b7b6f7995892099e919eb83e8edb6505e53ed201738170634dc`。检查了全部 34 份文本（含隐藏文件、构建、源码、测试、文档与三份实验结果）。另一个文件是 Python 3.12 生成的 .pyc 缓存，未作为源码执行或分发。下文原行号从 1 开始，始终指压缩包中的版本。头文件路径省略 `include/cachepilot/`。原包的注释和文档只用于确认设计意图。所有实验和竞态验证均在本机隔离 Linux 客体运行，未连接用户的 ECS。

**分级标准**　P0 表示已复现的并发未定义行为，必须阻止上线。P1 覆盖错误路由、可用性、越界输入、资源失控、生命周期和重要性能问题。P2 表示性能假设、可维护性或需要业务侧配合的限制。没有把所有锁都判为死锁，也没有把理论碰撞当成线上事故。

### P0-01　索引读写无同步，TSan 实证

| 证据 | 原版位置与行为 |
|---|---|
| 写线程 | `src/prefix/prefix_cache_index.cpp:62–79`，`PrefixCacheIndex::insert` 第 77 行的 `blocks_[h]` 在插入时触发外层哈希表 rehash。原始栈为 `insert:77 → unordered_map::operator[] → _M_rehash_aux`，GCC 12 的 hashtable.h:2564 报告写 8 字节。 |
| 读线程 | 同文件 `PrefixCacheIndex::query:136–235` 第 151 行 `blocks_.find(h)` 经 `find → _M_begin` 读取同一位置的 8 字节。第 156 行还借用内部 holders，第 186 行继续查找。 |
| 根因与影响 | `prefix/prefix_cache_index.hpp:38,55–65` 对共享的嵌套容器没有同步。两个线程的操作间没有 happens-before 关系。仅给计数器加原子、预留桶或只锁写线程都无法保护读路径。并发 erase 还可能使借用的条目失效。TSan 实测的是 rehash 与 find 的冲突，未据此声称已观察到崩溃。 |
| 同类路径 | `evict:95–115` 改位、删除 holder 和块，`clear_instance:121–134` 遍历删除，内联 `indexed_block_count:38` 读取容器大小。同属风险面，未声称每条路径均产生独立 TSan 栈。 |
| 修复 | 新实现把模型和首块映射至八个分片。每条路径从根到叶在同一个 shared_mutex 下完成，查询持共享锁直至数据拷入返回值，排序在解锁后进行。写操作独占，跨片清理严格按编号升序取锁。计数单独使用 relaxed 原子，整次成功修改只提交一次差量。计数不能用于发布或借用树节点。 |
| 复验 | `StressPrefix.ConcurrentReadersWritersObserveOnlyCompletePaths` 同步四写四读，覆盖 insert、evict、clear、query 和计数，检查不会看到半条链。`WritersShareAnInstanceWithoutLosingTierBits` 让四线程操作同一实例的四个层级。 |

### P0-02　缓存开关存在数据竞争，TSan 实证

| 证据 | 原版位置与行为 |
|---|---|
| 写线程 | `gateway/cachepilot_router.hpp:50–52`，`CachePilotRouter::set_cache_index_available` 第 51 行直接写普通 bool。TSan 报告写 1 字节，内联函数栈由复现程序第 38 行调用。 |
| 读线程 | `src/gateway/cachepilot_router.cpp:71–77,97–101`，`CachePilotRouter::handle_request` 第 73 行读取同一个字节，第 75、97 行还会重新读取。TSan 的摘要直接指向第 73 行，线程入口为复现程序第 35 行。 |
| 根因与影响 | 配置被运行时修改，没有互斥或原子同步。即使把每一次读取分别改成原子，同一请求仍可能在选索引、记录降级和注入查询时用不同版本。原 HTTP 示例未主动调用 setter，风险发生在库调用者并发切换时。HTTP 局部锁也没有覆盖外部 setter。 |
| 修复 | 将构造配置固定为 const，独立 `std::atomic<bool> available_`。setter 仅 relaxed store，`route` 每个请求只 relaxed load 一次，重试复用该选择。此布尔值不发布其他数据。查询对象由独立的所有权或借用契约保证存活，不允许用关闭开关作为销毁对象的屏障。 |
| 复验 | `StressRouting.StrategyAndAvailabilityChangesDoNotLeakInflight` 同步切换开关与四种策略，四个工作线程并发路由，核验禁用缓存时分数没有命中、尝试数和在途归还。 |

两次原版 TSan 独立进程均报告 `WARNING: ThreadSanitizer: data race`，分别以 66 退出。见包内 `evidence/originalprobe.log`。驱动脚本捕获退出码以便继续第二次复现，外层脚本退出 0 不代表原版通过。原有 35 项 CTest 在常规构建可以全绿，见 `evidence/baseline.log`。原始的第一版探针把一次重注册时间设置在最新心跳之前，单独用修正时间的探针对两版重新验证了注册结果和 endpoint，结论取自 `evidence/paired.log`。

### P1　逐文件诊断、修复与可观察后果

| 编号 | 原文件、函数和行号 | 失效条件、修复及验证 |
|---|---|---|
| 01 | `src/prefix/prefix_cache_index.cpp:41–59,74–77,95–115,147–156`，root_hash、next_block_hash、insert、evict、query | 原键只有链式 64 位值，既不保存模型和块，也不核对父路径。碰撞会合并持有者或错误驱逐，后继相同块可延续错误。改为模型完整字符串加逐父节点的有序块键，哈希仅选锁。注入常数散列后检验 2048 条分支、跨模型隔离和比较上限。 |
| 02 | 同文件 `query:156–216` | 从第二块开始用已受历史约束的 dev 来判断 cpu_local，较快层一旦中断，后面的 Device 块也不能算作较慢层的覆盖。复现为首块仅 CPU、次块仅 Device，原 CPU 长度 1，新值 2。新逻辑逐层用前一长度与当前原始 mask 判断，断点后不复活同一层。 |
| 03 | 同文件 `tier_bit:21–22,insert:66–79,evict:86–117` | 枚举可由显式转换传入非法值，大移位可产生 UB。先验证 0–3。超长输入、实例名和索引增长原先无配额，分配失败还可能留下半条路径。新增请求和分片限额、反向撤销日志、非递归释放，检查容量失败后旧掩码和计数。 |
| 04 | `src/registry/node_registry.cpp:17–34,45–58,74–83`，is_expired、register_node、heartbeat、sweep_expired | 旧心跳回拨时间并可恢复不健康节点，旧注册可覆盖新状态。极端 time_point 相减或 TTL 换算会发生有符号溢出。新版本拒绝回拨，相同时间心跳幂等，新增带代次心跳和注销。按先后顺序做无符号 tick 差和整毫秒余数比较，严格大于 TTL 才过期。 |
| 05 | `src/gateway/cachepilot_router.cpp:61–68,83–101,114–135,157–165`，handle_request；`src/registry/node_registry.cpp:61–71`，set_status | 初始候选和 now 贯穿所有尝试。查询或派发期间节点可注销、加入、过期、进入排空。旧请求按 ID 写失败会覆盖同名新节点或排空状态。每轮取新候选，派发前校验代次、地址、模型、状态和 TTL，失败仅在代次及健康修订号仍相同时生效。实测原版重试 b 且替身不健康，修复版重试 c 且替身健康。 |
| 06 | `src/gateway/cachepilot_router.cpp:80–83,125–150`，handle_request、InflightGuard；`src/metrics/metrics_collector.cpp:64–81,118–123` | 1 + SIZE_MAX 回绕成零。旧 guard 按 ID 归还，删除再创建时会扣新实例的计数，成功回写还可能重建旧条目。改用倒数重试预算、独立重选预算和固定到具体指标条目的 RAII 租约。失败、异常和提前返回均释放，成功提交与扣减同锁。 |
| 07 | `gateway/cachepilot_router.hpp:21–29,58–63`，RouterConfig；`prefix/local_cache_query.hpp:9–19`；`scheduler/scheduling_engine.hpp:47–53` | 裸 CacheQuery 指针、服务引用和 span 有借用约束。原 main 的声明顺序和同步派发下的 tokens、guard 引用本身有效。新增 shared_ptr 注入并在网关使用，禁止 LocalCacheQuery 绑定临时索引。回调若异步保留请求，调用方必须单独复制 token 和目标。 |
| 08 | `src/metrics/metrics_collector.cpp:19–32,35–61,97–115`，update_node_load、record_ttft、is_stale | NaN 可穿过 clamp 和负值过滤，影响排序和打分。TTFT 写入把过期负载伪装成新鲜，epoch 又被当作未初始化。分开记录 has_load、load_updated_at、最新样本时间，拒绝非有限值，旧负载不能覆盖新值。仅 TTFT 更新后，旧版 stale=0，新版为 1。 |
| 09 | 同文件 `record_ttft:42–61,get_metrics:84–95` | 所有节点共享写锁，逐样本分配、复制、全排序和求和。改为八片定位和单条目锁、环形窗口，调度只取负载。完整快照在锁内复制、锁外增量均值和 nth_element，P95 零基下标 n−floor(n/20)−1，仅在 n>0 时求值。 |
| 10 | `src/scheduler/scheduling_engine.cpp:46–106,171–196`，evaluate_cache_slo、select | queue_depth 与 inflight 相加会回绕，get_metrics 和 is_stale 可能来自不同快照，无指标等价于完全空闲。使用饱和加法、同一负载快照和代次，LeastLoaded 优先新鲜数据，自适应将过期成本计入估计与 SLO。拒绝非有限及过大成本、非法策略。 |
| 11 | 同文件 `select:129–169,207–232`；`prefix/cache_query.hpp:12–24` | 外部提供者抛异常时无降级，重复实例取第一条，不合法累计层数可能扭曲成本。新版本校验模型、状态和输入，校验完整结果集，异常或坏结果统一无命中降级，bad_alloc 继续上抛。每请求最多查询一次，重试重新读负载。 |
| 12 | `src/http_gateway.cpp:170–172,219–250`，main 的 POST 回调；`conductor/http_transport.hpp:21–40`，post_query | 全局 router_mutex 横跨查询、网络等待、派发和响应序列化。慢请求会阻塞其余路由。未找到现有路径上确定的循环锁依赖。删掉大锁，使用有界队列及独立同步，回调和网络等待期间不持核心锁。 |
| 13 | `src/http_gateway.cpp:29–101,182–217`，parse_request、POST 回调 | JSON DOM 构造在 token 数量检查之前，ID 无界，uint64 先转 int64 再校验可把极大正值当负数。增加读体前限制、回调验证层级和重复键、单独无符号分支及 int32 上下界。 |
| 14 | 同文件 `main:109–118,127–168,174–180,221–228` | 四个模拟节点只在启动时登记，24 小时后统一失效，健康接口仍返回 ok。仅对模拟固定节点使用最大 TTL，真实节点必须接入心跳。保留 simulated 标记，配置转型先校验；进程优雅退出后检查子进程退出值。 |
| 15 | `conductor/http_transport.hpp:24–40`，post_query；`conductor/conductor_config.hpp:8–12` | 每次重建客户端、复制 payload，只有连接和读取超时，缺少完整传输预算、响应大小及 MIME 检查。改成每线程复用 libcurl 句柄，每次重置借用选项，限时、限流入字节、不跟随重定向、禁止代理转发提示词。 |
| 16 | `conductor/query_codec.hpp:14–24`，encode_query；`conductor/conductor_cache_query.hpp:24–34`，query | 构造 token vector、JSON DOM 再编码，直接调用未验证空模型、超长和零块，异常可能跨过调度器。改为校验后直接输出有界 MessagePack 数组，保留原键顺序，普通失败可降级。 |
| 17 | `conductor/response_codec.hpp:9–53`，decode_response | 原先对层级单调和上界的校验正确，但完整解码先于形状检查，未限制实例数、嵌套、ID 和重复键。改为固定深度读取器，长度先验、检查尾随字节，兼容五字段桩及七字段含 dp、rank_matches 的基线，验证逐 rank 数值与汇总。 |

### P2　性能判断、边界和残余约束

- **锁与同步。** 原 `NodeRegistry::get_healthy_candidates:98–114` 在共享锁下按值复制，锁外排序正确。新版本用透明有序表免查找临时串和二次排序，仍需扫描全部节点。原 `SchedulingEngine::set_strategy/strategy/select:26–34,129–143` 对策略、随机数、轮询游标已有短锁，且取模前判断非空。没有发现可证实的原子序错误，原核心没有显式 memory_order。新策略和 RR 票号是独立原子，随机引擎仍加锁。shared_mutex 无公平性保证，极热分片和全片清理仍应测量写等待。
- **布局与内存。** 原 `metrics/metrics_collector.hpp:17–25,57–64` 和 `scheduler/scheduling_engine.hpp:108–111` 不能单凭相邻字段认定假共享。原同一锁争用主要是真共享。新热点分片及指标条目按 64 字节对齐，计数单独对齐；不向每条候选分数盲加填充。64 是布局选择，未实测 ECS 缓存行。精确块键比仅存 64 位摘要花更多空间，逻辑数量上限不等于 RSS 硬上限。
- **哈希与代价。** 若理想独立均匀，n 个键至少一次碰撞的近似概率为 1−exp(−n(n−1)/2⁶⁵)，n=10⁶ 时约 2.71×10⁻⁸，n=10⁹ 时约 2.67%。原链不保证独立均匀。新版同一分片内按完整键有序比较，深度 B、块长 K、最大分支 F、首块实例 I 时，块查找约 O(B·K·log(F+1))，另有活跃实例查找、结果排序与复制。强制碰撞会集中锁争用，测试验证比较次数和正确性，没有声称锁吞吐恒定。清理仍为全索引扫描。物理块驱逐影响共享祖先，后续块不能跨缺口命中；需要按请求引用计数时应另加上层持有协议。
- **路由边界。** 注册表复检是本地派发许可点，之后节点仍可能离线。失败和业务侧幂等需要下游协议支持。分数只是提示，跨节点负载不是同一全局时刻。旧式仅按 ID 的指标上报和缓存事件无法推断重生代次。上线应使用唯一实例 ID，停止旧事件、清理旧索引和指标，注册新代后使用带代次接口。未实现分布式租约、远端取消或真实推理。
- **测试与文档。** 原 `tests/unit/prefix_cache_index_test.cpp:11–85`、`node_registry_test.cpp:14–89`、`metrics_collector_test.cpp:12–88`、`scheduling_engine_test.cpp:37–150` 主要为顺序调用。原 `tests/integration/cachepilot_router_test.cpp:126–166,209–324,340–398` 覆盖异常和注入查询，未覆盖阻塞查询期间替换实例。原 `http_gateway_smoke.py:44–117` 及 `conductor_gateway_smoke.py:136–191` 固定端口且仅终止进程，新版检查退出值。原 CMakeLists.txt:8–9,99–143 将 HTTP、Python 和测试依赖设为必需，现可独立关闭。原 docs/api.md:23 对自动化测试的描述已经过期。
- **模拟器。** `src/main.cpp:35–44,106–148,225–259,283–297,310–380,408–428` 的到达间隔、权重、LRU 容量写死，stoull 可接受带尾部字符的种子。新增场景参数与完整 from_chars 校验。零块长、零窗口、非正 TTL 原版已经拒绝。原百分位函数只调用 0.95、0.99，TTFT 空集合及零成功数已有分支，未发现现有固定工作负载下的除零。模拟把请求到达时的命中视为可保留至执行，未模拟排队期间被驱逐或实际 pin 的代价。

## 2. 重构后的完整核心代码

完整工程在 `CachePilot-refactored.zip` 的 `CachePilot/`，原始文件目录与 CMake target 名称保留，C++20。报告完整版在本节逐文件收录 include 和 src，第三节收录所有 GoogleTest 和 Python 集成测试，第四节收录构建及实验脚本。可直接从压缩包构建，不需要从报告手工复制。原实验结果未覆盖。

### 接口与行为变更

| 组件 | 兼容与迁移 |
|---|---|
| PrefixCacheIndex | 保留 block_size、indexed_block_count、insert、evict、query、clear_instance，新增带 PrefixIndexLimits 和可注入分片散列的构造及 query_with_stats。对象含同步状态，不再可复制或移动。空模型、空实例、短于一块时无写入，尾块忽略，错误枚举抛 invalid_argument，超配额抛 length_error。幂等插入仍返回完整块数，驱逐返回真正清除位的块数。 |
| NodeRegistry | NodeInfo 末尾新增 generation 和 revision。register_node 每次成功都是新代次，保活请用 heartbeat_if_current。另有 unregister_if_current、is_dispatchable、mark_failed_if_current。老的按 ID API 兼容，无法识别旧事件的来源。旧心跳返回 false，等时心跳不恢复已失效节点。 |
| MetricsCollector | 保留原接口和 updated_at，追加 has_load、load_updated_at。is_stale 专指负载过期。新增 get_load、update_node_load_for_generation 和 begin_dispatch。DispatchLease 可移动构造，finish 提交一次成功采样，析构自动归还，禁止同一派发再手动调用 finished。窗口 1–65536。按 ID 的老式手动配对仅适合同一生命周期。 |
| SchedulingEngine | 旧 select 两种重载仍在，新增单请求 SelectionSession。独立 select 的默认 now 在调用时取样，路由会在慢查询后重新取样。正 prompt_tokens 可以只提供部分前缀或只提供长度，0 表示按非空 tokens 推导。拒绝空 ID、总长度小于已知前缀、非正或非有限 SLO。入参候选仍由注册表负责 TTL，独立引擎只过滤状态、模型和空字段。 |
| 打分 | 负载缺失与过期同罚。LeastLoaded 先比新鲜度，再按饱和待处理数和 GPU 利用率排序，其 total_score 仅用于诊断，queue_penalty_ms 已换算为毫秒。自适应使用累计层差值计费，过期代价纳入 TTFT 和 SLO。未实现磁盘加载与重算的实际执行开关。 |
| CachePilotRouter | 两参数调用走实时钟，三参数调用固定仿真时间。若取成员函数地址须指定重载。配置新增 owned_cache_query、clock、retry_dispatch_exceptions、max_reselections、collect_decision_trace 等。默认最多 2 次重试和 8 次失效重选，硬上限分别为 31、32。attempts 只计真实回调次数，trace 还含失效选择。失败 ID 同一请求内不再投递，缓存提示在该请求内复用。路由器不可复制。 |
| 派发契约 | 新增 retryable、node_failure、ttft_valid。已成功但测量非法的请求仍成功，不采样也不重发。为兼容原测试，异常默认可重试。接入非幂等后端时将 retry_dispatch_exceptions 设为 false，不确定结果明确返回 retryable=false，配置下游按 request_id 去重。注入的 clock 必须线程安全、单调且不抛异常。 |
| Conductor | 公开函数签名基本保留，头文件内联实现移至 src/conductor，直接调用者需链接 cachepilot_conductor 并显式 include 所需头文件。新增 libcurl ≥7.84。默认连接 100 ms、整次传输 300 ms，最多 30 s，连接预算不得超过传输预算。DNS 名称要求异步解析支持，示例使用数字回环地址。请求最多 8192 tokens，响应至多 256 KiB、1024 实例、每实例至多 1024 ranks。只接收 application/msgpack，错误不返回原始响应体。 |
| HTTP | 默认 127.0.0.1:8080，可用 CACHEPILOT_HTTP_PORT 修改。保留 /health 和 /v1/route，新增成功时的 fallback_reason。只接受有 Content-Length 的未压缩 JSON，拒绝重复键、额外字段、无效标识符和嵌套对象。4 个工作线程、32 个等待位置，接受端满时施加背压。仅模拟派发。 |
| 构建 | 头文件布局和聚合字段变化，不承诺旧 ABI，使用者须全量重编。需自行检查结构化绑定、依赖隐式 include 或持有裸指针的调用方。 |

### 资源与协议选择

默认每条本地请求最多 1,048,576 tokens。每片最多 131,072 个结构块、4,194,304 个存储 token 和 262,144 个持有者记录，ID 上限 256 字节。根到叶共享父路径，索引只统计有持有者的块。计数限额用于拒绝过量插入，达到上限时未自动驱逐其他实例。上述数值是面向小机器的可调保护值，没有经过真实 ECS 的容量标定。长串相同首块仍会争抢同一片，跨片清理是慢路径。

传输端使用 [libcurl 整体超时](https://curl.se/libcurl/c/CURLOPT_TIMEOUT_MS.html) 和 [分段接收回调](https://curl.se/libcurl/c/CURLOPT_WRITEFUNCTION.html) 限制资源，遵循 [多线程信号和解析限制](https://curl.se/libcurl/c/CURLOPT_NOSIGNAL.html)。默认 300 ms 仍可能耗尽 180 ms SLO，部署时只给缓存查询分配剩余预算的一部分。当前不提供入站完整绝对截止时间和全链路取消。需要反向代理限制连接、头部大小和总时长，仅监听本地。对外提供服务前还需要认证、租户隔离和受保护的传输。

按项目记录的 [Mooncake HTTP 协议](https://github.com/kvcache-ai/Mooncake/blob/af641adc553176f97bc0864eac2e80e381505133/docs/source/api-reference/http/conductor-indexer.md#post-query) 与 [基线打包代码](https://github.com/kvcache-ai/Mooncake/blob/af641adc553176f97bc0864eac2e80e381505133/mooncake-conductor/src/kvevent/event_manager.cpp#L627-L662) 核对。不同层的最大值可能来自不同 DP rank，所以汇总分数可能偏乐观。当前只支持默认租户、基础模型和无 salt 的查询；若启用租户、LoRA、salt 或模型版本，须把这些字段加入本地索引命名空间和外部请求。未知扩展字段会安全降级，升级协议前要验证兼容性。测试通过不能替代真实 Conductor 和模型服务联调。

## 3. 极端场景 GoogleTest 压力与集成测试

沿用原 32 个 GoogleTest，增加 11 个压力用例和 12 个边界用例，另有模拟器时序和两项 HTTP 集成测试。合计 58 个 CTest。压力测试不靠 sleep 猜时序，线程使用 std::jthread 和 std::latch，会合后统一放行，断言集中在同步点或 join 后。压力用例原文见本节及 `tests/unit/stress_concurrency_test.cpp`。

| 用例组 | 验收内容 |
|---|---|
| StressPrefix | 4 写 4 读同时操作同一条路径，四层并发修改同一 ID；2048 个分支强制同哈希，比较次数按对数上界检查；1,048,576 个 token、65,536 块，与半长链比较工作量，并验证第二块失配立即退出和超限拒绝。 |
| StressRouting | 在查询阻塞时注销和加入、时钟越过 TTL、心跳恢复、成功重注册后旧派发失败、6 线程 RR 精确均分、4 线程路由与策略开关切换。 |
| StressMetrics | 6 写 2 读，先检查 6 个在途请求的同步峰值，再验证 3072 份样本、均值 3.5、P95 为 6、在途归零，读者不能看到深度与 GPU 字段撕裂。另测删除重建后旧租约不能扣减或污染新记录。 |
| boundary_test | 用独立的完整前缀参考表执行 900 轮确定性差分，对比物理块数和所有层命中；覆盖异常回滚、非法枚举、时钟极值、NaN、Inf、SIZE_MAX、查询异常、重复命中、空输入、非幂等失败与非法测量。 |
| Python 集成 | 真实本地 socket 和子进程，模拟 Conductor。验证 int32 边界、极大无符号数、数组大小、非法 JSON、五字段与七字段响应、rank 冲突、截断、尾字节、负数、超长、超时。让一个查询停在桩内，确认另一路在其释放前完成，检查进程优雅退出。 |

**两处原始竞态的独立复现**　包内 evidence 含第一次 TSan 实际使用的探针及修订时钟后的对照探针。日志中的 probe/evidence.cpp 在包内分别命名为 tsan_probe.cpp 和 comparison.cpp。第一份用于 index 和 router 并发模式，顺序行为对照使用第二份。将原 zip 解到单独目录，在其根目录执行下面的 Bash，先将变量 REVIEW 指向重构包解压出的 CachePilot 绝对路径。出错码 66 仅是原版竞态复现的预期，修复版任何非零都要处理。

```bash
set -eu
: "${REVIEW:?set REVIEW to the extracted CachePilot directory}"
mkdir -p build/probe
g++ -std=c++20 -O0 -g1 -pthread -fsanitize=thread -fno-omit-frame-pointer \
  -Iinclude "$REVIEW/evidence/tsan_probe.cpp" src/{prefix,registry,metrics,scheduler,gateway}/*.cpp \
  -o build/probe/race
for mode in index router; do
  rc=0
  TSAN_OPTIONS=halt_on_error=1:exitcode=66 build/probe/race "$mode" > "build/probe/$mode.log" 2>&1 || rc=$?
  cat "build/probe/$mode.log"
  test "$rc" -eq 66
  grep -q 'WARNING: ThreadSanitizer: data race' "build/probe/$mode.log"
done
```

TSan 需要实际走到相关交错，个别运行未命中不排除竞态。复现命令只针对原版；第四节给出重构版完整验收方式。

## 4. 构建、Sanitizer 与实验复盘

### 验证结果与证据

| 配置 | CTest | 客体测试耗时 | 源日志 |
|---|---:|---:|---|
| 常规 Debug | 58 / 58 | 19.02 s | evidence/normal.log |
| ASan + UBSan | 58 / 58 | 30.98 s | evidence/asanfinal.log |
| TSan | 58 / 58 | 45.90 s | evidence/tsan.log |

三套全部通过，0 跳过。未见 ASan、UBSan、LSan、TSan 报告。另用原版相同的两个 TSan 探针链接修复版插桩库，index 和 router 两个进程均返回 0。见 evidence/asanfinal.log 的末尾，最后两条是另行执行的 TSan 探针，不是把两种插桩链接进同一个进程。原始构建日志仅去掉终端控制符。表中秒数不含编译，不能作为 ECS 性能指标。

验证客体为本机 QEMU x86-64、2 个虚拟 CPU、1440 MiB RAM，Debian 12 用户空间、Linux 6.1、GCC 12.2、CMake 3.25.1、Ninja 1.11.1、GoogleTest 1.12.1、Python 3.11.2、cpp-httplib 0.11.4、nlohmann-json 3.11.2、libcurl 7.88.1。仅放通客体内的回环测试。没有在阿里云 ECS、GPU 或真实 Mooncake 上跑。全量表示该工程注册的 CTest 全部执行，系统提供的第三方二进制库没有重新插桩。动态检测只能覆盖本次走到的执行路径。

### 在 Linux 2C4G 复跑

先解压并进入含 CMakeLists.txt 的 CachePilot 目录。以下安装命令按 Debian 12 编写，其他 Linux 发行版请使用同等开发包。需要 GCC 12 或有等价 C++20 标准库支持的编译器、CMake ≥3.20，HTTP 测试前确保回环 8080 空闲。保留三个构建目录。建议常规编译两路，Sanitizer 单路，测试串行；构建命令耗时较长，顺序执行即可。

```bash
sudo apt-get update
sudo apt-get install -y build-essential cmake ninja-build pkg-config libgtest-dev \
  libcpp-httplib-dev nlohmann-json3-dev libcurl4-openssl-dev python3
set -eu
unset CACHEPILOT_HTTP_PORT CACHEPILOT_USE_CONDUCTOR PYTHONOPTIMIZE
export NO_PROXY=127.0.0.1,localhost
cmake -S . -B build/normal -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DCACHEPILOT_SANITIZER=none
cmake --build build/normal -j2
ctest --test-dir build/normal -j1 --output-on-failure --no-tests=error

cmake -S . -B build/asan -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DCACHEPILOT_SANITIZER=address-undefined
cmake --build build/asan -j1
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1:abort_on_error=1 \
UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
ctest --test-dir build/asan -j1 --output-on-failure --no-tests=error

cmake -S . -B build/tsan -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DCACHEPILOT_SANITIZER=thread
cmake --build build/tsan -j1
TSAN_OPTIONS=halt_on_error=1:exitcode=66 \
ctest --test-dir build/tsan -j1 --output-on-failure --no-tests=error

TSAN_OPTIONS=halt_on_error=1:exitcode=66 \
  build/tsan/stress_concurrency_test --gtest_repeat=5 --gtest_shuffle --gtest_random_seed=2026
python3 benchmark/verify.py build/normal/cachepilot_bench --out build/replay
```

`address-undefined` 会给工程目标的编译及链接同时传入 `-fsanitize=address,undefined`，`thread` 传入 `-fsanitize=thread`。两者都保留栈帧和调试行号。参见 [GCC 插桩选项](https://gcc.gnu.org/onlinedocs/gcc/Instrumentation-Options.html)。最后五轮乱序是额外压力复跑建议，未计入上面的全量 CTest 次数。若 TSan 在 main 前报地址映射或运行时错误，应记录环境并更新匹配的工具链，不能当作通过。内存紧张先减并行度，避免同机同时启动两套插桩测试。仅需核心库可以使用以下命令，此配置不包含 HTTP 及测试。

```bash
cmake -S . -B build/core -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCACHEPILOT_BUILD_HTTP=OFF -DBUILD_TESTING=OFF
cmake --build build/core -j2
```

### 三份结果的逐行复核

每份结果文件第 2–5 行标识场景，数据在第 9–12、21–24、33–36、45–48、57–60 行。按 docs/experiment.md:14–28 的口径，五个工作负载种子为 2026–2030，随机策略内部种子固定 42，每轮四个策略共享一份 500 请求的输入，全部 500 次成功。下表为五轮对应列的算术平均，单位为毫秒和百分比。P95 和 P99 是各轮分位数的均值，原始汇总文件不支持推导 2500 请求合并分位数。Hit 是 token 覆盖比例。保留三位小数以便复核，输入已按两位小数输出。

| 场景 | 策略 | 平均 TTFT | 平均 P95 | 平均 P99 | SLO 违约 % | Hit % |
|---|---|---:|---:|---:|---:|---:|
| 16 ms 偏斜 2 | random | 4128.736 | 8550.656 | 9248.256 | 99.200 | 22.996 |
| 16 ms 偏斜 2 | round_robin | 4036.820 | 7589.376 | 8425.984 | 99.200 | 23.242 |
| 16 ms 偏斜 2 | least_loaded | 4035.226 | 7454.208 | 7786.112 | 99.200 | 22.924 |
| 16 ms 偏斜 2 | cache_slo_adaptive | 1734.924 | 3116.416 | 3280.128 | 99.200 | 45.292 |
| 32 ms 均匀 2 | random | 1247.032 | 3115.264 | 3416.576 | 91.760 | 16.348 |
| 32 ms 均匀 2 | round_robin | 766.324 | 1525.760 | 1776.640 | 95.600 | 16.168 |
| 32 ms 均匀 2 | least_loaded | 771.286 | 1325.312 | 1398.528 | 98.600 | 15.822 |
| 32 ms 均匀 2 | cache_slo_adaptive | 94.092 | 173.312 | 216.320 | 4.160 | 52.710 |
| 32 ms 均匀 8 | random | 127.434 | 400.128 | 527.616 | 22.720 | 61.528 |
| 32 ms 均匀 8 | round_robin | 84.360 | 249.856 | 343.040 | 12.800 | 62.018 |
| 32 ms 均匀 8 | least_loaded | 70.966 | 221.184 | 295.936 | 7.160 | 62.056 |
| 32 ms 均匀 8 | cache_slo_adaptive | 63.350 | 163.840 | 211.712 | 2.240 | 65.276 |

**逐行复核结果**　使用交付版模拟器运行 3 × 5 轮，每轮四策略。三份文件的 60 行、360 个数值字段在原记录精度下全部相同。逐行数据见 evidence/comparison.csv，左侧六列为原值，右侧六列为复跑值。五轮均值与原文档对应表格按两位小数相符。

- **16 ms 偏斜、容量 2。** 该文件标明 skewed，权重取 docs/experiment.md:32 的 35/20/13/10/8/6/5/3。自适应较 Least Loaded 的平均 TTFT 降低约 57.01%，但四种策略违约率均为 99.20%，每轮仅 4/500 达标。自适应各轮均值从 950.44 到 2147.52 ms，单个种子不能代表稳定表现。文档同分布自适应从 32、24、20 到 16 ms 的均值依次为 79.37、115.41、193.76、1734.92 ms，对应违约率 2.32%、18.28%、45.72%、99.20%。前三个偏斜场景仅有文档汇总，未混作本次三份文件的实测。
- **32 ms 均匀、容量 2。** 自适应较 Least Loaded 从 771.286 降到 94.092 ms，降幅约 87.80%。命中提高 36.888 个百分点，违约率下降 94.44 个百分点。P95 均值 173.312 ms 低于 180，但种子 2030 达 199.68 ms，且 P99 均值 216.32 ms。不能只用均值宣布 SLO 达标。
- **32 ms 均匀、容量 8。** 同一分布增容后，自适应均值降低 32.67%，命中提高 12.566 个百分点，违约率下降 1.92 个百分点。Least Loaded 同期从 771.286 降至 70.966 ms。容量 8 下自适应只领先它约 10.73%，但违约仍少 4.92 个百分点。容量单位是每节点的前缀组，不能直接换算成 ECS 内存。16 ms 和 32 ms 的三份文件同时改变到达速度和分布，不能从跨文件差异单独识别到达速度的因果效应。

### 为什么 16 ms 下仍然排队

原 src/main.cpp:35–44,286–297,316–357 固定 2048 token，前缀 1792，每未缓存 token 0.08 ms，4 个串行模拟节点。完全未命中的服务时间是 163.84 ms，只命中热前缀则为 20.48 ms。以 H 表示平均命中比例、Δ 表示到达间隔，可由线性服务模型估算。

- 平均服务时间 S ≈ 163.84 × (1−H) ms，平均排队约为平均 TTFT−S。总工作量比 ρ ≈ S/(4Δ)。这是有限样本的负载估计，ρ<1 也不能保证每个节点均衡。
- 16 ms 自适应时到达率 62.5 请求/秒，平均服务约 89.63 ms，排队约 1645.29 ms，占 TTFT 约 94.8%，ρ≈1.40。保持相同服务时间时，四节点合计约 44.63 请求/秒。仅从平均工作量平衡看，需要 H 至少 60.94%，或约 6 个同等模拟节点，尚未含尾延迟余量。扩容会改变命中，须另做实验。
- 32 ms 均匀容量 2 时，Least Loaded 的 ρ≈1.08，自适应约 0.61。容量 8 时分别约 0.49、0.44。自适应平均排队从约 16.61 降到 6.46 ms。首次失配请求要守住 180 ms，仅余 16.16 ms 可排队，而模拟器按 25 ms 向上量化，单个量化档已超过余量。

### 按收益排序的下一轮实验

1. **先测过载治理。** 固定分布、容量和种子，按 16/20/24/32 ms 扫描到达间隔，再独立扫描节点数 4/6/8。增加有界排队、预估截止时间准入和相同前缀未完成请求合并。同时报告拒绝率、超时率、全到达请求达标率和每秒达标请求数，防止只看成功请求导致误判。
2. **校准服务时间。** 用实际待执行 token、剩余服务时间和批处理数据替换 ceil(wait/25)，核对上报 queue_depth 是否包含本地 inflight。按模型、层级和 rank 标定预填充与搬运时间。默认磁盘 0.12 ms/token 比重算 0.08 更慢，应在后端支持旁路后比较重算和加载，而不能只抬高命中分。
3. **测本机开销。** 另做 Release 负载测试，固定 CPU、并发数和提示长度，分离索引、打分、指标、网络与排队耗时。对照均匀和单片热点，采集 P50/P95/P99、分配次数、RSS、锁等待、失效重选次数和 Conductor 降级率。优先确认分片清理、长链和每请求热分配，再决定反向索引或批量查询。
4. **替换仿真假设。** 保存逐请求到达、命中、实际开始、首 token、淘汰和失败时刻，独立验证排队中驱逐、冷启动、真实后端超时和重试幂等。模拟时缓存到完成才可见，但路由同步记录模拟的未来 TTFT；当前评分未读该 TTFT，未来做在线校准前需把采样也推迟到完成事件。原结果不能证明 ECS 的真实 QPS 或重构的 CPU 加速比。

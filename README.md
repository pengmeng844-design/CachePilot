cat << 'EOF' > ~/CachePilot/README.md
# CachePilot

面向多节点大模型（LLM）推理场景的 **C++20 前缀缓存感知与 SLO 自适应路由引擎**。  
支持本地分片前缀索引、Mooncake Conductor HTTP/MessagePack 协议适配、实例代次与租约生命周期治理，并通过 **ASan + UBSan + LSan + TSan 58/58 全量验证**。

---

## 架构概览

```mermaid
flowchart LR
    Client[Client / Benchmark] -->|POST /v1/route| GW[HTTP Gateway]
    GW --> Router[CachePilotRouter]
    Router -->|1x atomic snapshot| Query[CacheQuery]
    Query --> Local[PrefixCacheIndex<br/>8-Shard shared_mutex]
    Query --> Cond[ConductorClient<br/>libcurl + MsgPack]
    Router --> Reg[NodeRegistry<br/>generation + revision]
    Router --> Met[MetricsCollector<br/>8-Shard + DispatchLease]
    Router --> Sched[SchedulingEngine<br/>Random / RR / LeastLoaded / Adaptive]
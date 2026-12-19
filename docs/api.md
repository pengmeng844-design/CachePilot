# CachePilot 本地模拟网关

默认监听 127.0.0.1:8080。使用 CACHEPILOT_HTTP_PORT 指定端口，0 表示动态分配。/health 仅反映模拟网关存活，返回 HTTP 200 和 {"status":"ok","mode":"simulated"}。该网关不会把问题发送给真实推理实例。开启 Conductor 后会把模型和 token 发送给回环地址上的索引服务。

## POST /v1/route

请求使用 application/json 和 Content-Length，正文上限 128 KiB，不接受压缩或分块传输。仅接受下列四个字段，拒绝重复字段。request_id、model_id 为非空 UTF-8 文本，最多 256 字节，不含 C0 控制字符或 DEL。tokens 为 1 到 8192 个 int32。slo_ttft_ms 可省略，默认 500，须为有限正数。

```bash
curl --noproxy '*' -sS http://127.0.0.1:8080/health
curl --noproxy '*' -sS http://127.0.0.1:8080/v1/route \
  -H 'Content-Type: application/json' \
  --data-binary '{"request_id":"demo-1","model_id":"qwen-7b","tokens":[1000,1001,1002],"slo_ttft_ms":180}'
```

200 包含 ok、request_id、selected_instance_id、selected_endpoint、attempts、fallback_used、fallback_reason 和 simulated_dispatch。Conductor 失败时如仍可选节点，返回 200 并标记 cache_query_failed。无可用节点返回 503。格式或字段错误为 400，缺少长度为 411，正文过大为 413，不支持的类型或编码为 415，路由内部异常为 500。

## 可选 Conductor

```bash
CACHEPILOT_USE_CONDUCTOR=1 CACHEPILOT_CONDUCTOR_PORT=13333 \
  CACHEPILOT_CONDUCTOR_BLOCK_SIZE=16 CACHEPILOT_CONDUCTOR_TIMEOUT_MS=300 \
  build/normal/cachepilot_http
```

仅用于默认租户、基础模型、无 salt。模拟节点是 node-0 至 node-3，模型为 qwen-7b。Conductor 返回的实例 ID 须匹配候选。自动化测试见 tests/integration 下的两个 Python 文件。

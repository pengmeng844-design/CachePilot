# CachePilot HTTP Gateway API

当前服务监听 `127.0.0.1:8080`，使用模拟节点和模拟派发。路由成功不代表真实推理服务已执行请求。

## 健康检查

请求为 `GET /health`。成功时返回 HTTP 200，响应包含 `status: ok` 和 `mode: simulated`。

## 请求路由

请求为 `POST /v1/route`，请求头为 `Content-Type: application/json`。

请求体需要提供 `request_id`、`model_id` 和 `tokens`。例如，request_id 为 `demo-1`，model_id 为 `qwen-7b`，tokens 为 `[1000, 1001, 1002]`，slo_ttft_ms 为 `180`。

`request_id` 和 `model_id` 必须是非空字符串。`tokens` 必须包含 1 到 8192 个整数。`slo_ttft_ms` 可以省略，默认是 500 ms；提供时必须是正数。

成功时返回 HTTP 200，包含选中的节点、节点地址、尝试次数、是否降级，以及 `simulated_dispatch: true`。

无效 JSON 或无效字段返回 HTTP 400。没有可用候选节点时返回 HTTP 503，并提供 `fallback_reason`。

## 已验证的请求

已手动验证健康检查、成功路由、空 tokens 返回 400、未知模型返回 503。HTTP 接口尚未加入自动化测试。
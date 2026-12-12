# GET /sml/peercheck（0.2-27 被删方闭环权威判据）

> 2026-12-12 新增。路由注册在 `src/nvhttp.cpp` 的 `^/sml/peercheck$`，实现在 `src/nvhttp/pairing.cpp` 的 `sml_peercheck_https`。

## 用途

两台 SunMoonLink 机器配对后，被删方（证书已被对方从 `named_devices` 摘除）需要一个**明确表态**的 mTLS 端点，把「对方已删除」和「对方离线 / 网络不通」区分开。

此前客户端探活走免鉴权的 `GET /serverinfo`：配对门拒绝它时 HTTP 状态仍是 200（body 为 XML `status_code="401"` 属性），客户端只看 HTTP 状态会误判 `ok`，还会把已落盘的 `revoked` 清回 false。`/sml/peercheck` 是唯一权威判据。

## 协议

- 端口：**47984**（nvhttp 客户端面，mTLS），调用方携带本机 `client.crt` / `client.key`。
- 方法：`GET`，无请求体、不需要 PIN、不返回证书指纹之外的隐私信息。
- 该路由加入 `allow_unpaired` 白名单（与 `POST /sml/pair`、`POST /sml/unpair` 同机制）：**证书已被删除时请求仍能到达 handler**，由 handler 显式表态，而不是在 TLS 门被挡成握手失败 / 通用 500。

| 情形 | HTTP 状态 | Body |
|---|---|---|
| 客户端证书在 `named_devices` 且 enabled | **200** | `{"status":true,"name":"<本机设备名>","enabled":true}` |
| 无客户端证书 / 证书不在名单（已删、已摘）/ 证书被禁用 / 握手后、handler 前被删 | **403** | XML：`<root><status>403</status><status_message>The client certificate is not in the trust list.</status_message></root>` |

鉴权身份复用现有 `identify` 回调（`client_uuid_for_cert`，按证书 PEM 字节精确匹配）注入的 `request->client_uuid`，**不另写一套证书校验**；`client_uuid` 为空的所有分支都显式写 403，不落入通用 500 / 超时路径。

## 客户端判定（主工程 `main/index.js`）

- 200 → `ok`（清 `revoked`）；
- 403（含 XML `<status>403</status>` 或门禁 XML `status_code=401/403`）→ `revoked`；
- 超时 / `ECONNREFUSED` / `ECONNRESET` / DNS 失败 → `offline`，**不动字段**；
- 老版本宿主无此路由返回 404 → `unknown`，不动字段。

`/serverinfo` 是免鉴权端点，其 200 一律只能算 `unknown`，禁止用于清 / 写 `revoked`。

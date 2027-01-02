# 桌面四季｜Nginx 网页路径、认证与缓存权限矩阵（v1.3 冻结契约）

> 对应方案：[云端环境数据直传与GCP后端方案_v1.0.md](../../00_specs/云端环境数据直传与GCP后端方案_v1.0.md) §5.2、§5.4、CR12、CR15、CR17、CR20  
> 部署模板：[deploy/nginx.conf.template](../deploy/nginx.conf.template)

## 1. 唯一执行顺序（不可颠倒）

```text
客户端 HTTPS 请求
  └─▶ ① 身份认证（Nginx Basic Auth 或 独立 Bearer Token）
        └─▶ ② 路径、HTTP 方法与设备范围检查（严禁通配映射）
              └─▶ ③ 查找允许的缓存（仅已认证成功响应、且不含敏感凭据）
                    └─▶ ④ 缓存未命中时，使用服务端内部只读身份转发 127.0.0.1:8000
```

- 浏览器传入的 `Authorization`（Basic Auth）头在转发至 FastAPI 前必须覆盖/剥离，绝不透传为上游机器凭据。
- 若未来迁移到应用 Session Cookie，在每次缓存命中前具备独立会话校验能力之前，必须关闭所有受保护响应的共享缓存。

## 2. 公网路径权限与缓存矩阵

| 公网路径 | 上游目标 | 允许方法 | 认证方式 | 限流池 | Nginx 缓存策略 |
| :--- | :--- | :---: | :--- | :---: | :--- |
| `/api/v1/env/batch` | `127.0.0.1:8000/api/v1/env/batch` | `POST` | `Bearer <INGEST_TOKEN>`（绑定 `device_id`） | `ingest_zone`（独立） | **严格禁用** |
| `/api/v1/env/since` | `127.0.0.1:8000/api/v1/env/since` | `GET` | `Bearer <READ_TOKEN>` | `machine_read_zone` | **严格禁用**（保留 `gzip`） |
| `/api/v1/env/latest` | `127.0.0.1:8000/api/v1/env/latest` | `GET` | `Bearer <READ_TOKEN>` | `machine_read_zone` | **默认禁用**（不与网页共享） |
| `/api/v1/env/summary` | `127.0.0.1:8000/api/v1/env/summary` | `GET` | `Bearer <READ_TOKEN>` | `machine_read_zone` | **默认禁用**（不与网页共享） |
| `/api/v1/env/series` | `127.0.0.1:8000/api/v1/env/series` | `GET` | `Bearer <READ_TOKEN>` | `machine_read_zone` | **默认禁用**（不与网页共享） |
| `/web-api/latest` | `127.0.0.1:8000/api/v1/env/latest` | `GET` | **Nginx Basic Auth**（上游由 Nginx 注入只读凭据） | `web_read_zone` | **默认禁用**（实时直读） |
| `/web-api/summary` | `127.0.0.1:8000/api/v1/env/summary` | `GET` | **Nginx Basic Auth**（固定映射，禁通配） | `web_read_zone` | 阶段 A **关闭**；阶段 E 压测后可启 30 s 认证缓存 |
| `/web-api/series` | `127.0.0.1:8000/api/v1/env/series` | `GET` | **Nginx Basic Auth**（固定映射，禁通配） | `web_read_zone` | 阶段 A **关闭**；阶段 E 压测后可启 30 s 认证缓存 |
| `/web-api/*`（其余任何路径） | 直接 `404` | — | **Nginx Basic Auth** | — | 禁止透传到 `batch` 或 `since` |
| `/` 及静态资源 | `/var/www/pocket-seasons` | `GET`/`HEAD` | **Nginx Basic Auth** | `web_read_zone` | HTML 可重新验证；带指纹非敏感资源可长缓存，受保护资源使用 `private` |
| `/healthz` | `127.0.0.1:8000/healthz` | `GET` | 仅本机回环开放（公网 `404`） | — | 禁用 |

## 3. 缓存键与恢复清理规则

- 启用阶段 E 网页短缓存时，显式定义 `proxy_cache_key`：
  `"$scheme|$host|web_basic_auth|$uri|$arg_device_id|$arg_range|$arg_hours|$arg_tz|$arg_bucket_sec"`
- **严禁**把原始口令、Bearer Token、Basic Auth 头或 Cookie 写入缓存键或访问日志。
- 仅缓存 `200` 响应；任何 `4xx/5xx` 或携带 `Set-Cookie` 的响应一律不缓存。
- 从旧备份恢复数据库后，执行 `rm -rf /var/cache/nginx/pocket_seasons/* && nginx -s reload` 清理结果缓存。

## 4. Cloudflare Tunnel 备选隔离规则

- 若使用 Cloudflare Tunnel，在 Nginx 新增独立回环 `server { listen 127.0.0.1:8080; ... }` 供 `cloudflared` 转发，不复用公网 80 端口的 HTTP → HTTPS 301 跳转块，防止重定向循环（CR20）。

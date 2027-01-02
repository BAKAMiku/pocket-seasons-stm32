# 桌面四季（Pocket Seasons）云端环境数据直传与 GCP 后端方案 v1.3（复审修订版）

> **文档路径**：`00_specs/云端环境数据直传与GCP后端方案_v1.0.md`（文件名沿用 v1.0 保持外部链接兼容，正文已升级至 **v1.3**）  
> **修订记录**：
> - **v1.1**：全量吸收 [首轮评审意见](云端环境数据直传与GCP后端方案_v1.0_工程与架构评审意见.md) 中的 4 项 P0、P1 可靠性要求、GCP 预算修正及阶段 0 + CR01–CR11 验收基线；
> - **v1.2**：适配后续基于 Nginx 开发云端设备网页的需求，反代统一为 Nginx + Certbot，新增 `/api/v1/env/series`、rollup 聚合表与 CR12；
> - **v1.3**：全量吸收 [v1.2 工程与架构复审意见](云端环境数据直传与GCP后端方案_v1.2_工程与架构复审意见.md) 的 3 项 P0（冲突项逐条终态与整批错误分级、SQLite `synchronous=FULL` 写入持久性、Nginx Basic Auth 与缓存唯一执行顺序）、4 项 P1（rollup 晚到重算与加权口径、查询预算与冗余索引清理、桥存活避让与 `PORT_UART` 校验、首次同步双边界与旧库交接）、出站流量修正及 CR13–CR20 验收基线。
> **基线版本**：2027-01-02 · 本地 `main`（MiniSTM32 `FW v2.9.7`、ESP32-C3 Wi-Fi 桥、PySide6/SQLite WAL Windows 伴侣）  
> **适用范围**：单台设备、外电持续供电、24×7 环境数据上云、长期保存、Windows 增量同步、Nginx 设备网页展示与 Gemini Agent 只读分析  
> **状态**：✅ 架构通过，接口待冻结 · 允许进入阶段 0 硬件可行性验证

---

## 1. 背景、目标与已定稿架构决策

### 1.1 目标与边界
1. **24×7 脱离电脑入库**：复用现有硬件接线（`PA9/PA10 ⇄ ESP32-C3`）与固定 12 字节 `0x83` 载荷；STM32 继续负责采集、屏幕、本地交互与本地缓存，ESP32-C3 负责旁路接收、校时、排队及 HTTPS 批量上传，GCP 负责持久化存储。
2. **Windows 伴侣增量同步**：保留本地 SQLite 历史库，图表（`1H/8H/24H/7D/30D`）与 CSV 仍从本地读取；后台定时按云端入库序号增量拉取。
3. **云端设备网页展示**：基于 Nginx 托管纯静态设备数据网页，支持浏览器查看实时空气质量与 `1H/8H/24H/7D/30D` 趋势曲线，与设备写入路径权限、限流严格隔离。
4. **Gemini Agent 只读共享**：GCP 小主机本地或经只读接口向 Gemini Agent 暴露实时与统计摘要，与写入路径权限隔离。
5. **不破坏现有局域网交互**：P2 系统监控（`0x05/0x07`）、P3 媒体控音（`0x06/0x81`）、P4 天气（`0x08`）、P5 行情（`0x09/0x0A`）继续走局域网 TCP `:9527`（或 USB），C3 严禁伪造 `0x01` 心跳。

### 1.2 架构决策定稿表（v1.3）

| 决策项 | v1.3 定稿方案 | 依据 |
| :--- | :--- | :--- |
| **公网接入与反代** | **自有域名 + Nginx + Certbot（Let's Encrypt 自动 HTTPS）直连**为基线，保留 **Cloudflare Tunnel**（配置独立回环监听端口，避免与公网 80 跳转冲突）作为备选 | `e2-micro` 仅 1 GB 内存，直接用 Nginx 统一承担 TLS 终结、静态网页托管、`/api/` 反向代理、分路径限流与短缓存，避免叠两层反代；在家庭宽带下实测对比直连与 Tunnel 的握手成功率、P95 耗时、C3 堆峰值与实际费用 |
| **网页托管、鉴权与缓存** | 纯静态前端（`/var/www/pocket-seasons`）由 Nginx 直接服务；单用户首版选定 **HTTPS + Nginx Basic Auth** 保护网页及 `/web-api/` 独立查询路径；阶段 A 先关闭网页短缓存，阶段 E 按压测收益启用 `/web-api/summary`、`/web-api/series` 30 秒短缓存（`/web-api/latest` 默认禁缓存） | 严禁前端 JS 硬编码 `READ_TOKEN`；先验证身份再查缓存，彻底杜绝缓存绕过认证；前端仅轮询最新值、切窗或出现新桶才更新曲线、页面隐藏暂停刷新，控制出站流量 |
| **本地入库策略** | 云端模式下**仅由 `CloudSyncWorker` 写入常规历史**，局域网 `0x83` 仅刷新实时卡片；纯局域网模式保持原行为 | 避免同一采样点因 PC 与 C3 时钟差异产生相邻重复记录 |
| **上传周期与批上限** | 默认 **60 秒**（支持配置为 **30 秒**）；积压恢复时连续分批排空；**设备单批发送上限 30 条，服务端兼容上限 60 条** | 每分钟约 12 条、每天约 1,440 次常规请求；代理请求体上限按 60 条核算；局域网仍保持每 5 秒刷新 |
| **后端代码仓库** | 在本仓库新增 **`05_cloud_backend/`** 统一维护（含后端代码、Nginx 配置模板、测试向量与后续静态前端源码） | 便于接口契约、协议样例与跨端测试同仓演进；密钥、数据库与备份文件严格加入 `.gitignore` |

---

## 2. 总体架构与双通道数据流

```mermaid
flowchart LR
    MCU["STM32\n(SCD40 + PMS5003)"] -->|"0x83 每 5 秒\n(受桥存活/PC双门禁路由)"| C3["ESP32-C3\n旁路解析 + NTP校时"]
    C3 <-->|"局域网 TCP :9527\n(PC 在线时透传)"| PC["Windows 伴侣\n(P2监控/P3控音/实时卡)"]
    C3 --> Q["SRAM 环形队列\n(单调序号 + 前缀确认)"]
    Q -->|"HTTPS POST /batch\n(证书校验 + INGEST_TOKEN)"| PROXY["Nginx + Certbot\n(TLS / 静态网页 / 隔离限流 / 短缓存)\n或 Cloudflare Tunnel 备选"]
    WEB["浏览器 (设备网页)"] -->|"HTTPS / & /web-api\n(Nginx Basic Auth)"| PROXY
    PROXY --> STATIC[("静态前端文件\n/var/www/pocket-seasons")]
    PROXY --> API["FastAPI (1 worker)\n127.0.0.1:8000"]
    API <--> DB[("GCP SQLite WAL\nenv_samples + rollup 聚合表\n自增 id + UNIQUE(dev,ts)")]
    PROXY -->|"GET /since?after_id=...\n(READ_TOKEN + gzip)"| SYNC["CloudSyncWorker"]
    SYNC -->|"单事务写样本+游标"| LOCAL[("本地 SQLite WAL\n(增量缓存)")]
    LOCAL --> PC
    DB -.->|"同机只读 / HTTP"| AGENT["Gemini Agent"]
    DB --> BACKUP["每日在线备份\n(7天同机 + 独立副本)"]
```

---

## 3. 模块一：STM32 固件改造设计（解决 P0-1）

### 3.1 现状问题与桥存活判定
现役 [main.cpp](../03_firmware/minstm32_bringup_test/src/main.cpp#L938-L970) 仅在 `g_app.online && g_activePort != nullptr` 时发 `0x83`。若仅用 `g_wifiConnected` 放开离线发送，存在两个漏洞：
1. **路由器重启/Wi-Fi 掉线时**：C3 仍有电且有内存缓存，但 `g_wifiConnected` 为假，STM32 停发导致云端白白断流；
2. **USB 伴侣在线时**：`g_activePort` 指向 USB，若只发活动端口，Serial1 上的 C3 收不到样本，云端同样断流。

**改造方案**：[C3 桥接状态](../03_firmware/esp32c3_wifi_bridge/src/main.cpp#L255)在 Wi-Fi 掉线时仍会周期通过 Serial1 发送合法 `0x0D CMD_BRIDGE_STATUS` 帧。STM32 独立维护 **桥存活状态 `g_bridgeAlive`**，与 `g_wifiConnected`、`g_app.online` 三者彻底分离，并遵守以下硬约束：
1. **严格来源与载荷校验**：[STM32 `0x0D` 状态处理](../03_firmware/minstm32_bringup_test/src/main.cpp#L303)必须严格校验来源端口为 `PORT_UART`（绝不允许 USB 端口伪造或刷新桥存活）、协议版本、载荷版本、固定 4 字节长度及连接态；合法的 Wi-Fi 离线状态帧同样刷新 `g_bridgeAlive` 时间戳，绝不更新 PC 心跳。
2. **持续下行避让与超时边界**：现役 C3 每 2 秒尝试上报 `0x0D` 且要求客户端下行静默 `≥ 120 ms`，持续 TCP 下行可能反复推迟状态帧。C3 须在完整帧边界保证周期性插入状态帧（防止无限饥饿），STM32 `g_bridgeAlive` 超时阈值须大于避让上界（建议 `8–10 s`），并在阶段 B 实测持续下行后立即切 USB 无 Serial1 漏采。

### 3.2 `0x83` 环境遥测发送路由矩阵

| 运行场景 | `0x83` 发送目标 | 约束说明 |
| :--- | :--- | :--- |
| **桥存活，PC 离线（无论 Wi-Fi 在线或离线）** | 每 5 秒向 `Serial1` 发 1 份 | 路由器重启期间 C3 仍可持续接收入队缓存 |
| **PC 经 `Serial1` 在线** | 向 `Serial1` 发 1 份 | 共用同一发送节拍，禁止双定时器重复发帧 |
| **PC 经 USB 在线且桥存活** | 向 `USB` 和 `Serial1` 各发 1 份 | 使用**同一采样快照**，避免两端数据不一致 |
| **桥离线，仅 USB 在线** | 仅向 `USB` 发 1 份 | 保留原 USB 实时遥测行为 |
| **桥和 PC 均离线** | 不发串口 | 继续采集并写入 STM32 本地 SRAM 环（遵守原 RTC 条件） |

### 3.3 协议与资源红线
- 仅当至少一个传感器通道有效且非 DEMO 时由 C3 入队；PC 端原有状态通知语义不变。
- **严禁伪造 `0x01` 心跳**；`0x88 CMD_MCU_STATUS` 与 `0x81 CMD_DEV_EVENT` 继续严格受 `g_app.online` 门禁控制。
- 本次改造须同步修订 [SSOT_机电软接口契约.md](SSOT_机电软接口契约.md) §4.2/§4.3 中 `0x83` 的发送条件；Flash/RAM 增量以阶段 0/B 实测编译报告为准。

---

## 4. 模块二：ESP32-C3 旁路解析、校时与队列上传（解决 P0-3、P1-3.1/3.2）

### 4.1 统一旁路解析（覆盖透传与丢弃双路径）
现役 [StmUplinkFilter](../03_firmware/esp32c3_wifi_bridge/src/main.cpp#L160) 仅识别 `0x89`；且在无客户端、服务未启动和 Wi-Fi 掉线时会走 [UART 丢弃路径](../03_firmware/esp32c3_wifi_bridge/src/main.cpp#L640)。
- **改造要求**：让**普通透传路径**与**丢弃路径**统一经过上行帧解析器；
- 校验帧头 `0xAA 0x55`、版本 `0x01`、长度（`0x83` 严格 `12 B`）、CRC16、`status & 0x07 != 0` 与非 DEMO 位（`!(status & 0x08)`）；
- 继续拦截消费 `0x89 CMD_WIFI_CONFIG`，其余帧（含 `0x83`）在 PC 在线时保持原样透传；
- 单元测试/回放覆盖：拆包、粘包、坏帧后重同步、仅 PM 有效。

### 4.2 校时策略与无 NTP 暂存回推
1. 连上 Wi-Fi 后通过多源 NTP（如 `ntp.aliyun.com`、`pool.ntp.org`、`time.google.com`）校时，库内统一使用 UTC Unix 秒。
2. **首次 NTP 成功前的单调时间暂存与回绕安全**：开机后若 NTP 尚未完成，将有效样本暂存同一次开机内的单调毫秒时间戳 `mono_ms` 并置 `ts_estimated = 1`；一旦获得首次有效 UTC 锚点，按**无符号 32 位差值** `anchor_utc - ((uint32_t)(anchor_mono_ms - sample_mono_ms)) / 1000` 回推时间戳再允许上传（正确处理 `millis()` 49.7 天回绕）。**跨重启绝不沿用旧锚点**。
3. **跳变与回拨检测**：监控后续 NTP 校准偏差，出现大幅跳变或时钟回拨时记录诊断计数，避免污染单调序列。

### 4.3 环形队列：单调序号 + 锁外 I/O + 连续前缀确认（核心修复 P0-3）
为防止满环覆盖时上传任务误删队尾新记录，队列条目引入单调递增的内部序号 `seq`：

```cpp
struct CloudEnvPoint {
    uint32_t seq;          // 单调递增内部序号（仅在 C3 本次运行内递增）
    uint32_t ts;           // UTC Unix 秒（未校时前为 0，回推后填充）
    uint32_t mono_ms;      // 收到 0x83 时的开机单调毫秒（用于无 NTP 回推与年龄诊断）
    uint16_t pm25;
    uint16_t pm10;
    uint16_t co2;
    int16_t  temp_x10;
    uint16_t humi_x10;
    uint8_t  status_mask;  // 复用 0x83 status 位掩码
    uint8_t  flags;        // bit0 = ts_estimated (由单调时间回推), bit1..7 = 0
};
// 实际占用以编译期 sizeof(CloudEnvPoint) 为准（约 24 B/条）
```

**并发与确认协议（冻结逐项终态，修复 v1.2 P0-1）**：
1. **短临界区复制**：上传任务持锁从队列头部复制最多 `30 条`（设备单批发送上限 30，服务端兼容上限 60）及其唯一递增序号 `[first_seq .. last_seq]`，**立即释放锁**。
2. **锁外执行网络 I/O**：在锁外完成 JSON 序列化、HTTPS POST（超时 8 s）与重试；重发必须严格保留原时间戳与内容。
3. **逐项终态校验与连续前缀清理**：
   - 服务端在批次外壳合法时**逐点校验**，不能因单条字段错误拖死整批合法点；事务持久化提交后返回细粒度回包，其中 `acked_seqs` **仅含新增或完全重复**的序号，同秒异值冲突（`same_ts_conflict`）与其他非法项统一归入 `rejected`（返回 `idx`、`seq`、`reason`，`conflicts` 为 `rejected` 的子计数）。
   - C3 收到回包后须先校验：① 所有返回序号属于当前批次；② `acked_seqs` 与 `rejected` 严格互斥；③ `rejected` 中 `idx` 与 `seq` 对应一致。**出现越界、重叠、畸形响应时整批保留不清理**。
   - 重新持锁后：跳过已被满环覆盖的旧序号（`head.seq > batch[i].seq`）；**仅弹出已明确覆盖（在 `acked_seqs` 或 `rejected` 中有终态）的连续前缀**——若某条序号结果缺失（如缺 102），最多清理到其前一条（101），绝不越过未确认序号；永久拒绝项须记录原因与丢弃计数。
   - **严禁仅凭 HTTP 200 和 `ok=true` 无条件弹出整批**；整批错误处理分级：`413` 触发拆批重发、`429` 按退避等待、`401/403` 进入长退避（如 `5 min`）并告警、5xx / 网络超时 / 解析异常等未知提交结果保留队列按指数退避（`10s → 30s → 60s → 120s`）原样重试。**重试次数**与**实际丢弃样本数**分开统计。
4. **积压排空与让出 CPU**：断网恢复后每批最多 30 条，成功即继续发下一批直至排空，每批间显式 `vTaskDelay` 让出 CPU 给单核串口透传任务。
5. **容量与堆实测阶梯**：按 24 B/条估算，360 / 720 / 1,800 条分别约占 **8.44 / 16.88 / 42.19 KiB**（实际以 `sizeof(CloudEnvPoint)` 编译结果为准）；1,800 条为空队列理论 150 分钟上限，按 30 条/批排空至少需 60 次成功请求（且需计入排空期间新增点，C3 断电会丢失未确认 SRAM 数据）。阶段 0 按阶梯实测并记录最低空闲堆、最大连续可分配块、任务栈余量、UART 溢出、控音延迟及整机峰值功耗，据此敲定最终队列容量。
6. **运行诊断统计**：实时维护 `queue_depth`、`oldest_age_sec`、`overwritten_count`、`rejected_count`、`retry_count`、`last_ok_ts` 供串口日志与调试查看。

### 4.4 证书校验与配置安全
- **禁止生产使用 `setInsecure()`**：C3 必须校验服务端证书链（内置根 CA，如 Let's Encrypt 的 **ISRG Root X1** / Cloudflare 根证书）与主机名，并预留根证书更新与 Token 轮换步骤；服务端 Nginx 须保留 **`TLSv1.2 TLSv1.3`** 以确保 C3 mbedTLS 稳定握手。
- 私密配置仍置于 `include/bridge_config.h`（已在 `.gitignore` 中排除），仅提交 `bridge_config.example.h` 模板。

---

## 5. 模块三：GCP 后端、Nginx 网页托管、数据库与长期运维（解决 P0-2、P1-3.3/3.4 及网页扩展）

### 5.1 GCP 主机选型与修正后的成本预算

依据 [Google Cloud 免费层](https://docs.cloud.google.com/free/docs/free-cloud-features) 与 [VPC 网络定价](https://cloud.google.com/vpc/network-pricing)：
- 免费层覆盖指定美国三区（`us-west1` / `us-central1` / `us-east1`）非抢占式 `e2-micro` 合计月度时长及 30 GB-month `pd-standard` 标准永久磁盘；北美 1 GB 免费出站**排除中国大陆与澳大利亚**。
- **重要修正**：在用外部 IPv4 按每小时 USD 0.005 计费（账户每月仅免费 1 小时），按 730 小时估算约 **USD 3.65/月**。

| 费用项目 | 月度估算与前提 |
| :--- | :--- |
| **VM 与系统盘** | 符合美国三区、`e2-micro`、`pd-standard` ≤ 30 GB 条件时为 **USD 0** |
| **在用外部 IPv4** | 保留 1 枚在用公网 IPv4 时约 **USD 3.65/月**（USD 0.005/h × 730 h） |
| **出站、备份与域名** | 国内出站约 USD 0.23/GiB（仅伴侣同步月出站 < 0.2 GiB；注意 Nginx 缓存命中仅减少上游查询、**仍计入回浏览器的出站流量**——若 30 s 全天轮询 20 KiB 曲线，30 天可达 ~1.65 GiB；故前端采用**仅轮询最新值、切窗或出现新桶才拉曲线、页面隐藏暂停刷新**策略，上线后按访问日志响应字节与账单分项校正预算）；异地备份与域名按实际方案另计 |
| **开发者赠金** | Google AI Pro 每月 US$10 Google Cloud 赠金在激活并套用后预计可覆盖上述费用（**净支出 USD 0 列为待核实情景**，须以实际结算账户与 SKU 抵扣为准）；**基础预算仍不计入赠金**，按约 USD 3.65/月 + 可变费用编制 |

**Google AI Pro 赠金适用性（2027-01-02 核实）**：AI Pro 每月含 US$10 Google Cloud 赠金，经 [Google Developer Program](https://developers.google.com/profile/help/benefits) 发放；官方 FAQ 称可用于 Google Cloud 与 Google Maps Platform 产品的用量，限制仅为 eligible 产品与 [Discount Exclusions](https://cloud.google.com/skus/exclusions) 排除清单（Spot/抢占式、部分专用 VM、GKE 等），不含普通 Compute Engine VM、外部 IPv4 与 VPC 出站流量；[AI Studio 官方文档](https://aistudio.google.com/docs/google-ai-plans) 亦写明赠金可用于其他 Google Cloud 服务。故本项目月费（约 USD 3.65 + 出站数美分）可被赠金全额抵扣。前提：① 赠金须先在 Developer Program Benefits 页领取并套用到单个 Cloud Billing 结算账户（勾选自动套用后后续月份自动到账），且该账户须状态正常、有有效付款方式——**赠金不能替代开户绑卡**；② 仅主订阅人个人账号可领，家庭成员不可；③ 若经 AI Studio 新建预付（Prepay）结算账户，须先预存至少 USD 5 且预付余额归零时赠金暂停抵扣，建议优先套用到已有后付费结算账户；④ 每笔赠金发放后 12 个月过期，发放日按首次领取日的每月周年。

> **预算建议**：按 **约 USD 3.65/月 + 可变费用** 做基础预算；AI Pro 订阅持续且赠金已套用期间实际净支出约 USD 0。Cloudflare Tunnel 可关闭 Web 入站端口但仍需解决 VM 出站联网；若复用已有主机，需区分整机账单与本项目增量。上线首周按 SKU 核对明细，满一个结算周期再复核，并设置 Billing 预算告警。

### 5.2 后端技术栈、Nginx 路由认证缓存与安全基线（修复 v1.2 P0-3、P1-2）
- **运行栈**：`05_cloud_backend/`，Python 3.11 + FastAPI + 单个 Uvicorn worker（仅监听 `127.0.0.1:8000`）+ SQLite WAL，由 `systemd` 守护。
- **公网入口与 Tunnel 隔离**：
  - 使用 **Nginx + Certbot（Let's Encrypt）** 替代 Caddy（仅开 80/443，不叠两层反代以节省 `e2-micro` 内存），`ssl_protocols` 保留 `TLSv1.2 TLSv1.3`。
  - 若后续改走 Cloudflare Tunnel，须为 Tunnel 配置**独立回环监听端口**（避免与公网 80 端口 HTTPS 跳转规则形成重定向循环），并分别演练直连与 Tunnel 的证书链、续期与故障切换。
- **网页认证、路由与缓存唯一执行顺序（单用户首版锁定 HTTPS + Nginx Basic Auth）**：
  - **执行顺序**：`① 验证网页身份（Basic Auth）` → `② 检查路径、HTTP 方法与设备范围` → `③ 查找允许的缓存` → `④ 未命中时使用服务端内部只读身份转发上游`。浏览器传入的 `Authorization` 头绝不透传为上游凭据；**严禁使用通配代理**把 `/web-api/` 映射到全部机器接口；若日后改用应用 Session，在每次缓存命中前具备独立会话校验能力之前，必须关闭受保护响应的共享缓存。
  - **缓存键与清理纪律**：显式配置 `proxy_cache_key` 隔离站点、授权范围、设备、窗口、时区与分桶参数，**禁止将原始口令、令牌或 Cookie 放入缓存键或日志**；错误响应与带会话信息的响应不得缓存；从旧备份恢复数据库后必须主动清理 Nginx 结果缓存。

| 公网路径 | 允许身份与方法 | Nginx 缓存策略 |
| :--- | :--- | :--- |
| `/api/v1/env/batch` | 设备写入令牌（`INGEST_TOKEN`），`POST` | 禁用 |
| `/api/v1/env/since` | Windows 只读令牌（`READ_TOKEN`），`GET` | 禁用（保留 `gzip`） |
| `/api/v1/env/latest`、`summary`、`series` | 机器只读令牌（`READ_TOKEN`），`GET` | 默认禁用，不与网页共享缓存 |
| `/web-api/latest` | 网页认证（Basic Auth），`GET` | 默认禁用，实时状态直读上游 |
| `/web-api/summary`、`/web-api/series` | 网页认证（Basic Auth），`GET`（固定映射到对应只读接口） | 阶段 A 先关闭；阶段 E 实测验证收益后对已认证成功响应缓存 30 秒 |
| 网页入口及静态资源（`/var/www/pocket-seasons`） | 网页认证（Basic Auth），`GET/HEAD` | 纯静态直出（不经 FastAPI）；HTML 可重新验证，带内容指纹的非敏感资源可长缓存，受保护资源使用 `private` |

- **限流、查询预算与单 worker 防阻塞**：
  - C3 写入路径（`/api/v1/env/batch`）与网页/查询路径拆分为独立的 `limit_req_zone`；请求体上限按服务端兼容上限 **60 条**核算；`/since` `limit ≤ 2000`，`/series` 返回点数 `≤ 1000`。
  - **首版网页仅开放 5 个固定窗口**（`1h/8h/24h/7d/30d`）；自定义区间须限制跨度、粒度及参数组合（超限拒绝或按规则自动调粗）。
  - 单 Uvicorn worker 下，为只读查询配置**独立并发上限、排队时限与执行时限**（读连接使用 `file:...?mode=ro` + `busy_timeout=5000`，重查询放入线程池），为 C3 `/batch` 保留稳定处理能力；公网严禁暴露数据库端口与局域网桥接端口，全链路日志严格脱敏。

### 5.3 数据库表结构、持久性与聚合口径（修复 P0-2、v1.2 P0-2、P1-1、P1-2）

数据库文件：`/var/lib/pocket-seasons/env_history.db`。
- **写入持久性（修复 v1.2 P0-2）**：C3 收到确认后会删除 SRAM 样本，为避免主机掉电导致已确认事务回滚，云端**写连接默认采用 `PRAGMA journal_mode=WAL; PRAGMA synchronous=FULL;`**（常规仅约每分钟 1 次短事务提交；启动时读取并记录每个写连接的实际生效值；仅在实测磁盘延迟确认瓶颈后再评估是否放宽，若改为 `NORMAL` 须显式记录主机异常掉电的可接受损失窗口）。原始行写入与待重算分钟标记在同一事务提交；磁盘满、提交失败或锁超时均严禁返回确认。

```sql
CREATE TABLE IF NOT EXISTS dataset_meta (
    key   TEXT PRIMARY KEY,
    value TEXT NOT NULL
);
-- 必存项：dataset_version（UUID/单调版本串，从旧备份恢复或重建库时必须主动更换）

CREATE TABLE IF NOT EXISTS env_samples (
    id           INTEGER PRIMARY KEY AUTOINCREMENT,
    device_id    TEXT    NOT NULL,
    ts           INTEGER NOT NULL,          -- UTC Unix 秒（C3 接收时刻近似值，用于绘图与统计）
    co2_ppm      INTEGER NULL,              -- 无效通道存 NULL，绝不补零
    temp_c       REAL    NULL,
    humi_rh      REAL    NULL,
    pm25         INTEGER NULL,
    pm10         INTEGER NULL,
    status_mask  INTEGER NOT NULL,          -- bit0=PM, bit1=CO2, bit2=TRH, bit3=DEMO
    ts_estimated INTEGER NOT NULL DEFAULT 0,-- 1=由 C3 单调时间回推估算
    received_at  INTEGER NOT NULL,          -- 服务端入库 UTC Unix 秒（诊断补传延迟）
    UNIQUE (device_id, ts)                  -- 自动创建 (device_id, ts) 唯一索引，不再重复建显式索引
);

CREATE INDEX IF NOT EXISTS idx_env_samples_dev_id ON env_samples(device_id, id);
-- 注：已移除冗余的 idx_env_samples_dev_ts（与 UNIQUE(device_id, ts) 生成的 autoindex 完全重复）

-- 阶段 A 同步建立的分钟聚合表（仅支撑 /series 曲线降采样；/summary 摘要首版按受限窗口查原始明细）
CREATE TABLE IF NOT EXISTS env_rollup_1m (
    device_id       TEXT    NOT NULL,
    bucket_ts       INTEGER NOT NULL,       -- 向下对齐整分钟 UTC Unix 秒，覆盖 [bucket_ts, bucket_ts + 60)
    co2_avg         REAL    NULL,
    co2_max         INTEGER NULL,
    temp_avg        REAL    NULL,
    humi_avg        REAL    NULL,
    pm25_avg        REAL    NULL,
    pm25_max        INTEGER NULL,
    pm10_avg        REAL    NULL,
    co2_valid_cnt   INTEGER NOT NULL DEFAULT 0,
    trh_valid_cnt   INTEGER NOT NULL DEFAULT 0,
    pm_valid_cnt    INTEGER NOT NULL DEFAULT 0,
    expected_cnt    INTEGER NOT NULL DEFAULT 12,
    PRIMARY KEY (device_id, bucket_ts)
);
```

- **时间与冲突规则**：
  - 正常写入拒绝超服务端当前时间 **+300 秒（5 分钟）** 的未来点，以及过旧的非法时间（如 `< 1700000000`）；历史补录另设受控窗口。
  - 约定已同步样本**只追加**；相同 `(device_id, ts)` 且各通道值与 `status_mask` 完全一致时记为 `duplicate`；若内容不同，**保留先入库行，将新样本归入 `rejected`（`reason="same_ts_conflict"`）并记入 `conflicts` 子计数与审计日志**，不静默覆盖。
- **聚合重算与统计口径（修复 v1.2 P1-1）**：
  - **晚到补传重算**：对每次写入事务中**实际新增行**涉及的 `(device_id, bucket_ts)` 去重，按 `env_samples` 原始行重算并覆盖对应分钟行（重复上传不得二次累加；若异步重算，须持久化待重算标记以防重启丢失）。
  - **按有效采样点加权**：多分钟二次聚合（如 15 min / 60 min 桶）必须按各通道有效点数加权，禁止直接平均分钟均值：
    ```sql
    SELECT SUM(co2_avg * co2_valid_cnt) / NULLIF(SUM(co2_valid_cnt), 0) AS co2_avg
    FROM env_rollup_1m
    WHERE device_id = ? AND bucket_ts >= ? AND bucket_ts < ?;
    ```
  - **区间与覆盖率**：所有查询统一使用**左闭右开 `[start, end)`**，输出桶按 UTC 对齐；头尾不足整分钟时查明细或明确按完整桶截断；覆盖率按请求区间生成完整应采时间格计算（**整桶缺失必须计入分母**，未结束分钟不固定按 12 点算）。
  - **首版职责拆分**：`/series` 曲线读 `env_rollup_1m`；`/summary`（含最小值、峰值时刻与国标分布）首版按受限窗口查询 `env_samples` 明细，后续按实测需要再扩展聚合表字段与峰值并列规则。
- **容量与长期保存**：每 5 秒 1 条 ≈ 17,280 条/天 ≈ 631 万条/年；按含索引每条 100–200 B 粗估约 **0.63–1.26 GB/年**（未计 WAL、聚合表、日志与备份）。初期保留原始明细，待实库运行测量后再定保留期。
- **时区与空值**：库内统一存 UTC；自然日统计按设备所在地时区（如 `Asia/Shanghai`）切分。各通道独立计算覆盖率；PM 休眠/预热/断流均存 `NULL`，仅凭现有有效位无法区分休眠与故障时，标注“原因未知”。
- **备份策略**：每日调用 SQLite 在线备份（`sqlite3.backup()`），保留 7 份同机压缩副本，并同步至**独立异地/离线位置**（仅缓存最近 30 天的 Windows 本地库不能替代全量备份；每日备份无法补回最后一次备份后已被 C3 清理的数据）。定期演练完整性校验（`PRAGMA integrity_check`）、恢复后记录数核对、`dataset_version` 轮换与 Nginx 结果缓存清理。

### 5.4 HTTP REST API 契约

#### 1) 批量写入（ESP32-C3 → GCP）
`POST /api/v1/env/batch`（Header: `Authorization: Bearer <INGEST_TOKEN>`，设备单批 `≤ 30` 条，服务端兼容 `≤ 60` 条）
```json
{
  "device_id": "pocket-seasons-01",
  "points": [
    {"seq": 101, "ts": 1767330000, "pm25": 12, "pm10": 18, "co2": 620, "temp_x10": 234, "humi_x10": 452, "st": 7, "est": 0},
    {"seq": 102, "ts": 1767330005, "pm25": 99, "pm10": 99, "co2": 999, "temp_x10": 234, "humi_x10": 452, "st": 7, "est": 0},
    {"seq": 103, "ts": 1767330010, "pm25": 12, "pm10": 18, "co2": 622, "temp_x10": 234, "humi_x10": 452, "st": 7, "est": 0},
    {"seq": 104, "ts": 1767330015, "pm25": 0,  "pm10": 0,  "co2": 0,   "temp_x10": 0,   "humi_x10": 0,   "st": 0, "est": 0}
  ]
}
```
事务持久化提交后返回（`200 OK`；示例：101 新增、102 同秒冲突、103 完全重复、104 无效状态）：
```json
{
  "ok": true,
  "inserted": 1,
  "duplicates": 1,
  "conflicts": 1,
  "acked_seqs": [101, 103],
  "rejected": [
    {"idx": 1, "seq": 102, "reason": "same_ts_conflict"},
    {"idx": 3, "seq": 104, "reason": "invalid_status"}
  ],
  "server_ts": 1767330060
}
```
- `acked_seqs` 仅含新增或完全重复的序号，`rejected` 列出所有永久拒绝项（含同秒异值冲突 `same_ts_conflict`，`conflicts` 为其子计数），两者严格互斥；C3 仅清理被 `acked_seqs ∪ rejected` 连续覆盖的前缀，缺失某条结果时绝不越过未确认序号。

#### 2) 基于入库序号的增量拉取（Windows 伴侣 → GCP）
`GET /api/v1/env/since?device_id=pocket-seasons-01&after_id=0&limit=2000`（首次同步可选 `min_ts` 与 `max_id` 锁定首轮边界；Header: `Authorization: Bearer <READ_TOKEN>`、`Accept-Encoding: gzip`；Nginx 严格禁缓存）
```json
{
  "device_id": "pocket-seasons-01",
  "dataset_version": "ds-20270102-a1b2c3",
  "snapshot_max_id": 1001,
  "points": [
    {"id": 1001, "ts": 1767330000, "co2": 620, "temp_c": 23.4, "humi_rh": 45.2, "pm25": 12, "pm10": 18, "st": 7, "est": 0}
  ],
  "next_id": 1001,
  "has_more": false,
  "server_ts": 1767330065
}
```
- 查询严格按 `WHERE device_id = ? AND id > ? ORDER BY id LIMIT ?`（首次同步带 `min_ts` 时附加 `AND id <= snapshot_max_id`），允许 `id` 不连续；始终按最后实际返回行的 `id` 翻页，**彻底杜绝晚到补传数据被永久跳过**。

#### 3) 实时与统计摘要（供网页看板 `/web-api/`、Gemini Agent 与状态监控调用）
- `GET /api/v1/env/latest?device_id=pocket-seasons-01`（网页经 `/web-api/latest`）：返回最新一条有效记录（按 `ts` 最大）、`age_sec`、`server_ts` 与 `dataset_version`。前端须基于采样时间与本地经过时间动态计算展示年龄，绝不把缓存冻结的 `age_sec` 当作当前值；对异常未来时间单独显示时钟异常。
- `GET /api/v1/env/summary?device_id=pocket-seasons-01&hours=24&tz=Asia/Shanghai`（网页经 `/web-api/summary`）：首版按受限窗口查询原始明细，返回分通道均值、极值、峰值时刻、国标分布与分通道有效覆盖率（整桶缺失计入分母）。

#### 4) 网页曲线降采样查询（供 Nginx 设备网页绘图调用，经 `/web-api/series` 映射）
`GET /api/v1/env/series?device_id=pocket-seasons-01&range=24h&tz=Asia/Shanghai`（首版固定 5 窗口 `1h|8h|24h|7d|30d`；支持 `Accept-Encoding: gzip`；阶段 E 压测后按需开启 30 s 认证缓存）
```json
{
  "device_id": "pocket-seasons-01",
  "range": "24h",
  "bucket_sec": 180,
  "points": [
    {
      "ts": 1767330000,
      "co2": 620.0,
      "temp_c": 23.4,
      "humi_rh": 45.2,
      "pm25": 12.0,
      "pm10": 18.0,
      "valid_co2": 36,
      "valid_trh": 36,
      "valid_pm": 36,
      "expected_cnt": 36
    }
  ],
  "server_ts": 1767330240
}
```
- 上例展示已完成的历史 180 s 桶 `[1767330000, 1767330180)`（`server_ts` 晚于桶末）。服务端按窗口自动选择数据源与分桶粒度（`1h` 约 5–15 s、`8h` 约 60 s、`24h` 约 180 s、`7d` 约 15 min、`30d` 约 60 min），**单次固定返回 ≤ 1,000 个绘图点**；`7d/30d` 查 `env_rollup_1m` 并按有效点数加权聚合。
- 返回每通道有效数与桶应采数，零有效通道严格返回 `null`（整桶缺失留缺口），**绝不补零**；严禁网页直接调用 `/since` 拉取全量 5 秒明细画图。

---

## 6. 模块四：Windows 桌面伴侣改造设计（解决 P0-2、P0-4、P1-3.2）

### 6.1 单写入源与游标事务持久化
- **本地同步状态表**（在 [env_store.py](../04_pc_companion/env_store.py#L156) 新增 `cloud_sync_state`）：按 `(base_url, device_id, dataset_version)` 持久化 `last_synced_id`、`initial_min_ts`、`initial_done` 与 `last_sync_ok_ts`。
- **原子提交**：`CloudSyncWorker` 每拉取一页，将本页样本写入 `env_samples` 与更新 `last_synced_id` 放在**同一个 SQLite 事务**中提交；失败则整页回滚并重试，绝不提前推进游标。
- **首次同步双边界、版本回滚与旧库交接（修复 v1.2 P1-4）**：
  - **首次同步双边界**：首次同步同时固定 `min_ts`（默认最近 30 天）与服务端首响应返回的本轮最高入库 ID `snapshot_max_id`。首次分页仅处理 `id <= snapshot_max_id` 的数据，全部翻完后单独持久化 `initial_done = 1` 与已扫描上界 `last_synced_id = snapshot_max_id`，**后续常规轮询立即取消 `min_ts` 过滤**（确保此后晚到补入的旧时间、新 ID 记录可按 `after_id` 取回）；遇空页时同样有明确完成判定，绝不凭空生成记录 ID。
  - **分页中途换版**：每页入库前先校验 `dataset_version`。若版本变化（例如云端从旧备份恢复），立即丢弃按旧游标拉取的当页数据，保留本地既有历史不清空，重置该新版本的 `last_synced_id = 0` 重新按页对账；Nginx 禁止缓存 `/since`。
  - **旧库安全交接**：首次启用云端模式前调用 SQLite 在线备份保留旧 `env_history.db`，并明确交接时间点（交接前保留本地历史，交接后由云端接管）；重叠区先输出差异清单核对原始行、冷桶（`env_buckets`）、折线图与 CSV，**禁止以固定 ±2 秒窗口直接删除近邻样本**。
- **模式切换与退回**：
  - 云端模式开启时：本地 `env_samples` 仅由 `CloudSyncWorker` 写入；局域网 `0x83` 仅刷新内存实时卡片，不写库；关闭原有 `0x0C/0x87` 自动双写（保留代码路径，后续仅对已确认缺口做受控修复）。
  - 关闭云端模式切回纯局域网模式时：完整恢复 [companion_engine.py](../04_pc_companion/companion_engine.py#L275) 的原实时入库与 `0x0C/0x87` 补传逻辑。
- **凭据与退出回收**：`READ_TOKEN` 优先使用 Windows 系统凭据管理器（如 `keyring` / DPAPI）存储，日志严格脱敏；`CloudSyncWorker` 实现确定性 `shutdown()` 回收，杜绝退出异常。

### 6.2 时效与来源分级展示（修复 P0-4）
针对 [display_state.py](../04_pc_companion/desktop_app/display_state.py#L25) 默认 15 秒过期阈值会误判 60 s 上传 + 30 s 轮询云端数据的问题，界面分别展示 **PC 局域网会话态**、**云同步是否成功** 与 **最新有效采样年龄**：

| 显示状态 | 初始判定规则（随上传/轮询周期联动） | 界面语义 |
| :--- | :--- | :--- |
| **局域网实时** | 有效局域网 `0x83` 帧距今 `≤ 15 s` | 优先展示局域网最新读数 |
| **云端正常** | 无新鲜局域网帧，云端最新有效采样年龄 `≤ 120 s` | 正常在线监测（非过期） |
| **云端延迟** | 云端可访问，最新有效采样年龄 `120 s < age ≤ 300 s` | 提示云端上报延迟 |
| **采样中断** | 云端可访问，但 `> 300 s` 无有效新样本 | 提示设备离线或采集暂停（原因待查） |
| **本地历史** | 云端请求失败且无新鲜局域网帧 | 显示最后有效采样时间与云同步错误原因 |

- **严格口径**：刚拉到历史旧补传批次**不得**刷新实时采样年龄；某单通道有效（如仅温湿度）**不得**掩盖其他通道（如 PM 预热/失效）的无效状态；旧批次不得覆盖较新的局域网实时读数。

---

## 7. 实施路线与验收基线（阶段 0 + CR01–CR20）

### 7.1 分阶段实施计划（先验证硬件高风险路径，再冻结接口）

| 阶段 | 核心工作与通过条件 |
| :--- | :--- |
| **阶段 0 · C3 硬件可行性验证** | 在实际域名搭建最小 HTTPS 测试端点；保持现役 TCP 桥运行，加入 NTP、测试 HTTPS 证书校验批量上传与 360 / 720 / 1,800 阶梯队列；留存可复核的握手、最低空闲堆、最大连续块、栈余量、控音延迟、串口错误、整机峰值功耗与积压排空记录，据此锁定最终队列容量与线路（Nginx + Certbot vs Tunnel） |
| **阶段 A · GCP 后端与 Nginx 接入（`05_cloud_backend/`）** | 优先冻结并交付三份可执行约定（**批次请求/回包测试向量**、**网页路径与权限矩阵**、**含缺采和补传的统计基准数据**）；实现 `synchronous=FULL` 写连接、自增 `id`、唯一约束（无冗余索引）、`env_rollup_1m` 晚到重算与加权聚合、逐项终态回包、`dataset_version`、`/since`、`/latest`、`/summary`、`/series`、查询并发/超时预算、gzip、在线备份恢复脚本，以及 Nginx + Certbot 分路径限流配置（阶段 A 先关闭网页短缓存）；完成全套后端单测 |
| **阶段 B · 固件改造（STM32 + C3）** | 同步修订 SSOT；STM32 拆分 `g_bridgeAlive`（严验 `PORT_UART` 与 4 B 载荷）与 `g_app.online` 路由；C3 接入双路径旁路解析、无符号差值单调时间回推、序号队列、逐项终态前缀清理与帧边界状态避让；关闭伴侣 30 分钟，待最后一批提交后云端应稳定新增约 360 条记录 |
| **阶段 C · Windows 伴侣** | 接入 `CloudSyncWorker` 单写入源、首次同步双边界、分页换版对账、旧库在线备份与差异交接、5 级时效状态、凭据安全存储与确定性退出回收；对云端已有 1 小时积压，启动后 30 秒内追平；既有 50 项与新增单测全通过 |
| **阶段 D · 长期联调与账单核对** | 先跑 24 小时，再连续运行 72 小时；核对分通道覆盖率、异常复位、堆趋势、日志与 GCP 首周/整月 SKU 账单 |
| **阶段 E · Nginx 设备网页前端（后续扩展）** | 构建纯静态实时看板与固定 5 窗口趋势页并部署至 `/var/www/pocket-seasons`（仅轮询最新值、切窗/新桶更新曲线、页面隐藏暂停刷新），接入 Nginx Basic Auth 与 `/web-api/` 固定映射；按压测收益启用 `/web-api/summary`、`/series` 30 秒认证缓存，并校验访问日志出站字节（独立交付，不阻塞阶段 A–D 上线） |

### 7.2 独立验收用例矩阵（CR01–CR20，独立于整机 PRD R01–R08）

| 编号 | 测试操作 | 通过条件 |
| :---: | :--- | :--- |
| **CR01** | 分别断 WAN 10 分钟、关闭路由器 30 分钟 | 已校时、持续供电且队列有余量时，恢复后全部有效点可逐条对账 |
| **CR02** | USB 伴侣与无线伴侣分别在线并反复切换 | 云端连续入库，Serial1 无重复帧，PC 离线后 `0x81` 控音按原约定停发 |
| **CR03** | 延迟首次 NTP 校时 10 分钟并模拟时钟回拨 | 无 1970 或异常未来（>+5 min）记录，估算点有标记，同秒冲突可追踪 |
| **CR04** | 队列满时延迟上传响应，期间继续采集 | 仅出现可核对的覆盖损失，确认流程绝不误删后续未传记录 |
| **CR05** | 服务端提交后丢弃响应，并在批次中混入重复点与非法点 | 重试不重复入库，拒绝项原因与计数明确，合法数据持续流转 |
| **CR06** | 云端插入早于当前游标时间戳的晚到记录，分页拉取期间中断 Windows | 重启后按 `after_id` 完整补齐晚到数据，事务失败绝不推进游标 |
| **CR07** | 云端从旧备份恢复并更换 `dataset_version` | 客户端识别版本变化并重新对账，本地既有历史不被清空 |
| **CR08** | 单独重启 C3，随后在 Win App 关闭云端模式 | 未上传 SRAM 损失可通过时间缺口推断识别（如需精确条数须额外持久化或外部观测）；切回局域网模式后原有实时入库与 `0x0C/0x87` 补传恢复 |
| **CR09** | 模拟仅 PM 有效、PM 预热、暂停及断流 | 各通道按有效位存 `NULL`，曲线缺口与 CSV 导出严格一致 |
| **CR10** | 依次测试正常云端轮询、同步旧批次、停止采集、阻断 API | 界面正确区分采样年龄与同步状态，旧批次不覆盖较新局域网读数 |
| **CR11** | 连续运行 72 小时并反复连接/断开伴侣 | 正常供电采集窗口内每日有效点覆盖率 **≥ 99%**，无异常复位、串口溢出或持续堆下降 |
| **CR12** | 基于 Nginx Basic Auth 先认证并预热网页与 `/web-api/`，再由无凭据客户端重复相同请求 | 未认证一律返回 `401/403`，前端源码与响应无 `READ_TOKEN`/`INGEST_TOKEN` 泄露；曲线查询返回点数 `≤ 1,000` |
| **CR13** | 同批混入新增、同秒冲突、重复、非法点，再模拟缺失某序号确认的畸形回包 | 完整回包逐项对账，缺失结果时绝不越过未确认序号，后续队列可恢复推进 |
| **CR14** | 注入提交失败、提交后断连，并在隔离环境验证主机异常重启 | 未提交不确认，重试无重复，已确认记录符合 `synchronous=FULL` 约定持久性 |
| **CR15** | 网页认证预热缓存后，无凭据/错误凭据复用相同 URL，并尝试经网页路径访问未开放接口 | 无权限时拿不到数据，网页路径无法调用 `batch` 或 `since`，机器接口不读网页缓存 |
| **CR16** | 用复审缺采样例（首分钟 12×600 ppm、次分钟 1×1,200 ppm、第三分钟整桶缺失），追加晚到点后重复提交 | 加权均值（646.15 ppm）、峰值与覆盖率（13/36 = 36.11%）与明细一致，整桶缺失保留缺口，重复请求不改统计 |
| **CR17** | 连续 15 分钟以 5 个网页客户端混合访问冷、热窗口，同时排空设备积压 | 记录负载、延迟和内存；合法写入无连带限流，设备请求不触发 8 秒超时，队列可排空 |
| **CR18** | 验证首次同步空页、旧时间新 ID、分页中途换版、旧库冷桶重叠交接 | 无跳页、无错误推进，差异可审计，历史折线与 CSV 导出一致 |
| **CR19** | 持续 TCP 下行超过桥存活阈值后立即切 USB，另做 32 位毫秒计数回绕回放 | 不因静默间隔不足导致 Serial1 漏采，USB 状态帧不刷新桥存活，估算时间连续 |
| **CR20** | 演练直连证书续期、切换 Tunnel、从旧备份恢复后复查网页与伴侣 | 主机名与证书校验持续有效，无重定向循环，无旧版本缓存残留 |

> **验收统计口径**：按设备与通道分别记录应采数、有效数、覆盖丢弃数、永久拒绝数和未确认数；故障注入时段、传感器预热与计划休眠单列并保留原始统计；**不得以总行数代替逐时间段的缺口检查**。

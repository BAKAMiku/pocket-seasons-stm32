# Pocket Seasons Cloud Backend (`05_cloud_backend/`)

> 对应方案：[云端环境数据直传与GCP后端方案_v1.0.md](../00_specs/云端环境数据直传与GCP后端方案_v1.0.md)（v1.3）

## 目录结构

- `contracts/`：三份冻结的可执行契约
  - [batch_test_vectors.json](contracts/batch_test_vectors.json)：ESP32-C3 与服务端批次逐项终态测试向量（P0-1 / CR05 / CR13）
  - [web_route_auth_matrix.md](contracts/web_route_auth_matrix.md)：Nginx 路由、Basic Auth 与缓存唯一执行顺序（P0-3 / CR12 / CR15）
  - [stats_baseline_vectors.json](contracts/stats_baseline_vectors.json)：缺采、加权均值、晚到补传与覆盖率基准数据（P1-1 / CR16）
- `app/`：FastAPI + SQLite WAL (`synchronous=FULL`) 核心后端
- `scripts/backup_sqlite.py`：在线 `sqlite3.backup()` 压缩备份与 `dataset_version` 轮换恢复工具
- `deploy/`：Nginx（Basic Auth + 分路径限流 + Tunnel 隔离回环）与 `systemd` 部署模板
- `tests/`：全套自动化验证测试（覆盖 CR05、CR06、CR07、CR09、CR13、CR14、CR16、CR18 等）

## 本地运行与测试

```powershell
# 运行全套后端与契约单元测试
python -B -m unittest discover -s 05_cloud_backend/tests -v

# 本地启动开发服务（需先配置环境变量或 .env）
$env:DB_PATH="05_cloud_backend/data/env_history.db"
$env:INGEST_TOKEN="dev-ingest-token"
$env:READ_TOKEN="dev-read-token"
python -m uvicorn app.main:create_app_from_env --factory --app-dir 05_cloud_backend --host 127.0.0.1 --port 8000 --workers 1
```

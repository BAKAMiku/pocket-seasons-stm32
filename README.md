# 桌面四季（Pocket Seasons）

**单台自用 · MiniSTM32 V3.5 · 2027-01-02**

**桌面四季（Pocket Seasons）** 是一台长期插电使用、偶尔移动的桌面环境监测设备。采用 MiniSTM32 V3.5 和 2.8 英寸触摸屏，保留复古小电视外观。

- **日常插电**　设备独立采集 CO₂、温湿度与 PM2.5/PM10。电脑离线不影响本地监测和趋势显示。
- **电脑在线**　通过 Wi-Fi 连接 Windows 伴侣，提供电脑监控、媒体控制、天气、行情与环境历史趋势等扩展功能。
- **偶尔移动**　阶段 4 目标为拔线不重启，熄屏并暂停 PM 风扇，CO₂ 与温湿度连续采集至少 30 分钟。插回后自动恢复。

**当前样机仍需插电。** SCD40、PMS5003 与 ESP32-C3 均已有实机运行记录，P6 与 Windows 伴侣已支持 CO₂/温湿度/PM2.5/PM10 监测及国标空气质量展示。电源、电池及外壳尚未定型，下一轮先测带 PM 的整机功耗和带线尺寸，再推进电源与外壳定型。

## 1. 从这里接手

| 需要确认的内容 | 维护位置 |
|---|---|
| 要做什么、怎样验收 | [产品需求 v2.1](00_specs/PRD_桌面四季.md) · 使用场景、选型边界、R01～R08 验收 |
| 哪些已验证、下一步做什么 | [项目状态](PROJECT_STATUS.md) · 实机、构建、回归、未决项及证据 |
| 如何恢复本机环境和连接 | [开发与联调环境](03_firmware/minstm32_bringup_test/STM32_ENV_STATUS.md) · 工具链、接线位置、测试、烧录及排障 |
| 引脚、电源、通信、机械接口 | [SSOT v2.1](00_specs/SSOT_机电软接口契约.md) · 已用资源、候选接口、实测追踪 |
| 如何装机、测量与记录 | [STM32 整机指导手册](桌面四季_STM32整机指导手册.md) · 第 8 节验收表 |

按上表分工维护。需求和验收以 PRD 为准，接线和协议以 SSOT 为准，实际完成情况看项目状态及其证据。历史评审、[旧版手册 PDF](output/pdf/桌面四季_STM32整机指导手册.pdf)和概念模型只供追溯。变更模块、协议或分区时先同步 PRD 与 SSOT。

## 2. 本版装机边界

- 单台 DIY，不量产。宽 × 深 × 高不超过 **120 × 65 × 100 mm**，含脚垫和固定凸起，外接插头及线缆另计。[C1 试摆](02_mechanical/compact_layout_C1/README.md)先验证 116 × 60 × 96 mm，必要时评估 65 mm 深。旧 Fusion v1.1 和 SCAD / HTML v1.2 均超限。
- 复用主板、屏幕、SCD40、PMS5003 和 C3。新增外设在安全、测量及安装合格后按单套总成本优选。免焊优先，必要时只手焊普通直插排针或导线，禁止手焊贴片和改板。保留标准接口、可拔插线束与独立托架，方便下一版缩小尺寸。
- PMS5003 已完成阶段 3 裸板接入与实机出数（待独立风道与整机回归）。阶段 4 依据[电源与电池规格](00_specs/电源模块与电池包规格需求.md)实测后选型。录音与 SD 暂缓，不改变当前 PM 接线方案。

## 3. 开发与维护约定

1. 源码描述软件行为。引脚以 V3.5 实物和测量为准，尤其是 P4 隔离及 P5 共线。实机版本核对 `0x82`，构建身份另记提交、环境和镜像哈希。
2. `_archive_esp32_pcb/` 为已废弃的 ESP32-S3 定制板归档。现役 ESP32-C3 是无线串口桥。
3. 开发支持红外遥控的游戏或交互页面前，先向用户确认竖握或横握方向及方向、动作键映射。
4. 修改固件代码并编译通过后，沿用原约定自动完成对应工作位置的烧录和复位联调，无需逐次询问。日常 Wi-Fi + ST-Link 使用 `minstm32_f103rc`，串口维护使用 `minstm32_serial`。操作前核对 P4、供电、端口与伴侣占用情况，详见[环境文档第 5 节](03_firmware/minstm32_bringup_test/STM32_ENV_STATUS.md)。仅改文档时无需烧录。

## 4. 常用入口

| 路径 | 用途 |
|---|---|
| [主控工程](03_firmware/minstm32_bringup_test/platformio.ini) · [主循环](03_firmware/minstm32_bringup_test/src/main.cpp) · [主机测试](03_firmware/minstm32_bringup_test/test_host) | PlatformIO、8 页界面、传感器、红外与双通道通信 |
| [C3 无线桥](03_firmware/esp32c3_wifi_bridge/README.md) | 2.4 GHz 局域网桥接、配置模板和可选 mTLS |
| [Windows 伴侣](04_pc_companion/README.md) · [托盘入口](04_pc_companion/launch_companion.pyw) | 设备连接、环境历史、CSV、电脑监控及反向控音 |
| [内存评审](00_specs/MiniSTM32_内存预算与扩展评审_v1.0.md) · [离线补传设计](00_specs/离线环境数据缓存与断联补传方案_v1.0.md) | 阶段 3、4 资源预算与补传设计背景 |
| [C1 坐标及测量清单](02_mechanical/compact_layout_C1/AI_HANDOFF.md) · [1:1 试摆图](output/pdf/桌面四季_C1紧凑布局_1比1试摆图.pdf) | 仅作实物试摆与干涉检查。部分结构、评审和参考资料只存在于本机，缺失时按未核对处理 |

从仓库根目录编译主控或运行伴侣测试。以下命令不会上传固件。

```powershell
python -m platformio run -d 03_firmware/minstm32_bringup_test -e minstm32_f103rc
python -B -m unittest discover -s 04_pc_companion -v
```

- **Git / GitHub 版本管理**：`origin` → `git@github.com:BAKAMiku/pocket-seasons-stm32.git`；主分支 `main`；里程碑标签 **`v2.9.1`** / **`v2.9.2`**。

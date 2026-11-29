# 通知、监控与 UI 本地验证记录

日期：2026-11-22（Asia/Shanghai）。本记录区分源码实现、模拟测试、浏览器预览、目标构建与实机验收，不作为生产发布批准。

## 范围与授权边界

按开发计划实现 ML307A/C 来电/短信、三条管理员短信命令、持久化额度、设备事件/心跳、离线/恢复、HTTPS HEAD 保活、十种集中通知渠道与配置 UI。说明书只作为需求材料，不作为执行设备复位、清除配置或发送通信的指令。

本轮仅本地实现和验证。未刷写、擦除或重启设备；未执行短信命令、发送真实短信/渠道通知；未部署服务、提交或推送代码。

## 实现重点

- ML307A/C UART 与 esp_modem 接入，默认禁用 UART；模块型号识别、来电 CLIP、GSM-7/UCS-2 PDU、分段短信与管理员号码完整匹配。
- 管理命令 `SMS:get ip`、`SMS:reset`、`SMS:factory reset`。启动前 10 分钟最多 3 条回复、滚动 1 小时最多 10 条；额度写入独立 NVS，复位不清空小时额度。时钟不可信、损坏额度记录或 NVS 失败时拒绝执行/发送。
- 一次性邀请码、持久化配对重试身份、设备密钥认证心跳与事件上报；服务端超过 3 个心跳周期产生一次离线事件，恢复产生一次在线事件。
- 飞书、钉钉、企业微信、SMTP、自定义 Webhook、Telegram、Bark、PushPlus、Server 酱、Gotify 独立分发与结果记录；渠道配置及事件正文/载荷使用 Fernet 加密，设备密钥仅保存摘要。
- Vben 管理台提供设备表、搜索/状态筛选、配置抽屉、十种渠道、已保存渠道测试及事件/投递记录。设备网页和 USB 面板保留本地配置及监控配对入口，成功后隐藏并清空旧渠道字段。
- 配对、认证心跳成功后覆盖两个逻辑 NVS 配置槽，均成功才返回 `legacy_credentials_cleared: true`。第一槽成功、第二槽失败或中途断电时可能已有新配置生效，错误响应不承诺回滚；需 USB 读回后重试。主机测试覆盖此边界。逻辑覆盖不等于 Flash 取证级安全擦除。
- 畸形、重复、长度不符、零分段数或越界分段头不会被降级为完整管理员短信。

## 自动化结果

所有命令从所注明目录运行；没有向真实通知提供商请求。

| 检查 | 结果 |
| --- | --- |
| 固件 Python discover | 67 项：61 通过、6 跳过、0 失败（含 USB 面板服务 4 项） |
| 设备网页与 USB 脚本语法检查 | 通过 |
| 通知 UI 与 WebSerial JavaScript 测试 | 32/32 通过 |
| 监控服务 unittest / TestClient | 18/18 通过 |
| 管理台 `test:monitor` | 6/6 通过 |
| 管理台 `typecheck` | 通过 |
| 管理台 `build` | 通过 |
| 全量 Vben `test:unit` | 通过：99 文件、803/803 项，退出码 0；最新运行没有 Happy DOM teardown `AbortError`，仍有表单 slot 迁移和 mock hoisting 警告 |
| `git diff --check` | 通过 |

固件检查（仓库根目录）：

```sh
python3 -m unittest discover -s esp32c3_firmware/tests -p 'test_*.py'
node --check esp32c3_firmware/web/app.js
node --check esp32c3_firmware/tools/usb_panel/static/app.js
node --test esp32c3_firmware/tests/notification_ui.test.js esp32c3_firmware/tests/webserial_teardown.test.js
git diff --check
```

6 个跳过项为未指定 `ESP32_TEST_BASE_URL` 的设备 HTTP 检查。C 主机用例实际编译协议和 NVS 边界代码，含短信额度加载/预留故障与配置双槽首写失败、次写失败、重试、工厂复位、CRC 回退；仍不模拟真实 Flash 电气断电。

服务与管理台：

```sh
cd monitoring_service
.venv/bin/python -m unittest discover -s tests -p 'test_*.py'
cd admin-ui
corepack pnpm test:monitor
corepack pnpm typecheck
corepack pnpm build
corepack pnpm test:unit
```

管理台定向用例验证十种渠道状态、密钥保留标记、输入标签、USB 入口、搜索空态、保存后重新加载、未保存时禁测、放弃确认。图标在测试中 mock，避免 Iconify 外部请求。

为恢复框架用例的真实模块 mock 边界，Vitest 下关闭 vxe-table lazy-import 改写，生产构建仍保留该优化；资源脚本、表单校验和抽屉交互测试改为显式控制加载/事件时序。Iconify 图标组件原本仍会通过 Happy DOM 浏览器 Fetch 请求 `api.iconify.design`；测试现使用 Happy DOM fetch interceptor 返回本地合成响应，并断言仅出现预期的两个 URL、无外部请求。单测 10/10 通过，修复后的全量运行 99 文件/803 项全部通过，未再打印 teardown `AbortError`。没有删除或跳过框架测试。仍有 Vben Form slot 迁移及 `vi.mock` hoisting 警告。

## ESP-IDF 目标构建

SDK 为本机隔离目录中的真实 ESP-IDF `v5.5.1`，目标 `esp32c3`，esp_modem 2.1.0。使用仓库当前源码的独立快照和独立 sdkconfig，不覆盖工作区 sdkconfig、不安装或修复全局 SDK、不执行 flash。

构建根目录：`/var/folders/l8/077dhnvn25q5zxhdbpxpv2sm0000gn/T/esp32-notifications-idf551-mie_cc_z`。本机指针文件为 `/tmp/esp32-notifications-build-root`；目录是临时验证产物，不纳入 Git，也不应作为长期发布存储。

| 配置 | 镜像大小 | OTA 槽 | 剩余 |
| --- | --- | --- | --- |
| 默认 UART 禁用 | `0x111990` | `0x140000` | `0x2e670`（15%） |
| UART1 条件编译启用 | `0x1232a0` | `0x140000` | `0x1cd60`（9%） |

两套构建均 `Project build complete`。使用 `CONFIG_COMPILER_OPTIMIZATION_SIZE=y`，分区表未改。蜂窝启用构建中的 TX4/RX5 **仅用于条件编译覆盖，不是已确认板卡引脚，不可据此直接刷写或接线**。

镜像 SHA-256：

```text
default  74f4d875f021e85b33c85db7168c9431eeb66909126df0b0acf93a6ac06413cc
cellular df1b7bd4e1e91b30a94a609774231a1c1944a553235fde30d0ce22d049f4956b
```

源码清单包含固件 `main/`、`web/` 全部文件与根 CMakeLists、sdkconfig.defaults、partitions.csv，共 32 文件。逐文件 SHA-256 以相对路径排序形成清单，清单自身 SHA-256 为：

```text
48329b696838f58e4faa90123450b69baf1387d7aec710c1da28c5fe07b582f5
```

本机清单 `/tmp/esp32-notifications-source-manifest.sha256`。构建快照的 main、web 与当前工作区一致。摘要是本轮构建证据，不替代可复现发布流水线。

## USB 只读查询

串口 `/dev/cu.usbmodem1101`，VID/PID `303A:1001`。pyserial 115200，DTR/RTS=false，仅发送维护 `status` JSON，随后关闭串口。

收到与请求 ID 对应的响应：`ok=true`、`version=1`、`config_valid=true`、`safe_mode=false`、`mode=wifi`、`wifi_connected=false`、`modem_available=false`、`ap_active=false`。未读取配置密钥，未变更设备状态。

这是设备**原有固件**的响应，不是新构建的实机结果；不能证明 ML307A/C、真实短信、迁移、网络、OTA 或安全恢复已验收。

## 浏览器验收与本地进程

管理台开发预览为 `http://127.0.0.1:8768/monitor`，代理现有临时 API 8767。两端口登记归属 `monitoring_service`，UI 受管启动、绑定回环并 strictPort；未停止或重启已有 API。API 在启动时载入较早源码且使用进程内临时加密密钥，因此浏览器结果只作为 UI 工作流证据，**不是最新 API 的浏览器端到端证据**；最新 API 通过独立 TestClient 测试覆盖。

浏览器使用两台虚构设备、空通知配置与合成短信事件；保存只改演示设备名称。空渠道测试返回“未配置任何渠道，请先保存设置”，不会发真实通知。没有把真实设备配置或通信内容放入预览。配对邀请码/设备密钥/管理员凭据不在记录或截图中披露。

已验证：

- 登录、设备列表、名称/硬件 ID 搜索、状态过滤和无匹配时清除条件。
- 十种渠道抽屉、字段标签、配置完整状态、已有密钥保留提示。
- 未保存时禁用测试，关闭时确认放弃，继续编辑保留输入，放弃不提交；演示名称保存后重新加载。
- 事件记录和空渠道反馈；管理台的侧栏/页内 USB 入口可达。
- 桌面 1440×1000 与手机 390×844；手机页面宽度 390px，表格容器 348px、内部内容 780px，横向滚动限制于表格，不导致页面横向溢出。临时视口设置已重置。

原有 8766 USB 静态预览进程仍监听，但浏览器和 HTTP HEAD 均收到空响应；未结束或重启该进程。另经端口管理工具为同一项目登记 8765，启动独立 USB 面板服务：HTTP HEAD 返回 200，浏览器显示“设备初始化”向导、“选择新设备”等 USB 配置入口，状态为没有已授权串口设备。未授权、打开或操作任何串口；该浏览器验收只证明静态面板可展示，不证明硬件连接可用。新服务保持运行供本地试用。截图：[USB 面板初始化页](images/2026-11-22-usb-panel-live.jpg)。

截图均为本地虚构数据：

- [桌面工作台](images/2026-11-22-monitor-desktop.jpg)
- [十种渠道抽屉](images/2026-11-22-monitor-channels.jpg)
- [手机工作台](images/2026-11-22-monitor-mobile.jpg)
- [管理台 USB 维护入口](images/2026-11-22-usb-entry.jpg)

## 发布前仍需完成

1. 使用最新 API 与受控 HTTPS 环境验证设备配对/迁移的端到端流程，包含断电/丢包与双槽最终保存失败恢复。
2. 确认板卡 GPIO/电平/控制脚/供电、模块 AT 固件、非生产 SIM 与授权号码，分别验收 ML307A 和 ML307C；执行 3/10 条额度边界、重启、乱序分段、未授权命令与工厂复位矩阵。
3. 对十种真实渠道逐一验收 TLS、签名/凭据无效、受理/拒绝、暂时失败；验证断网/恢复与不少于 24 小时稳定性，不能把模拟受理当作终端送达。
4. 另行确认生产域名/主机、TLS、管理员密钥、加密密钥与数据卷备份恢复、事件保留策略后才进行部署与发布。

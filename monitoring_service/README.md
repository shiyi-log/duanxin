# WiFi 转发宝监控服务

FastAPI 服务集中登记设备、接收事件和心跳、检测离线/恢复，并把事件分发到管理员配置的通知渠道。管理界面基于 Vben Admin。通知渠道由服务端集中管理；设备网页与 USB 配置面板仍是可用的本地维护入口。

## 本地运行

服务要求 Python 3.12 及 `requirements.txt` 中锁定的依赖。管理 UI 使用仓库自带 pnpm workspace。

```sh
cd monitoring_service
python3 -m venv .venv
. .venv/bin/activate
pip install -r requirements.txt
export ADMIN_TOKEN="$(python -c 'import secrets; print(secrets.token_urlsafe(48))')"
export DATA_ENCRYPTION_KEY="$(python -c 'from cryptography.fernet import Fernet; print(Fernet.generate_key().decode())')"
export DATABASE_PATH="./data/monitoring.sqlite3"
uvicorn service.main:app --host 127.0.0.1 --port 8767
```

本机 API 使用已登记端口 8767，管理 UI 使用 8768；启动前必须确认端口登记归属与监听占用，不停止未知进程。使用本机端口管理器时，通过 `portctl.py run --project "$PROJECT_ID" --ports 8767 -- .venv/bin/uvicorn service.main:app --host 127.0.0.1 --port 8767` 受管启动；`PROJECT_ID` 取本机登记信息，项目规范目录为本目录。

管理员 token 应从安全终端/密码管理器取用，不写入前端或版本库。首次运行生成的加密密钥必须持久化安全保存；已有数据库不得每次重启都重新生成密钥，否则旧数据无法解密。

管理 UI：

```sh
cd monitoring_service/admin-ui
corepack pnpm install --frozen-lockfile
corepack pnpm test:monitor
corepack pnpm typecheck
corepack pnpm build
# 开发预览（确认登记空闲后启动；Vite 绑定回环且 strictPort，不自动换端口）
corepack pnpm dev --host 127.0.0.1 --port 8768 --strictPort
```

使用端口管理器时，在服务登记目录运行 `portctl.py run --project "$PROJECT_ID" --ports 8768 -- /bin/sh -c 'cd admin-ui && exec corepack pnpm dev --host 127.0.0.1 --port 8768 --strictPort'`。

开发环境的 UI 通过同源 `/api` 访问 API。UI 与 API 配置在 `admin-ui/.env.development`；不要把生产 token 写入前端环境文件。

## 生产部署

1. 将 `monitoring_service/` 部署到受控 Linux 主机；准备指向该主机的 DNS A/AAAA 记录并允许 TCP 80/443 入站。
2. 基于 `.env.example` 在部署目录建立未纳入 Git 的 `.env`。设置 `PUBLIC_DOMAIN`、强随机 `ADMIN_TOKEN`、唯一 `DATA_ENCRYPTION_KEY` 和可选的 `OFFLINE_CHECK_SEC`。加密密钥应单独安全备份；不要在更换密钥前丢弃旧密钥或数据卷。
3. 构建静态 UI，再启动 Compose：

```sh
cd monitoring_service/admin-ui
corepack pnpm install --frozen-lockfile
corepack pnpm build
cd ..
docker compose up -d --build
```

4. 通过 `https://<PUBLIC_DOMAIN>/healthz` 检查服务健康，再用 HTTPS 根地址和管理员 token 登录。Caddy 负责证书申请与 TLS 终止；不要将 API 的 8000 端口直接暴露公网。
5. 定期备份 Compose 命名卷 `monitoring-data` 及 `DATA_ENCRYPTION_KEY`。恢复演练需确认设备密钥认证、通知凭据解密、事件读取和心跳均正常。

## 配对流程

1. 管理员登录后生成一次性邀请码，默认 10 分钟有效。
2. 在设备网页或 USB 配置面板中填写 `https://<PUBLIC_DOMAIN>` 和邀请码，然后选择接入并迁移通知。
3. 固件先保存服务地址和重试身份，再由服务端一次性登记邀请码并加密保存渠道配置。设备使用新密钥完成认证心跳后，清空旧渠道字段并依次写入两个 NVS 配置槽，只有两次保存均成功才确认清除。登记或心跳认证失败不开始清除；若最终写入中途失败或断电，可能已有一个干净新槽提交、另一个旧槽尚未覆盖，需通过 USB 读回状态后重试，不能将错误响应等同于原子回滚。逻辑覆盖不保证 Flash 取证级安全擦除。丢失登记响应时，可使用已保存身份和原邀请码安全重试。
4. 后续通过管理台修改通知渠道、心跳周期、保活 URL/周期，查看事件和各渠道投递结果。

USB 串口维护控制台与 USB 配置面板保持可用，不依赖管理服务登录；设备网页管理员认证规则也不变。

## 事件与渠道

设备事件包括来电、短信、管理员短信命令/限额结果、保活请求结果；服务端产生离线和恢复事件。超过 3 个心跳周期未收到心跳时进入离线状态，后续恢复只产生一次恢复通知。

支持飞书、钉钉、企业微信、QQ 邮箱/SMTP、自定义 HTTPS Webhook、Telegram、Bark、PushPlus、Server 酱和 Gotify。每个渠道独立记录受理结果；SMTP 之外渠道使用 HTTP 客户端，SMTP 支持 465/TLS 和 STARTTLS。手动测试仅测试已保存的服务端配置。

设备保活对已配置目标发送 HTTPS `HEAD` 请求，不使用通知凭据；设置为空即可关闭。URL 最大为 191 个 UTF-8 字节，与设备固定缓冲区一致，不接受空白、嵌入凭据、fragment 或非法端口。目标端必须允许 HEAD，且应是用户控制或明确授权的 URL。

## API 与数据保护

- `POST /api/admin/login`、`GET /api/admin/me`、`/api/admin/*`：单管理员认证和管理操作。
- `POST /api/admin/enrollments`：创建限时的一次性配对码。
- `POST /api/enroll`：配对和旧渠道迁移；`POST /api/device/heartbeat` 与 `POST /api/device/events` 要求 `X-Device-ID`、`X-Device-Key`。
- `GET /healthz`：健康检查。
- SQLite 中设备密钥只存 SHA-256 摘要；渠道配置、事件正文和事件载荷使用 Fernet 加密。事件读取由管理 API 解密，兼容已有明文事件。

服务默认只有一个管理员 bearer token，没有多租户、角色或审计用户。事件目前没有自动过期清理；生产部署应限制管理员访问并制定数据库保留/清理策略。保留并轮换密钥时应通过停机维护与备份恢复流程完成，不能直接替换加密密钥。

新登记设备在第一次认证心跳到达前显示为“等待心跳”，不会提前显示在线。离线检测只扫描已成功心跳且当前在线的设备。

## 验证

```sh
cd monitoring_service
.venv/bin/python -m unittest discover -s tests -p 'test_*.py'
cd admin-ui
corepack pnpm test:monitor
corepack pnpm typecheck
corepack pnpm build
# 保留全部引入的框架用例
corepack pnpm test:unit
```

2026-11-22：服务端 18/18、业务 UI 6/6、类型检查和 production build 通过。Vben 全量工作区套件 99 个文件、803/803 项通过，未删除或屏蔽框架用例。Iconify 测试请求已通过 Happy DOM fetch interceptor 限制为本地 fixture；最新全量运行未复现 teardown `AbortError`。仍有 Form slot 迁移和 `vi.mock` hoisting 警告，详情见验证记录。

浏览器在桌面 1440×1000 和手机 390×844 验证设备搜索/过滤、十种渠道抽屉、保存/放弃保护、空渠道反馈及管理台 USB 导航。预览使用纯虚构设备、空渠道和既有本地临时 API（未重启，不是最新服务端代码）；最新服务端通过上面的 TestClient 套件验证。没有真实通知发送。原有 8766 USB 面板进程返回空响应，未结束或重启；另登记并启动 8765 面板预览，HTTP 200 且浏览器显示初始化向导，未授权或操作串口设备。管理台 USB 入口正常，面板脚本与实体 USB 只读查询另有验证。截图和边界见 [`../docs/verification/2026-11-22-notifications.md`](../docs/verification/2026-11-22-notifications.md)。

自动化测试使用内存模拟器和临时数据库，不会连接真实通知服务。真实通道、TLS/DNS、Compose 主机备份恢复与 ML307A/C 硬件仍需按仓库根目录 `DEVELOPMENT_PLAN.md` 单独验收。

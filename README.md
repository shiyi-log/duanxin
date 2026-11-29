# ESP32-C3 WiFi 转发宝固件

本仓库包含一套面向 ESP32-C3 的 ESP-IDF 固件重写工程，目标版本为 ESP-IDF `v5.5.1`。源码位于 [`esp32c3_firmware/`](./esp32c3_firmware/)，请将设备 Flash 备份、本机密钥及本次生成的构建产物保存在仓库外。

## 功能概览

- 上电先开放免网页管理员密码的实体 USB 维护，再启动网络；网络就绪后可用网页管理，USB 串口继续作为独立备用入口。
- NVS 双槽配置存储，带版本和 CRC 校验；启动时不会自动擦除 NVS。
- 启动故障保护、配网热点恢复、双 OTA 应用分区及启动回滚。
- AP+STA 网络、固件内嵌配置页面、配置导入导出和认证 OTA。
- 可选接入 ML307A/C：来电与短信事件、管理员短信命令、短信发送限额、4G/MIX 数据连接；UART 默认禁用，必须先确认板卡引脚、控制脚、电平和波特率。
- 统一监控服务集中管理飞书、钉钉、企业微信、QQ 邮箱/SMTP、自定义 Webhook、Telegram、Bark、PushPlus、Server 酱和 Gotify，并提供心跳离线/恢复告警、事件记录及 HTTPS 流量保活配置。
- 设备网页与实体 USB 串口/USB 配置面板均保留；接入时将渠道配置加密迁移到监控服务，服务端登记和设备密钥心跳验证成功后清理设备旧凭据，双槽 NVS 提交全部成功才返回清除确认；最终存储失败需通过 USB 读回状态，不能假定已原子回滚。

## 快速构建

安装 ESP-IDF `v5.5.1` 后，在 ESP-IDF PowerShell 中从仓库根目录执行：

```powershell
cd .\esp32c3_firmware
idf.py set-target esp32c3
idf.py menuconfig
idf.py build
```

部署前建议在 `menuconfig` 的 **WiFi Forwarder** 菜单设置配置 AP 密码（至少 8 个字符）和 Web 管理员密码（至少 8 个字符）。请勿将真实凭据提交到仓库或写入共享日志。

## 技术文档

完整的环境准备、构建验证、维护协议、分区表和恢复说明见 [`esp32c3_firmware/README.md`](./esp32c3_firmware/README.md)。
监控服务部署与 API 说明见 [`monitoring_service/README.md`](./monitoring_service/README.md)，开发阶段及 ML307A/C 实机验收计划见 [`DEVELOPMENT_PLAN.md`](./DEVELOPMENT_PLAN.md)。

## 本地验证状态（2026-11-22）

- 固件 Python 检查：67 项，61 通过、6 项设备 HTTP 测试因未设置目标地址而跳过；设备网页/USB 面板 JavaScript 测试 32/32 通过。
- 监控服务 18/18 通过；管理台业务测试 6/6、类型检查和 production build 通过。
- ESP-IDF `v5.5.1` 的默认配置和蜂窝启用配置均完整构建成功，均未改变 `0x140000` OTA 槽布局。
- 管理台桌面/手机浏览器验收完成；实体 USB 仅查询到旧固件状态，未刷写新固件。
- Vben 全量工作区测试 803/803 通过；Iconify 测试请求由 Happy DOM 拦截器返回本地 fixture，当前未复现 teardown `AbortError`；仍有表单 slot 迁移和 mock hoisting 警告。
- USB 面板使用登记的 8765 端口完成 HTTP 与浏览器展示验收；原有 8766 空响应进程保持不动。

详细命令、构建摘要、截图及剩余验收边界见 [`docs/verification/2026-11-22-notifications.md`](./docs/verification/2026-11-22-notifications.md)。本次仅本地实现与验证，未发送真实短信/通知、未生产部署。

## 安全边界

原固件配置不会自动迁移，刷入新固件后需重新录入 Wi-Fi、手机号及业务配置。配对迁移旧通知渠道前后均需确认服务端已成功接收凭据。原始整片 Flash 镜像可能包含设备数据，应仅在本地私下保管。主机编译和模拟测试不能替代 USB 控制台、实体设备 AP、ML307A/C、OTA 回滚和 ROM 下载恢复验收。

## 使用与法律合规

使用者必须遵守设备所在地、部署地及通信服务适用的法律法规。严禁将本项目源码、固件或衍生工具用于任何违法活动，包括未经授权访问或控制设备、网络及第三方系统，非法截取或披露通信内容和个人信息，发送诈骗、骚扰或垃圾信息，或干扰他人通信与公共服务。仅可在自有设备或已获得明确授权的设备和网络上进行测试；使用者须自行确认授权范围并对部署和使用行为负责。本项目不授予访问任何设备、网络或通信数据的权限。

本节是项目合规政策提醒，不是法律意见，也不保证在所有司法辖区自动构成可执行的合同条款。仓库目前未附单独的软件许可证；GitHub 服务条款允许用户在平台内查看和 fork 公开仓库，但仓库尚未明确授予平台外的常规复用、修改和再分发许可。详情见 [GitHub 许可证说明](https://docs.github.com/en/repositories/managing-your-repositorys-settings-and-features/customizing-your-repository/licensing-a-repository)。按用途限制合法使用也可能与 [OSI 开源定义](https://opensource.org/osd) 不兼容；如需正式许可条款，应先确定许可证并进行法律审阅。

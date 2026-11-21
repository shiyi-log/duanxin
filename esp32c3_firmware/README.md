# ESP32-C3 WiFi 转发宝固件技术说明

本目录是基于 ESP-IDF 的独立固件工程。目标芯片为 ESP32-C3，目标 ESP-IDF 版本为 `v5.5.1`。原始固件配置不会自动迁移到新固件。

## 启动和维护

- 每次重启先开启实体 USB 维护控制台，随后尝试启动网络。通过数据线直接连接设备时，不需要输入网页管理员密码。
- 首次启动没有有效配置时，直接开启 `SMS-Forwarder-AP`。手机或电脑连上后，访问 `http://192.168.4.1/` 配置主 Wi-Fi、配网 AP 密码和网页管理员密码。保存后重启，网络设置生效。
- 已配置的设备正常启动时先连主 Wi-Fi，获得 IP 后从局域网打开设备网页。启动后约 10 秒仍未连通时开启配网热点；连接成功后关闭热点。运行中失去上游 Wi-Fi 时，会尝试重连并开启 `ESP32-AP-xxxxxx`。
- 连续启动失败时，进入安全模式并保留恢复热点。配置仍有效时，需使用现有管理员密码管理。网页资源内嵌在应用镜像里，随应用一起更新；系统不需要单独的 SPIFFS 镜像来提供配置页面。
- 配置使用带版本和 CRC 的 NVS 双槽保存，启动不会自动擦除 NVS。认证 OTA 写入备用应用分区，新版本启动后通过健康检查才确认。
- ML307A UART 默认关闭，短信/来电事件尚未接入。PushPlus、Gotify 和 Telegram 支持通过管理页面或 USB 面板发送测试通知；当前尚未验证开发板 UART 引脚、控制引脚和波特率。

网页服务启动且配网热点或上游 Wi-Fi 可用后，可以通过网页管理；应用 USB 控制台仍可使用。网络启动失败或运行中断线时，可直接用 USB 排查或修复配置。芯片的 ROM USB 下载模式独立于应用维护控制台。

## 安全配置

原固件的 Wi-Fi、手机号和业务配置不会自动迁移。未初始化时，只允许来自设备 AP 子网的客户端在设备的 AP 地址读取已脱敏的配置、扫描 Wi-Fi、编辑和保存配置；初始化后，网页管理操作需使用管理员密码；实体 USB 维护不受该网页验证限制。

配网 AP 密码应为 8–63 个字符，网页管理员密码至少 8 个字符。可在本地 `idf.py menuconfig` 的 **WiFi Forwarder** 菜单设定部署时使用的初始密钥。如果没有设置初始 AP 密码，首次配网热点会开放，请在受控环境下立即完成初始化并设置不同的 AP 和管理员密码。不要提交含真实凭据的 `sdkconfig`、构建产物和日志。

## 使用与法律合规

使用者必须遵守设备所在地、部署地及通信服务适用的法律法规。严禁将本项目源码、固件或衍生工具用于任何违法活动，包括未经授权访问或控制设备、网络及第三方系统，非法截取或披露通信内容和个人信息，发送诈骗、骚扰或垃圾信息，或干扰他人通信与公共服务。仅可在自有设备或已获得明确授权的设备和网络上进行测试；使用者须自行确认授权范围并对部署和使用行为负责。本项目不授予访问任何设备、网络或通信数据的权限。

本节是项目合规政策提醒，不是法律意见，也不保证在所有司法辖区自动构成可执行的合同条款。仓库目前未附单独的软件许可证；公开托管不等于已明确授予代码复用、修改和再分发权利。按用途限制合法使用也可能与 [OSI 开源定义](https://opensource.org/osd) 不兼容；如需正式许可条款，应先确定许可证并进行法律审阅。

## 环境与构建

使用 ESP-IDF `v5.5.1`。如果通过 ESP-IDF Installation Manager 安装在默认目录，可在 ESP-IDF PowerShell 中加载生成的环境配置脚本：

```powershell
. 'C:\Espressif\tools\Microsoft.v5.5.1.PowerShell_profile.ps1'
```

若安装位置不同，请调整脚本路径。完成环境加载后，从仓库根目录执行：

```powershell
cd .\esp32c3_firmware
idf.py set-target esp32c3
idf.py menuconfig
idf.py build
```

执行 `idf.py build` 后，检查生成的分区表以及应用镜像是否小于单个 `0x140000` 字节的应用槽。以下本地检查不需要连接板子。

## 本地检查

在固件目录运行：

```sh
python3 -m unittest discover -s tests -p 'test_*.py'
node --check web/app.js
```

未设置 `ESP32_TEST_BASE_URL` 时，涉及设备的 HTTP 测试会跳过。要验证初始化及已配置设备的恢复流程，可在本机临时目录安装 Playwright，并运行回环地址上的模拟设备测试：

```sh
pw_tmp=$(mktemp -d)
npm install --prefix "$pw_tmp" playwright
"$pw_tmp/node_modules/.bin/playwright" install chromium
ESP32_PLAYWRIGHT_MODULE="$pw_tmp/node_modules/playwright" node --test tests/network_web_smoke.test.cjs
```

只预览网页时可使用 `python3 -m http.server 8765 --bind 127.0.0.1 --directory web` 从本机打开 `http://127.0.0.1:8765/`。编译和本地测试不能证明实体设备的 USB 控制台、热点、Wi-Fi 重连和 OTA 回滚已经可用。

## 实体 USB 维护

用数据线连接设备，在串口终端以 `115200` 打开 USB 串口。可查询状态、管理配置或请求重启，无需输入网页管理员密码。这是本地维护权限，应限制不受信任人员接触设备。网页可用时串口也可以继续使用；此入口与底层 USB 烧录相互独立。串口里输入 `help` 查看命令。

也可在本目录运行 `python3 tools/usb_panel/serve.py --port 0`，用 Chrome 或 Edge 打开终端打印的本机地址，再选择 USB 串口。

## 网页维护接口

设备通过 `POST /api/maintenance` 接收 JSON 请求，例如 `{"v":1,"id":"1","op":"status"}`；响应回传请求的 `id`。支持查询状态和日志、扫描 Wi-Fi、修改或导入导出配置、发送测试通知、检查或回滚 OTA 和重启。上传应用镜像使用管理员认证的 `POST /api/ota`。

通知配置保存后，可以发送一次手动测试消息。网络管理页仍需管理员密码，USB 面板通过实体串口维护入口执行且不额外要求网页管理员密码：

```json
{"v":1,"id":"notify-1","op":"notify.test","title":"设备测试","body":"来自 ESP32-C3 的测试通知"}
```

标题和正文可省略，固件会使用默认测试内容。当前 `notify.test` 会尝试已配置的 PushPlus、Gotify 和 Telegram 通道，并返回通道名称、成功数、HTTP 状态及不含密钥的错误信息；即使所有通道发送失败，也会返回逐通道结果供界面展示。Token 不会进入应用日志或响应。HTTPS 使用 ESP-IDF certificate bundle 校验证书链和签名；当前未启用证书有效期日期校验。若后续启用 `CONFIG_MBEDTLS_HAVE_TIME_DATE`，必须先在联网后完成 SNTP 时间同步，再发送 HTTPS 请求。短信、来电及心跳等业务事件尚未自动触发通知。

日后需要验证实体设备时，可以从已连接设备配网热点的电脑设置 `ESP32_TEST_BASE_URL=http://192.168.4.1`，再运行 `python3 -m unittest discover -s tests -p 'test_live_device_http.py'`。这组测试检查页面资源、状态和配置脱敏、扫描及未授权拒绝；不会保存配置、重启设备或烧录。

## 分区布局

分区定义见 [`partitions.csv`](./partitions.csv)：

| 分区 | 偏移 | 大小 | 用途 |
| --- | ---: | ---: | --- |
| `nvs` | `0x9000` | `0x5000` | 配置与设备状态 |
| `otadata` | `0xE000` | `0x2000` | OTA 启动选择数据 |
| `app0` | `0x10000` | `0x140000` | OTA 应用槽 0 |
| `app1` | `0x150000` | `0x140000` | OTA 应用槽 1 |
| `storage` | `0x290000` | `0x160000` | 保留的历史分区；当前网页不依赖它 |
| `coredump` | `0x3F0000` | `0x10000` | 崩溃转储 |

## 恢复限制

恢复网页用于修复网络配置和管理 OTA。如果两个应用槽都不可用，或 ROM USB 下载路径失效，ESP32-C3 ROM 下载模式仍可能要求在复位时操作实体启动绑带。固件无法保证从损坏的启动路径恢复。原始整片 Flash 备份可能含 Wi-Fi 凭据、电话号码及业务数据，必须仅在本地私下保管，不要上传到公开仓库。

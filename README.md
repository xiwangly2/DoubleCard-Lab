# DoubleCard Lab

[![Build](https://github.com/xiwangly2/DoubleCard-Lab/actions/workflows/firmware.yml/badge.svg)](https://github.com/xiwangly2/DoubleCard-Lab/actions/workflows/firmware.yml)　[English](README.en.md)　[管理 API](idf/docs/remote-api-v1.md)

用一块 ESP32-C3 和两颗 ML307A 做独立的双卡短信网关。接好电源、连上 2.4 GHz Wi-Fi 后，两张卡分别待机。浏览器可以查短信、选卡发送、看信号和设置推送。飞书默认纯文本，短信和来电可选卡片，设备状态保留纯文本。

## 适配范围

仅面向 C3-AA、WiFi + 双 4G 开发板 V1.0_261021，ESP32-C3 4 MiB Flash、无 PSRAM、两个独立 ML307A。请核对接线和分区表。同名的单模组双卡板及 S3 板不适用。

| 卡槽 | UART | C3 TX | C3 RX | 模组使能 |
| --- | --- | --- | --- | --- |
| SIM 1 | UART0 | GPIO6 | GPIO7 | GPIO10 |
| SIM 2 | UART1 | GPIO3 | GPIO4 | GPIO5 |

支持双卡收发、长短信分段合并、来电通知、分卡规则、持久化重试和本地 Web 管理。不支持通话音频、彩信附件或 RCS。发信只发一条，可能产生运营商费用。收到的二进制短信会被跳过。

## 快速开始

### 推荐 · [下载单文件离线刷机页](https://github.com/xiwangly2/DoubleCard-Lab/releases/latest/download/DoubleCard-offline.html)

将 DoubleCard-offline.html 保存到本地，直接用桌面 Chrome 或 Edge 打开。固件和串口程序都在一个文件里，刷写无需联网，无需 Python。不要用聊天软件内置预览。旧版可到对应 Release 下载，下载后请核对 SHA256SUMS。以下在线与离线操作相同。

### 也可[打开在线刷机](https://ghio.xiwangly.com/DoubleCard-Lab/)

1. 桌面版 Chrome 或 Edge 打开离线 HTML 或上面的 HTTPS 网站，使用 USB 数据线连接 C3-AA，关闭串口监视器。无需安装 Python 或登录 GitHub。
2. 选择板载 USB JTAG/Serial 设备。浏览器会核对固件、芯片和容量。**进入下载模式会暂时停止收信。** 请再核对板型，软件无法仅凭 USB 区分相同芯片的不同开发板。
3. 读取并保存 4 MiB 备份，确认后再刷写。备份包含私人配置和短信，仅在本机处理。安装器按四个独立地址写入并逐段校验，重置 OTA 启动选择，不整片擦除。原厂或其它布局的历史数据不保证兼容。
4. 写入后等待页面显示 DoubleCard-XXXX 热点和临时 WPA2 密码。首次设置期间保持 USB 连接，忘记手机保存的同名旧热点，再扫最新的码。错过时选「只读取配网信息」，点按一次 RESET（EN）。只读模式只识别设置、换网和联网状态，不显示短信或完整日志。
5. 手机用系统相机扫第一个二维码加入热点，提示无互联网时保持连接。若系统没有弹出设置门户，扫第二个码或打开 [192.168.4.1](http://192.168.4.1/)。设置 Wi-Fi 和 admin 密码，按需填写飞书机器人地址、签名密钥和分卡规则。短信可能包含验证码，请核对接收群。新设备跳过飞书时仅本地存储。
6. 记录管理地址和**独立的换网热点密码**。约 30 秒后设备重启，将手机切回相同 Wi-Fi，访问显示的地址登录。确认两卡都已注册，可先用「推送通道」测试，再分别测试来信。设备运行不依赖电脑。

网页使用本仓库 main 最近一次成功部署的固件。OTA 更新请先核对已有分区，见下方说明。

向导和换网页按信号列出附近 WLAN，未选择时每 15 秒重新扫描。支持开放、WPA2、WPA2/WPA3 混合及 WPA3 个人网络。隐藏网络可手填名称。作为客户端时暂不支持连接企业认证、WEP 和 OWE 路由器。热点内的 DNS 与 HTTP 引导只用于系统的门户检测，是否弹窗取决于手机系统。二维码仅在浏览器本地生成。

### 板上按键

| 正常运行时的操作 | 效果 |
| --- | --- |
| 短按 BOOT | 无操作 |
| 按住 BOOT 约 5–6 秒再松开 | 开启 WPA2 换网热点并向 USB 输出换网信息 |
| 持续按住 BOOT 至少 10 秒 | 开启只用于换网的 OWE 增强开放热点，免输热点密码，仍需管理员登录 |
| 单按 RESET（EN） | 重启主控，保留已保存的配置和收件箱 |
| 按住 BOOT，点按 RESET，再松开 BOOT | 进入下载模式。松开 BOOT 后单按 RESET 可恢复正常启动 |

写入固件期间请勿按键。刚通电且原路由器不可用时，建议先等约 30 秒再长按 BOOT。

### 路由器断网、改密码或搬家

**只有手机时**，请提前将首次设置成功页或「设备 → 更换 Wi-Fi」显示的 16 位换网密码存入密码管理器。也可在 USB 读取到换网信息时选择「保存换网码」，妥善保管含密码的图片。首次配网的 12 位临时密码重启后失效。

**忘记换网密码且旧路由器不可用时**，已完成首次设置的新版设备可以应急换网。

1. 在可信环境中正常开机，按住 BOOT 约 11 秒后松手。在手机 WLAN 里选刚出现的 DoubleCard-Help-XXXX 增强开放热点（OWE），选择保持连接。无需 USB 或热点密码。
2. 打开 [192.168.4.1](http://192.168.4.1/)，用原管理员账号和密码登录。选新 Wi-Fi，输入新路由器密码，建议在前 2 分半内提交。成功后记录管理地址。
3. 只允许一台手机连接。应急期间暂停普通管理页和 API（包括局域网侧），短信接收继续。热点最多开放 3 分钟，成功后约 30 秒内关闭，失败不会延长窗口。累计 5 次登录凭据错误会锁定当次入口。只有再次操作实体按键才能开启新的应急窗口。

[OWE](https://www.rfc-editor.org/rfc/rfc8110.html#section-7) 只加密手机和热点间的无线链路，无法验证热点身份。网页仍使用 HTTP。请在私人环境中确认是按键后新出现的增强开放热点，看到普通开放网络或可疑同名热点请勿输入密码。手机不支持 OWE 时请用 5 秒方式、USB，或临时恢复旧网络。设备不会自动切换到无加密热点。

旅行时可以提前设置好随身手机的 2.4 GHz 热点。部分手机连接开发板热点时会关闭自身热点，可用第二台设备完成设置。

- 短时掉线自动重试原 Wi-Fi。两张 SIM 继续独立工作，已保存的待发记录在恢复后补发。公网失败但仍有局域网地址时不会仅因此打开换网热点。
- 连续约 10 分钟没有 Wi-Fi 地址会开启受 WPA2 保护的 DoubleCard-XXXX 换网热点。热点最多开放 15 分钟。原网络恢复后自动模式会关闭；持续掉线时，关闭后再等约 10 分钟重新开放。
- 主动换网可在「设备 → 更换 Wi-Fi」查看密码并开启热点，或在正常开机后按住 BOOT 5 秒。**请勿一边上电一边按 BOOT**，这样会进入下载模式。忘记热点密码时可在在线刷机页选「只读取配网信息」，接 USB 后长按 BOOT。
- 手机可通过 USB 刷机页的二维码连接换网热点。若没有自动弹出门户，在 [192.168.4.1](http://192.168.4.1/) 输入原管理员账号密码，再填写新的 2.4 GHz 网络。取得新地址才会保存，失败继续尝试原网络。成功后改为 DHCP，保留管理账号、短信、飞书通道和分卡规则。手动开启时热点保留至换网成功后约 30 秒或超时。
- 上述入口需要本版固件。旧版用户在搬家前可先把新路由器设为与旧网络相同的名称、密码和兼容安全模式，再通过设备后台升级。

### 备用 · 离线包和 Python

从 [Releases](https://github.com/xiwangly2/DoubleCard-Lab/releases/latest) 下载文件名含 C3-AA 的 ZIP 并解压。仅命令行助手依赖 Python 3.10+。在解压目录把 PORT 替换为实际端口并运行以下命令。输入 FLASH 先备份到用户目录 DoubleCard-Backups，核对备份并保持原设备连接后，再输入 YES 写入。

```sh
python -m pip install "esptool>=5,<6"
python -m serial.tools.list_ports
python install.py --check
python install.py --port PORT --install
```

## 运行与升级

- 按通道独立选择卡一短信、卡二短信、卡一来电、卡二来电。向导默认只勾选两路短信。启用飞书后还会推送系统通知。其它通道可在后台添加。
- 本地 28 条短信和来电共享存储。按目标确认，待发记录优先保留。存满且无可回收扇区会丢失新记录。回执丢失可能重复。详见[接口和容量说明](idf/docs/remote-api-v1.md)。
- 只在可信网络内使用。管理端是 HTTP Basic，可发送短信、管理模组和查看凭据。请勿直接暴露公网。Flash 未加密，分享日志、截图、备份前请脱敏。不要把机器人地址、Wi-Fi 密码、号码和个人短信提交 GitHub。
- 已有本项目分区并通过初始化的版本可在「固件升级」上传 `DoubleCard-ota.bin`。升级前备份配置并核对 SHA256SUMS。首次使用、旧分区缺少 dc_inbox 或管理密码不足 10 位，请预留 USB 连接完成安装或重新设置。版本后缀是型号检查，不提供签名验证。

## 从源码构建

使用 ESP-IDF 6.1.1 和目标 esp32c3，依赖版本见 idf/dependencies.lock。以下命令在激活 ESP-IDF 的终端中运行。构建流程不需要真实号码、机器人或任何 GitHub Secrets。

```sh
cd idf
idf.py -B build-lab '-DIDF_TARGET=esp32c3' '-DSDKCONFIG=build-lab/sdkconfig' '-DSDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.defaults.dual' build
cd ..
python tools/package.py
python dist/install.py --check
```

主机测试使用 Python、Node.js 和 C11 编译器。Windows 从 Visual Studio 开发命令行运行 `python tools/test.py`。向 main 推送、提交 PR、推送 v 开头的标签或手动触发工作流时会运行测试、构建、校验和打包。Actions 产物保留 30 天。main 完成构建后自动发布 Release 和 Pages，版本标签也发布 Release。PR 仅测试和构建。不会自动刷写设备。

## 验证与来源

早期开发版已在 C3-AA 上验证双卡收信、来电、短信持久化、按卡独立重试及飞书文本推送。开源版新增的浏览器刷写、安全热点、换网、首次设置及板端卡片仍需目标板实测。卡片已通过主机生成和飞书合成消息验证。请勿将主机测试理解为运营商全场景验证。

派生自 [lism/sms_forwarding](https://github.com/lism/sms_forwarding/tree/06cd5c959db29f6e9faa2b9092e1a0bc230c4fee) 的 ESP-IDF 版本，延续 [chenxuuu/sms_forwarding](https://github.com/chenxuuu/sms_forwarding) 的 MIT 许可和署名。见 [LICENSE](LICENSE) 和 [第三方说明](THIRD_PARTY.md)。

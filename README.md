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

1. 登录 GitHub，打开 [Actions](https://github.com/xiwangly2/DoubleCard-Lab/actions/workflows/firmware.yml)，选择 main 最近通过的构建，在 Artifacts 下载 DoubleCard-Lab-C3-AA 压缩包并解压。手动构建可用 Run workflow。
2. 仅首次安装时，断电插卡，用数据线连接这块板。关闭串口监视器。下列命令在解压目录运行，端口请替换为本机实际端口。安装助手需要 Python 3.10 或更高版本。

   ```sh
   python -m pip install "esptool>=5,<6"
   python -m serial.tools.list_ports
   python install.py --check
   python install.py --port COM6 --install
   ```

3. 确认目标板后输入 FLASH。助手会先读出 4 MiB Flash 到用户目录下的 DoubleCard-Backups 并计算摘要。确认备份存在且保持原设备连接，再输入 YES 写入。备份可能含明文密码和私人短信，请离线保管。**切换分区会覆盖旧系统数据。原厂用户需保存原厂镜像，不可直接使用网页 OTA。**
4. 看安装助手输出的 DoubleCard-XXXX 热点名和一次性 WPA2 密码。若错过提示，运行 `python install.py --port COM6` 后按一次 EN。这条命令仅监听，重新启动会改变临时密码。
5. 用手机连接热点，选择保持连接，打开 [192.168.4.1](http://192.168.4.1/)。在一页内选择 Wi-Fi，自设 admin 管理密码，可选粘贴飞书机器人地址、填写加签密钥并勾选两卡短信和来电。未选择飞书时只保存到本地。群成员可能看到验证码或来电号码，请先确认收件范围。
6. 点击「连接并保存」。取得地址后记下页面上的管理地址。约 30 秒后开发板重启，手机切回同一 Wi-Fi，访问该地址，用 admin 和刚设置的密码登录。也可尝试页面给出的 mDNS 地址，或在路由器里找当前 IP。之后不需要连接电脑。
7. 确认两路都已注册，再在「推送通道」测试通知。可分别给两张卡发普通测试短信，检查「收件箱」和飞书。卡片样式只用于实际短信和来电，通道测试和系统通知仍是文本。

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

主机测试使用 Python、Node.js 和 C11 编译器。Windows 从 Visual Studio 开发命令行运行 `python tools/test.py`。向 main 推送、提交 PR、推送 v 开头的标签或手动触发工作流时会运行测试、构建、校验和打包。产物为 Actions Artifact，保留 30 天。不会按日发布或自动刷写设备。

## 验证与来源

早期开发版已在 C3-AA 上验证双卡收信、来电、短信持久化、按卡独立重试及飞书文本推送。开源版新增的安全热点、首次配置向导、串口助手和板端卡片仍需空白板实测。卡片已通过主机生成和飞书合成消息验证。请勿将主机测试理解为运营商全场景验证。

派生自 [lism/sms_forwarding](https://github.com/lism/sms_forwarding/tree/06cd5c959db29f6e9faa2b9092e1a0bc230c4fee) 的 ESP-IDF 版本，延续 [chenxuuu/sms_forwarding](https://github.com/chenxuuu/sms_forwarding) 的 MIT 许可和署名。见 [LICENSE](LICENSE) 和 [第三方说明](THIRD_PARTY.md)。

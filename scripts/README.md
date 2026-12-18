# scripts

开发与硬件调试用的小工具。**都不是产品代码**，不上产线。

| 脚本 | 平台 | 用途 |
|---|---|---|
| `check-env.sh` | Git Bash / Linux | 检查 Go / Flutter / ESP-IDF / Docker 是否就绪 |
| `serial-diag.ps1` | Windows PowerShell | 读 ESP32 串口启动日志（拉 RTS 复位后抓 UART0） |
| `mpy-exec.ps1` | Windows PowerShell | 通过 MicroPython raw REPL 在板子上执行一段代码 |
| `at-probe.py` | 设备端（MicroPython） | 用 UART 给 EC800M 发 AT 指令，验证模组与接线 |
| `net-probe.py` | 设备端（MicroPython） | 验证 APN、PDP 激活与 DNS（MQTT 的前置条件） |
| `provision-device.py` | 开发机 Python | 生成设备 NVS 镜像（device_id + MQTT 凭据） |

## 典型流程（板子已刷 MicroPython 时）

```bash
# 1. 看板子活着没有、芯片是什么
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/serial-diag.ps1 -Port COM4

# 2. 验证 4G 模组接线与 SIM 状态
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/mpy-exec.ps1 `
    -CodeFile scripts/at-probe.py -Port COM4 -TimeoutMs 25000
```

## provision-device.py

生成设备 NVS 镜像（`device_id` / MQTT 主机 / 用户名 / 密码），用于 M1a 真机联调。

```bash
python scripts/provision-device.py \
  --device-id BKL-2026-990001 \
  --mqtt-host mqtt.bycicle-locating.top \
  --mqtt-pass '<broker-password>'
```

- 默认写到 `fwbuild/nvs.bin`（已被 `.gitignore` 忽略）。写到仓库内其它位置会被拒绝，除非加 `--force`。
- 只生成 CSV、不生成镜像：加 `--csv-only`。
- 不想在命令行里出现密码：用 `--generate-pass`，脚本会把密码写到 `<out>.pass`，不打印。
- 生成后按脚本输出的命令烧录 NVS：`esptool write_flash 0x9000 <nvs.bin>`。
- 服务器端 broker 必须用同一组用户名/密码：`mosquitto_passwd -b <passwd> <device-id> '<password>'`。
- CSV/镜像含密码，**不要提交**；Windows 上 `chmod 0600` 只是 advisory，默认目录已被 Git 忽略。
- **重刷已用设备时加 `--seq <上次值>`**：整个 NVS 分区会被覆盖，不带 seq 会从 1 重新计数，
  后端按 `(device_id, seq)` 去重会吞掉重启后的新点。

测试：

```bash
python -m unittest scripts/test_provision.py -v
```

## 两个容易踩的坑

1. **`.ps1` 必须是纯 ASCII**。Windows PowerShell 5.1 在没有 BOM 时按 ANSI 解析，
   中文会被打乱甚至导致引号不闭合、整个脚本语法错误。
2. **给板子发代码必须分块**。一次性 write 1 KB 以上会溢出 ESP32 的 UART 接收缓冲，
   板子收到的代码被截断，报 `SyntaxError`；`mpy-exec.ps1` 已按 96 字节分块发送。

## 注意

`at-probe.py` 与 `net-probe.py` 里的 `TX_PIN` / `RX_PIN` 必须与实际接线一致（当前实测为 TX=16、RX=17，与固件 `CONFIG_BKL_MODEM_TX_GPIO` / `RX_GPIO` 默认值一致；切勿在模组 TX 接 GPIO17 时将 `TX_PIN` 设为 17 以免输出争用）。
烧写 ESP-IDF 固件会覆盖板上的 MicroPython，这些脚本届时只能用于串口日志查看。

# OnePlus Ace 5 Pro（hummer）Linux 主线内核

OnePlus Ace 5 Pro（`hummer`，PKR110，SM8750）在纯 Linux mainline 上运行的设备移植仓库。

- 基线：`torvalds/linux` `v7.4`（`87b69755cfd30f028f8f8822a7f1ea88036f7d88`）
- 默认分支：`hummer-mainline`
- 同步分支：`hummer`（与 `hummer-mainline` 指向同一提交，供私有构建 workflow 使用）
- 设备：OnePlus Ace 5 Pro / `hummer` / SM8750 / 16GB RAM
- 用户态：Denial OS + phonewave（非 Android 框架）

本仓库只包含公开内核源码、公开设备注册和公开 boot tail 内容。原厂校準、固件、相机调校和私有工具不进入本仓库。

## 硬件支持状态

| 硬件 | 状态 | 说明 |
|---|---|---|
| CPU / SM8750 | 工作 | 6× Cortex/Oryon little + 2× prime；cpufreq/schedutil；EAS + energy model + uclamp |
| 显示 BOE AA590 | 工作 | 1264×2780，120/90/60 Hz，DSC 1.2，ESD 轮询与恢复，HDR EDID |
| 面板 HBM / LHBM | 工作 | 全局 HBM + 屏下指纹局部 HBM（`local_hbm`） |
| 息屏显示 AOD | 工作 | 原厂 LP1/NOLP 命令；`ambient` 开关；环境光自适应；90 秒后最低亮度；15 分钟后全黑 |
| 触控 Synaptics S3910 | 工作 | SPI4，GENI SPI 内置 |
| USB | 工作 | ConfigFS gadget：RNDIS + ACM；`hummer-serial-shell.service` 保留 |
| UFS 存储 | 工作 | GPT 按 PARTNAME 访问 |
| GPU Adreno 830 | 工作 | `gen80000_*` 原厂固件，Mesa freedreno/panvk |
| 音频 | 工作 | WCD9395 + SIA91xx 功放 + UCM；听筒/扬声器/耳机/麦克风 |
| 相机主摄 IMX906 | 工作 | 50MP 高像素，braun 处理，DNG HueSatMap |
| 相机超广角 IMX355 | 工作 | 13MP 级别，braun 处理 |
| 相机微距 OV02B10 | 工作 | 200 万像素，标称 `2.5` |
| 相机前置 IMX471 | 工作 | 16MP 四拜耳（4608×3456） |
| 相机接口 | 工作 | CAMSS / media / V4L2，四摄枚举和拍照 |
| Wi-Fi WCN7861 (Peach) | 工作 | ath12k，2.4/5/6 GHz 基础连接；MLO 受 upstream 限制 |
| 蓝牙 WCN7861 | 工作 | qca RAM patch/NVM，A2DP/HFP 等；自动回连服务 |
| 调制解调器 | 工作 | dmail/rmtfs/tqftpserv；通话、短信、移动数据、VoLTE |
| GNSS | 工作 | dmail location / QMI LOC；室内搜星正常，室内定位未验证 |
| 指纹 JIIOV JV0307 | 工作 | 屏下指纹，`uff_jv` TA，`goodix-secure-storage`，面板局部 HBM |
| 环境光 / 距离 TCS3720 | 工作 | ADSP SEE + `hexagonrpcd` + `steinerd`；`wise_rgb` 提供 lux，距离传感器可用 |
| 加速度计 / 陀螺仪 BMI26x | 工作 | ADSP SEE → `steinerd`；方向、旋转、步态相关 |
| 磁力计 AK0991x | 工作 | ADSP SEE → `steinerd`，指南针/融合方向 |
| 压力传感器 | 不支持 | 传感器核未提供 |
| 三段式滑块（AK09973D Hall） | 工作（输入层） | `oplus-dhall` 输出上/中/下档输入事件；中档隐私模式尚未实现 |
| 充电 / 电量计 | 工作（保守策略） | SC8517 + BQ28Z610；qcom_battmgr；6A 上限、软件 8A trip、不加载 `oplus_chg_v2` |
| 热管理 | 工作 | 60 个 thermal zone，CPU/GPU/CDSP/NSP/PMIC/充电 cooling map，step_wise |
| 振动马达 | 工作 | hapticd / 内核 haptics 驱动 |
| NFC NXP SN220 | 部分工作 | NCI 初始化、配置、NFCEE 发现（eSE 0xC0、UICC 0x80/0x81/0x02）可用；eSE 固件下载/HCI APDU 仍受阻 |
| 相机 OIS DW9784 | 未完成 | i2c-9 0x0e 无 ACK，硬件/使能路径未确认 |
| SPSS / SPU | 未完成 | TrustZone 拒绝 `spss1p.mbn` PAS 初始化（-22） |
| QDCM / 专业色彩 | 部分 | 内核暴露 DRM CTM/GAMMA_LUT；Denial 原生色彩 daemon 未接 |
| 红外发射器 | 部分 | `spi5` + `ir-spi-led` 已加入 DT，未完整验证 |

## 已实现的内核与系统功能

- mainline v7.4 + hummer 设备补丁栈，拆分为可维护的 base/subsystem 提交
- 设备树：`sm8750-oneplus-hummer.dts`
- AA590 面板驱动：
  - 120/90/60 Hz 时序切换
  - DSC 1.2 参数按原厂 qcom 值修正
  - 全局 HBM、屏下指纹局部 HBM、局部 alpha 调光
  - ESD 检查与自动恢复
  - 息屏显示 LP1/NOLP 状态机
  - `ambient_brightness` 动态即时更新
  - 环境光 lux → LP1 亮度映射
  - AOD 三阶段：自适应 → 90 秒最低可见亮度 `0x0a81` → 900 秒全黑
- 相机：IMX906 / IMX355 / OV02B10 / IMX471 驱动与 media 拓扑，高像素模式、四摄切换
- 音频：WCD9395 UCM、SIA91xx 功放、通话与录音路径
- 网络：ath12k Wi-Fi、qca 蓝牙、rmnet/IPA、WireGuard、BBR、VSOCKETS、nftables
- 内存：ZRAM + ZSTD，LZO/LZ4/LZSTD backend，DAMON、KSM、MGLRU、THP `madvise`
- 调度：EAS、energy model、uclamp、schedutil；userspace 使用 sched_ext 的 `aleph2` 帧感知调度器
- 热管理：对齐 stock 的 CPU/GPU/CPUSS/充电/PMIC trip 与 cooling map
- 电源：s2idle 默认、USB gadget、按键、充电与电量计
- 传感器：ADSP SEE + `hexagonrpcd` + `steinerd`，提供方向、加速度、角速度、磁场、距离和环境光
- 滑块：`oplus-dhall` I2C Hall 传感器驱动，输出三档输入事件
- 存储与文件：UFS、F2FS/ext4/erofs、dm-verity/fs-verity
- USB 外设：USB UAS、UAC2、UVC、MIDI gadget 配置

## 已知限制与未完成项

以下项目目前尚未完成或受硬件/固件/上游限制，不要当作已支持：

- NXP SN220 eSE 固件下载与 HCI APDU 直通
- 相机 OIS DW9784
- SPSS / SPU TrustZone 固件加载
- QDCM / 面板色彩校准 daemon
- 相机高级功能：多帧降噪、EIS、portraitd 融合、完整 DNG padding map、3D LUT 纹理性能优化
- Wi-Fi 7 MLO、5 GHz HE+TKIP 兼容性
- GNSS 室内定位未验证
- 三段式滑块中档隐私模式（禁用相机/麦克风 + 震动模式）尚未实现
- AOD 状态下短按电源键直接转全黑（当前由 AOD 计时器在 T2 后转全黑）
- 原厂私有 HMBIRD 调度器未移植；当前使用 mainline sched_ext + `aleph2`
- 原厂 `oplus_chg_v2` 永不加载；充电保持保守策略

## 息屏显示（AOD）行为

AA590 驱动实现原厂 LP1 / NOLP 命令和 AOD 状态机：

```text
进入 AOD
  phase 1: 环境光自适应亮度（0x0a81 .. 0x0dbb）
  超过 ambient_dim_sec（默认 90 秒）
  phase 2: 降到原厂最低可见 AOD 亮度 0x0a81
  超过 ambient_off_sec（默认 900 秒）
  phase 3: 退出 LP1 并关闭显示，保持锁屏全黑
```

接口：

```text
/sys/module/panel_oneplus_hummer_aa590/parameters/ambient
/sys/module/panel_oneplus_hummer_aa590/parameters/ambient_brightness
/sys/module/panel_oneplus_hummer_aa590/parameters/ambient_lux
/sys/module/panel_oneplus_hummer_aa590/parameters/ambient_dim_sec
/sys/module/panel_oneplus_hummer_aa590/parameters/ambient_off_sec
/sys/module/panel_oneplus_hummer_aa590/parameters/ambient_phase
```

boot tail 中的 `hummer-aod-brightness.service` 在 `ambient=1` 时从 `steinerd` 读取环境光并写入 `ambient_lux`；离开 AOD 后停止占用光线传感器。

## 传感器与 AOD 亮度链路

```text
TCS3720 / wise_rgb
  → ADSP SEE sensor core
  → QRTR service 400
  → steinerd（org.steinerd.Sensors1）
  → hummer-aod-brightness（tail 服务）
  → /sys/module/panel_oneplus_hummer_aa590/parameters/ambient_lux
  → AA590 驱动 LP1 AOD 亮度
```

`steinerd` 当前提供：

- `HasLight=true`：环境光 lux（由 `wise_rgb` 替代缺失的 `ambient_light`）
- `HasProximity=true`：tcs3720 接近感应
- `HasAccel=true` / `HasGyro=true`：BMI26x
- `HasCompass=true`：AK0991x + 融合
- `HasOrientation=true`
- 压力/计步等取决于传感器核配置，目前 hummer 上压力未提供

## 私有校准与私有固件

本仓库不包含原厂私有数据。以下内容位于私有仓库 `Dry-Earth/hummer-ace5pro-tuning`：

- `camera/toml/*.toml`：四摄 braun 校准（CCM/LSC/ASF/ANR/AWB/gamma/look）
- `firmware/`：原厂 GPU（`gen80000_*`）、Wi-Fi（ath12k Peach）、蓝牙（qca）、JIIOV TA、SPSS/VPU、音频 topology、SIPA 等固件/TA
- `camera/stock-data/`：原厂 DNG、滤镜 LUT、EIS、OIS 参数等
- `camera/tools/`：Chromatix/TOML 生成工具
- `deploy/boot-image/`：私有 boot 打包与刷机脚本

私有 workflow：

```text
.github/workflows/hummer-private-kernel.yml
```

位置：`Dry-Earth/hummer-ace5pro-tuning`。它检出本仓库的 `hummer` 分支构建内核，并把私有 TOML/固件注入：

- 内核 `devices/hummer/firmware/`（通过 `CONFIG_EXTRA_FIRMWARE` 打进 `Image`）
- boot tail 的 `braun/`、`firmware/jiiov/` 等目录

公共 CI 只构建公开 `Image`/DTB/模块/公开 tail，**不包含私有固件**；因此公共产物不能直接当日常 boot 使用，否则 GPU 固件缺失会导致 Denial 无法启动。

## 构建与刷机

公共工作流由本仓库的 Actions 构建 `Image`、DTB、模块和公开 tail。

私有构建：

```bash
gh workflow run hummer-private-kernel.yml \
  -R Dry-Earth/hummer-ace5pro-tuning \
  -f kernel-repo=NanayaJuly/ace5pro-linux-mainline \
  -f kernel-ref=hummer
```

下载私有 artifact 后使用 `deploy/boot-image/build-hummer-boot.mjs` 打包：

```bash
node deploy/boot-image/build-hummer-boot.mjs \
  --artifact hummer-artifacts/private-<short-sha> \
  --template boot-ref.img \
  --out . \
  --name boot-hummer-<short-sha>.img
```

刷入手机 `boot_b`：

```bash
scp boot-hummer-<short-sha>.img root@10.77.71.2:/tmp/
scp deploy/boot-image/flash-boot-b.sh root@10.77.71.2:/tmp/
ssh root@10.77.71.2 'sh /tmp/flash-boot-b.sh /tmp/boot-hummer-<short-sha>.img <tag>'
ssh root@10.77.71.2 'systemctl reboot --force'
```

刷机脚本会：

- 备份当前 `boot_b` 到 `/root/boot_b.before-<tag>.img`
- 写入 `boot_b`
- 回读校验 SHA256

保留 slot A 回退；Denial 安装在 slot B。日常内核更新只写 `boot_b`，不会改动 A 槽回退。

## 分支与同步

- `hummer-mainline`：默认分支，hummer mainline 补丁栈当前线
- `hummer`：与 `hummer-mainline` 同步，供私有/公共 CI 使用
- `hummer-mainline-base`：从 `linux-perpetua` 提取的主线基础提交层
- `master`：上游 mainline 镜像基线

更新主线版本时：

```bash
git fetch upstream --tags
git switch hummer-mainline
git rebase --onto upstream/v7.5 upstream/v7.4 hummer-mainline
git range-diff upstream/v7.4..hummer-mainline@{1} upstream/v7.5..hummer-mainline
git push --force-with-lease mainline hummer-mainline
git branch -f hummer hummer-mainline
git push --force-with-lease mainline hummer
```

## 移植原则

- 纯 Linux mainline 优先，不引入 Android GKI/vendor hook 依赖
- 公开仓库保持干净：不提交私有校准、原厂固件、TA、专有工具
- 不修改 stock `oplus_chg` 设备树子树，不加载 `oplus_chg_v2`
- 充电保持保守策略：不开放 8A/100W 解锁
- 保留 `hummer-serial-shell.service` 和标准内核 fbcon 启动
- 保留 slot A 回退，Denial 在 slot B
- 私有调校/固件只通过私有 boot tail / `CONFIG_EXTRA_FIRMWARE` 进入私有 boot 镜像

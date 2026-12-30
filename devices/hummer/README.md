# OnePlus Ace 5 Pro (hummer) 设备说明

设备：OnePlus Ace 5 Pro / PKR110 / Qualcomm SM8750 (`sun`)。

内核基线：`torvalds/linux` `v7.4`，纯 Linux mainline + hummer 设备补丁栈。

## 设备文件

- `devices/hummer/kernel.config`：hummer 内核配置 fragment
- `arch/arm64/boot/dts/qcom/sm8750-oneplus-hummer.dts`：设备树
- `drivers/gpu/drm/panel/panel-oneplus-hummer-aa590.c`：BOE AA590 面板驱动
- `drivers/input/misc/oplus-dhall.c`：三段式滑块 Hall 传感器驱动
- `.github/workflows/hummer.yml`：公共内核 CI（Image、DTB、modules、公开 tail）

私有相机校准、原厂固件/TA 不在本仓库中，由 `Dry-Earth/hummer-ace5pro-tuning` 的私有 workflow 注入私有 boot 镜像。

## 当前状态

硬件、传感器、功能与已知限制的完整列表见根目录 [`README.md`](../../README.md)。

简要说明：

- 显示：BOE AA590 1264×2780 120/90/60 Hz，DSC、HBM/LHBM、ESD 恢复、AOD LP1/NOLP
- 触控：Synaptics S3910（SPI4）
- 相机：IMX906 主摄、IMX471 前摄、IMX355 超广角、OV02B10 微距
- 音频：WCD9395 + SIA91xx
- 无线：WCN7861 Wi-Fi（ath12k）+ 蓝牙（qca）
- 调制解调器/GNSS：dmail + rmtfs + tqftpserv
- 指纹：JIIOV JV0307 屏下指纹 + 面板局部 HBM
- 传感器：ADSP SEE + `steinerd`（BMI26x、AK0991x、TCS3720、环境光）
- 滑动开关：`oplus-dhall` 三段输入事件
- 充电：SC8517 + BQ28Z610，保守策略，不加载 `oplus_chg_v2`

## 构建

```sh
ARCH=arm64 LLVM=1 devices/config hummer build-hummer
make -j"$(nproc)" ARCH=arm64 LLVM=1 O=build-hummer \
     LOCALVERSION=-devices1-hummer Image modules dtbs
```

输出：`build-hummer/arch/arm64/boot/Image`，hummer DTB 内置。

公共 CI 产物只包含公开源码和公开 tail；日常刷机使用私有 workflow 产物，否则缺少 GPU 等私有固件。

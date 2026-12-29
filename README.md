# Ace 5 Pro Linux 主线内核

一加 Ace 5 Pro（`hummer`，PKR110，SM8750）的 **Linux 主线内核 + hummer 补丁栈**。

本仓库是 `torvalds/linux` 的直接 GitHub fork，直接跟踪主线 tag，不再依赖 `linux-perpetua` 的发布节奏。

## 仓库定位

- `upstream`：`https://github.com/torvalds/linux`
- `origin`：`git@github.com:NanayaJuly/ace5pro-linux-mainline.git`
- `master`：主线上游分支
- `hummer-mainline`：当前主线版本上的 hummer 补丁栈（当前基线 `v7.4`）
- 主线版本 tag：`v7.4` 等

## 当前迁移状态

- 当前手机运行的构建仍来自旧仓库 `Dry-Earth/ace5pro-hummer-linux`（`hummer-v7.4`，基于 `linux-perpetua` 7.4 + 217 个 hummer 提交）。
- 正在把 217 个 hummer 提交整理成独立补丁栈，并审计原 `linux-perpetua` 基座中 hummer 依赖的必要 SM8750/OnePlus 补丁，然后 rebase 到纯主线 `v7.4`。
- 迁移完成前，本仓库的 `hummer-mainline` 暂作为主线 v7.4 基线，不用于出内核镜像。

## 如何跟随 Linux 主线更新

主线发布新 tag（例如 `v7.5`）时：

```bash
git fetch upstream --tags
git switch hummer-mainline

# 把 hummer 补丁栈从旧主线基线重放到新主线 tag 上
git rebase --onto upstream/v7.5 upstream/v7.4 hummer-mainline

# 检查补丁前后是否一致
git range-diff upstream/v7.4..hummer-mainline@{1} \
                upstream/v7.5..hummer-mainline

git push --force-with-lease origin hummer-mainline
```

然后：

1. 触发公共 CI 编译 `hummer-mainline`（只使用公开源码和公开 device tail，不包含私有校准/固件）。
2. 在私有仓库 `Dry-Earth/hummer-ace5pro-tuning` 触发 `hummer-private-kernel.yml`，将 `kernel-repo` 指到本仓库、`kernel-ref` 指到新分支/tag；该工作流把私有相机校准 `camera/toml/*.toml` 和固件/TA 注入 boot 镜像的 boot tail，并只上传私有 artifact。
3. 用 `deploy/boot-image/build-hummer-boot.mjs` 生成 `boot-hummer-*.img`，`flash-boot-b.sh` 备份并刷入 `boot_b`。
4. 真机回归：显示、四摄、音频、Wi-Fi/BT、充电、指纹、NFC、GNSS 等。
5. 通过后打标签（如 `hummer-v7.5`），私有工作流默认 `kernel-ref` 切到新标签；旧标签保留用于回滚。

日常使用建议跟主线正式 release tag 或固定 stable 点版本；想提前适配可以另建 `hummer-next` 跟 `v7.5-rc*`，验证后再 rebase 到正式版。

## 私有调校与配套仓库

- 本仓库只放内核源码和 hummer 补丁栈；私有调校可以随内核/boot 镜像一起提供：当前由私有构建工作流把校准 TOML 和固件打进 boot tail，后续也会把 TOML 通过 `CONFIG_EXTRA_FIRMWARE` 内置进内核镜像。
- 私有相机校准/固件/调校工具：`Dry-Earth/hummer-ace5pro-tuning`
  - 打包说明：`deploy/boot-image/README.md`
  - 私有 boot 镜像工作流：`.github/workflows/hummer-private-kernel.yml`
  - braun 用户态二进制：私有 `braun-build.yml` 构建，安装到手机 `/usr/local/libexec/braun-hummer`，不进入内核或 boot tail。

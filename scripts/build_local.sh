#!/bin/bash
# 本地 Switch 构建：在 devkitPro 容器内跑，与 GitHub Actions 使用同一镜像和同一脚本。
# 不要改用本机 /opt/devkitpro：那里的 ffmpeg/libmpv 版本会随 pacman 漂移
# （例如 ffmpeg 7.1-5 缺少 https 协议，编出来的包装到机器上所有在线视频都播不了）。
#
# 默认用 anycloud/devkit-a64（devkita64 + 预装 mupdf/libwebp 等依赖），
# 没有该镜像时回落到官方镜像，此时依赖要现场联网安装（慢），装不上则跳过 PDF 与封面。
set -euo pipefail

BASE=devkitpro/devkita64:20251117
LOCAL=anycloud/devkit-a64:20251117
if [ -z "${IMAGE:-}" ]; then
    if docker image inspect "$LOCAL" >/dev/null 2>&1; then
        IMAGE=$LOCAL
    else
        IMAGE=$BASE
    fi
fi
cd "$(dirname "$0")/.."

docker run --rm --platform linux/amd64 -v "$PWD":/data "$IMAGE" \
    bash -c "/data/scripts/build_switch.sh"

echo "产物: build_switch/apps/cloud/cloud.nro"

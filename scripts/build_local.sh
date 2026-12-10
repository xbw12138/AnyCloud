#!/bin/bash
# 本地 Switch 构建：在 devkitPro 容器内跑，与 GitHub Actions 使用同一镜像和同一脚本。
# 不要改用本机 /opt/devkitpro：那里的 ffmpeg/libmpv 版本会随 pacman 漂移
# （例如 ffmpeg 7.1-5 缺少 https 协议，编出来的包装到机器上所有在线视频都播不了）。
set -euo pipefail

IMAGE=${IMAGE:-devkitpro/devkita64:20251117}
cd "$(dirname "$0")/.."

docker run --rm -v "$PWD":/data "$IMAGE" \
    bash -c "/data/scripts/build_switch.sh"

echo "产物: build_switch/apps/cloud/cloud.nro"

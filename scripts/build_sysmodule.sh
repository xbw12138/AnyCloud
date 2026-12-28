#!/bin/bash
# 后台能力 sysmodule 的构建：后台下载 + 后台播放音乐。
#
# 必须和 app 用同一个 devkitPro 容器：本机 /opt/devkitpro 那份 libcurl.a 不带
# TLS（nm 里找不到 SSL_ / mbedtls_ 符号），而夸克 / 115 / 百度全是 https，链不上
# mbedtls 就什么都下不动。
#
# 产物 anycloud.nsp 会被拷进 resources/，随 cloud.nro 的 romfs 一起走 —— app 解锁
# Pro 后把它写到 SD 卡的 atmosphere/contents/ 下，重启即生效。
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
    bash -c "export PATH=/opt/devkitpro/devkitA64/bin:/opt/devkitpro/tools/bin:\$PATH \
        && cd /data/sysmodule && make -j4"

cp sysmodule/anycloud.nsp resources/anycloud.nsp
echo "产物: sysmodule/anycloud.nsp（已拷进 resources/）"
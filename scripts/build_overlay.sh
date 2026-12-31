#!/bin/bash
# Tesla overlay 的构建：编出 ovl-anycloud.ovl，拷进 resources/ 随 cloud.nro 的
# romfs 一起走 —— app 启动时把它写到 switch/.overlays/ 下，Tesla 菜单里就能看
# 到「AnyCloud 下载」这一项，用户不用手动推文件。
#
# 改完 overlay 要接着重建 app（build_switch.sh）。ensureOverlay() 是每次启动都
# 拷，romfs 里那份旧了就会把卡上的好版本覆盖掉 —— 真机上「下载完 app 重启之后
# Tesla 菜单里又没有了」就是这么来的。
#
# 必须和 app / sysmodule 用同一个 devkitPro 容器：libtesla 是 header-only 的，
# 但链接还是要 libnx。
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
        && cd /data/overlay && make -j4"

cp overlay/ovl-anycloud.ovl resources/ovl-anycloud.ovl
echo "产物: overlay/ovl-anycloud.ovl（已拷进 resources/）"
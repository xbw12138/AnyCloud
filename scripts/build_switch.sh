#!/bin/bash
# Switch 版构建脚本：在 devkitpro/devkita64 容器内执行。
# mpv/ffmpeg 使用 GitHub Release 上的预编译包，避免依赖被 Cloudflare 拦截的在线仓库。
set -euo pipefail

cd "$(dirname "$0")/.."
git config --global --add safe.directory "$(pwd)"

BASE_URL="https://github.com/xfangfang/wiliwili/releases/download/v0.1.0/"
PKGS=(
    "switch-libmpv-0.36.0-3-any.pkg.tar.zst"
    "hacBrewPack-3.05-1-any.pkg.tar.zst"
)
for PKG in "${PKGS[@]}"; do
    [ -f "${PKG}" ] || curl -L --fail -O "${BASE_URL}${PKG}"
    dkp-pacman -U --noconfirm "${PKG}"
done

# ffmpeg：anycloud/devkit-a64 镜像里自带打过 nvtegra 空指针防护的 7.1（带 mbedTLS），
# 有标志文件就直接用；官方镜像才回落到 wiliwili 的预编译包。
# 说明：wiliwili 那份 7.1 在解码器重建时会让 ff_nvtegra_wait_decode 踩空，
# 4K HEVC 播到一半遇到坏帧就 2168-0002 崩溃，需要在源码里加防护后重编。
FFMPEG_FIX_MARK=/opt/devkitpro/portlibs/switch/lib/.anycloud-ffmpeg-nvtegra
if [ -f "${FFMPEG_FIX_MARK}" ]; then
    echo "使用镜像内置的 ffmpeg（nvtegra 防护版）"
else
    PKG="switch-ffmpeg-7.1-1-any.pkg.tar.zst"
    [ -f "${PKG}" ] || curl -L --fail -O "${BASE_URL}${PKG}"
    dkp-pacman -U --noconfirm "${PKG}"
    # 这条得喊出来：无声回落过一次，4K HEVC 在真机上照旧崩在
    # av_nvtegra_dfs_update，而日志与产出都看不出差别。
    echo "警告：镜像里没有 nvtegra 防护版 ffmpeg，回落到了 wiliwili 预编译包 —— 4K HEVC 会崩" >&2
fi

# 可选依赖：装不上就降级（PDF 渲染、夸克封面不可用），不影响 NRO 产出。
dkp-pacman -S --needed --noconfirm switch-mupdf switch-mupdf-third || true
dkp-pacman -S --needed --noconfirm \
    switch-libwebp switch-libarchive switch-curl switch-zlib \
    switch-libjpeg-turbo switch-libpng switch-freetype switch-harfbuzz switch-bzip2 || true

cmake -S . -B build_switch -DPLATFORM_SWITCH=ON -DBUILTIN_NSP=ON \
    -DHACBREWPACK_EXE=/opt/devkitpro/tools/bin/hacbrewpack \
    -DPYTHON_EXECUTABLE=/usr/bin/python3
cmake --build build_switch --target cloud.nro -j"$(nproc)"

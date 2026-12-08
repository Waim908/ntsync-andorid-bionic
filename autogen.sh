#!/bin/sh
#
# 生成 autotools 的骨架（configure / Makefile.in / build-aux 等）。
#
# 构建系统在源码树里没有 configure 时会自动跑 autoreconf -fi，所以这个脚本
# 主要给手工构建用；两者做的事一样，只是这里把缺工具的报错讲清楚。
#
# 用法：./autogen.sh

set -e

srcdir="$(dirname "$0")"
cd "$srcdir"

for _tool in autoreconf aclocal automake autoconf; do
  if ! command -v "${_tool}" >/dev/null 2>&1; then
    echo "缺少 ${_tool}，请先安装 autotools（autoconf / automake / libtool）" >&2
    exit 1
  fi
done

# build-aux 是 AC_CONFIG_AUX_DIR 指定的落点，automake 要求它存在
mkdir -p build-aux m4

autoreconf -fi || {
  echo "autoreconf 失败" >&2
  exit 1
}

echo "已生成 configure。接下来："
echo "  ./configure --host=aarch64-linux-android --prefix=... "
echo "  make"

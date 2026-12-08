#!/bin/bash
#
# 用 Android NDK 工具链交叉编译 libntsync_android.so。
#
# 只用 NDK 的 clang，不用宿主机编译器：本库面向 bionic（没有 robust 互斥量、
# 有 gettid()、Android 链接器），拿 glibc 编会恰好掩盖掉这些差异。
#
# 用法：
#   ./build-android.sh [选项]
#
# 选项：
#   -c, --cc <路径>        C 编译器（必填，除非设了 CC 环境变量）
#   -a, --ar <路径>        静态库归档工具，默认取 CC 同目录下的 llvm-ar
#   -t, --target <三元组>  目标三元组，可重复，默认 aarch64-linux-android
#   -o, --output <目录>    产物目录，默认 ./build
#   -r, --readelf <路径>   llvm-readelf，默认取 CC 同目录
#   -b, --build            编译动态库（默认动作）
#   -T, --test             编译设备测试程序
#   -i, --install <目录>   安装 .so 与头文件到指定目录
#   -C, --clean            清理产物目录
#   -h, --help             显示本帮助
#
# 环境变量（与选项等价，选项优先）：
#   CC          交叉编译器，如 .../bin/aarch64-linux-android28-clang
#   AR          llvm-ar
#   READELF     llvm-readelf
#   TARGETS     空格分隔的目标三元组列表
#   OUTPUT_DIR  产物目录
#
# 例：
#   ./build-android.sh \
#     --cc /path/to/ndk/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android28-clang
#
# 交叉编译工具链不写死任何路径：NDK 装在哪、用什么版本、甚至换成别的
# bionic 工具链，都由调用方通过 --cc 或 CC 指定。

set -euo pipefail

scriptDir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

# ---- 默认值 ----
CC_BIN="${CC:-}"
AR_BIN="${AR:-}"
READELF_BIN="${READELF:-}"
TARGETS="${TARGETS:-aarch64-linux-android}"
# --target 可以重复给；第一次出现时清掉默认值，之后逐个追加
TARGETS_SET=0
OUTPUT_DIR="${OUTPUT_DIR:-${scriptDir}/build}"
INSTALL_DIR=""
DO_BUILD=0
DO_TEST=0
DO_CLEAN=0

usage() {
  sed -n '3,35p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
  exit "${1:-0}"
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    -c|--cc)       CC_BIN="${2:?--cc 需要一个参数}"; shift 2 ;;
    -a|--ar)       AR_BIN="${2:?--ar 需要一个参数}"; shift 2 ;;
    -t|--target)
      if [[ ${TARGETS_SET} -eq 0 ]]; then TARGETS=""; TARGETS_SET=1; fi
      TARGETS="${TARGETS:+${TARGETS} }${2:?--target 需要一个参数}"
      shift 2 ;;
    -o|--output)   OUTPUT_DIR="${2:?--output 需要一个参数}"; shift 2 ;;
    -r|--readelf)  READELF_BIN="${2:?--readelf 需要一个参数}"; shift 2 ;;
    -b|--build)    DO_BUILD=1; shift ;;
    -T|--test)     DO_TEST=1; shift ;;
    -i|--install)  INSTALL_DIR="${2:?--install 需要一个参数}"; shift 2 ;;
    -C|--clean)    DO_CLEAN=1; shift ;;
    -h|--help)     usage 0 ;;
    *) echo "未知选项: $1" >&2; usage 1 ;;
  esac
done

# 没给任何动作时默认编译动态库。
# 只给 --test 时也把库一起编：CI 里一条命令要产出 .so 和测试程序，
# 而测试程序虽然自带库源码、不依赖 .so，但用户几乎总是两个都要。
if [[ ${DO_BUILD} -eq 0 && ${DO_TEST} -eq 0 && ${DO_CLEAN} -eq 0 && -z "${INSTALL_DIR}" ]]; then
  DO_BUILD=1
elif [[ ${DO_BUILD} -eq 0 && ${DO_TEST} -eq 1 ]]; then
  DO_BUILD=1
fi

clean_build() {
  echo "清理 ${OUTPUT_DIR}"
  rm -rf "${OUTPUT_DIR}"
}

if [[ ${DO_CLEAN} -eq 1 ]]; then
  clean_build
  [[ ${DO_BUILD} -eq 0 && ${DO_TEST} -eq 0 && -z "${INSTALL_DIR}" ]] && exit 0
fi

# 编译器只在真的要编译时必须给出；--install 只是拷文件，不该要求工具链
need_cc=0
[[ ${DO_BUILD} -eq 1 || ${DO_TEST} -eq 1 ]] && need_cc=1

if [[ ${need_cc} -eq 1 && -z "${CC_BIN}" ]]; then
  echo "错误：没有指定 C 编译器。" >&2
  echo "      用 --cc <路径> 或环境变量 CC 指定交叉编译工具链，例如：" >&2
  echo "      --cc /path/to/ndk/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android28-clang" >&2
  exit 1
fi
if [[ ${need_cc} -eq 1 && ! -x "${CC_BIN}" ]]; then
  echo "错误：编译器不存在或不可执行 => ${CC_BIN}" >&2
  exit 1
fi

# AR / READELF 缺省时从编译器同目录推出来（NDK 的布局就是这样）
if [[ ${need_cc} -eq 1 ]]; then
  ccDir="$(dirname "${CC_BIN}")"
  [[ -z "${AR_BIN}" ]] && AR_BIN="${ccDir}/llvm-ar"
  [[ -z "${READELF_BIN}" ]] && READELF_BIN="${ccDir}/llvm-readelf"
fi

CFLAGS=(
  -std=c11 -O2 -Wall -Wextra -Werror
  -fPIC -fvisibility=hidden
  -D_FORTIFY_SOURCE=2 -fstack-protector-strong
  -I"${scriptDir}/include" -I"${scriptDir}/src"
)

LDFLAGS=(
  -shared
  -Wl,--version-script="${scriptDir}/src/exports.map"
  -Wl,-z,relro -Wl,-z,now
  -Wl,--build-id=sha1
)

# 16 KB 页对齐是 Google Play 对 64 位原生库的硬要求。
# NDK r28 起默认按 16 KB 链接，r27 及更早默认仍是 4 KB，要显式给链接参数。
# 版本从编译器旁边的 source.properties 读（NDK 根目录下，形如
# "Pkg.Revision = 27.3.13750724"），取主版本号比较；读不到就按新版处理，
# 由下面的对齐校验兜底。
# ccDir 是 <ndk>/toolchains/llvm/prebuilt/<host>/bin，source.properties 在 <ndk> 根。
# 逐级上溯找它，比数 dirname 层数可靠：NDK 的 prebuilt 目录名随宿主平台变
# （linux-x86_64 / darwin-x86_64），层数写死容易错。
ndkSourceProps=""
_cur="${ccDir}"
for _ in 1 2 3 4 5 6 7 8; do
  if [[ -f "${_cur}/source.properties" ]]; then
    ndkSourceProps="${_cur}/source.properties"
    break
  fi
  _cur="$(dirname "${_cur}")"
done
ndkMajor="$(sed -n 's/^Pkg\.Revision *= *\([0-9]\+\).*/\1/p' "${ndkSourceProps}" 2>/dev/null)"
if [[ -n "${ndkMajor}" ]] && ((10#${ndkMajor} < 28)); then
  echo "NDK r${ndkMajor}：显式要求 16 KB 页对齐"
  LDFLAGS+=("-Wl,-z,max-page-size=16384")
fi

sources() {
  # 只取 src 下的实现文件，顺序无所谓
  printf '%s\n' "${scriptDir}"/src/*.c
}

# 每个三元组一份产物目录，避免不同架构互相覆盖
build_one() {
  local _triple="$1"
  local _outDir="${OUTPUT_DIR}/${_triple}"
  local _so="${_outDir}/libntsync_android.so"

  echo "编译 libntsync_android.so => ${_triple}"
  mkdir -p "${_outDir}"

  # shellcheck disable=SC2046
  "${CC_BIN}" "${CFLAGS[@]}" "${LDFLAGS[@]}" $(sources) -o "${_so}"

  # 16 KB 页对齐是 Google Play 对 64 位 ABI 的硬要求；armeabi-v7a 是 32 位、
  # 只有 4 KB 页，对它检查 0x4000 会误报。
  case "${_triple}" in
    armv7*|i686*)
      echo "  ${_triple} 是 32 位目标，跳过 16 KB 对齐检查"
      ;;
    *)
      echo "  校验 16 KB 页对齐"
      if ! "${READELF_BIN}" -lW "${_so}" | awk '/LOAD/{print $NF}' | grep -qx '0x4000'; then
        echo "错误：LOAD 段没有 16 KB 对齐（要求 0x4000）" >&2
        "${READELF_BIN}" -lW "${_so}" | awk '/LOAD/{print "  LOAD align " $NF}' >&2
        echo "  用 NDK r28 以上，或手动加 -Wl,-z,max-page-size=16384" >&2
        exit 1
      fi
      ;;
  esac

  echo "  导出符号："
  "${ccDir}/llvm-nm" -D --defined-only "${_so}" 2>/dev/null |
    awk '/ T ntsync/{print "    " $3}' | sort || true
  echo "  完成 => ${_so}"
}

# 测试程序也是给设备编的：要验证的正是 bionic，编成宿主程序验证的是另一个 libc
build_tests_one() {
  local _triple="$1"
  local _outDir="${OUTPUT_DIR}/${_triple}"

  echo "编译设备测试程序 => ${_triple}"
  mkdir -p "${_outDir}"
  for _t in test_ntsync test_stress; do
    # shellcheck disable=SC2046
    "${CC_BIN}" "${CFLAGS[@]}" "${scriptDir}/tests/${_t}.c" $(sources) -o "${_outDir}/${_t}"
    echo "  ${_outDir}/${_t}"
  done
}

install_out() {
  local _dest="$1"
  echo "安装到 ${_dest}"
  mkdir -p "${_dest}/include" "${_dest}/lib"
  cp "${scriptDir}/include/ntsync_user.h" "${_dest}/include/"

  local _found=0
  local _so
  for _so in "${OUTPUT_DIR}"/*/libntsync_android.so; do
    [[ -f "${_so}" ]] || continue
    # 目录名就是三元组，取其中 abi 段作为子目录名
    local _triple
    _triple="$(basename "$(dirname "${_so}")")"
    local _abi
    case "${_triple}" in
      aarch64*) _abi=arm64-v8a ;;
      armv7*)   _abi=armeabi-v7a ;;
      x86_64*)  _abi=x86_64 ;;
      i686*)    _abi=x86 ;;
      *)        _abi="${_triple}" ;;
    esac
    mkdir -p "${_dest}/lib/${_abi}"
    cp "${_so}" "${_dest}/lib/${_abi}/"
    echo "  ${_dest}/lib/${_abi}/libntsync_android.so"
    _found=1
  done

  if [[ ${_found} -eq 0 ]]; then
    echo "错误：${OUTPUT_DIR} 下没有编好的 .so，先跑 --build" >&2
    exit 1
  fi
  echo "  ${_dest}/include/ntsync_user.h"
  echo
  echo "把对应 ABI 的 .so 放到 Wine 库目录（或 \$RUNTIME_PATH/lib），"
  echo "运行时由 ntdll 用 dlopen(\"libntsync_android.so\") 加载。"
}

for _triple in ${TARGETS}; do
  [[ ${DO_BUILD} -eq 1 ]] && build_one "${_triple}"
  [[ ${DO_TEST} -eq 1 ]] && build_tests_one "${_triple}"
done

[[ -n "${INSTALL_DIR}" ]] && install_out "${INSTALL_DIR}"

exit 0

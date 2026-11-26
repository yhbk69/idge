#!/bin/bash
set -e

echo "$0 $@"
while getopts ":t:b:dmr" opt; do
  case $opt in
    t)
      TARGET_SOC=$OPTARG
      ;;
    b)
      BUILD_TYPE=$OPTARG
      ;;
    m)
      ENABLE_ASAN=ON
      export ENABLE_ASAN=TRUE
      ;;
    r)
      DISABLE_RGA=ON
      ;;
    d)
      ENABLE_DMA32=ON
      export ENABLE_DMA32=TRUE
      ;;
    :)
      echo "Option -$OPTARG requires an argument."
      exit 1
      ;;
    ?)
      echo "Invalid option: -$OPTARG index:$OPTIND"
      ;;
  esac
done

if [ -z ${TARGET_SOC} ] ; then
  echo "$0 -t <target> "
  echo ""
  echo "    -t : target (rk356x/rk3588/rk3576)"
  echo "    -r : disable rga, use cpu resize image"
  echo "    -b : build_type(Debug/Release)"
  echo "    -m : enable address sanitizer, build_type need set to Debug"
  echo "such as: $0 -t rk3588 "
  echo "such as: $0 -t rk3588 -b Debug -m"
  echo ""
  exit -1
fi

# 不再无条件覆盖 TARGET_SOC（审计 P3-5）：-t 参数此前形同虚设，
# 传 rk356x 也会默默按 rk3588 编。只接受白名单内的值。
case "${TARGET_SOC}" in
  rk356x|rk3588|rk3576) ;;
  *)
    echo "错误: 不支持的 TARGET_SOC='${TARGET_SOC}'（可选 rk356x/rk3588/rk3576）"
    exit 1
    ;;
esac

# Qt 前缀探测（审计 P3-5）：/usr/local/Qt-5.15.18 在开发机与板端都不存在，
# 旧写法只是"看起来指定了 Qt"。优先级：显式 QT_PREFIX > PATH 里的 qmake > 常见安装点。
if [[ -z ${QT_PREFIX} ]]; then
  if command -v qmake >/dev/null 2>&1; then
    QT_PREFIX=$(qmake -query QT_INSTALL_PREFIX)
  elif [[ -d /usr/local/Qt-5.15.18 ]]; then
    QT_PREFIX=/usr/local/Qt-5.15.18
  elif [[ -d /opt/qt5.12.8 ]]; then
    QT_PREFIX=/opt/qt5.12.8
  fi
fi
if [[ -z ${QT_PREFIX} || ! -d ${QT_PREFIX} ]]; then
  echo "错误: 未找到 Qt 安装前缀（设 QT_PREFIX=/path/to/qt 或把 qmake 放进 PATH）"
  exit 1
fi
echo "QT_PREFIX=${QT_PREFIX}"

#RGA2 only support under 4G memory
if [[ -z ${ENABLE_DMA32} ]];then
    ENABLE_DMA32=OFF
fi

if [[ -z ${DISABLE_RGA} ]];then
    DISABLE_RGA=OFF
fi

# Debug / Release
if [[ -z ${BUILD_TYPE} ]];then
    BUILD_TYPE=Release
fi

# Build with Address Sanitizer for memory check, BUILD_TYPE need set to Debug
if [[ -z ${ENABLE_ASAN} ]];then
    ENABLE_ASAN=OFF
fi

# 板卡上编译，默认编译器
GCC_COMPILER=aarch64-linux-gnu
export CC=${GCC_COMPILER}-gcc
export CXX=${GCC_COMPILER}-g++

ROOT_PWD=$( cd "$( dirname $0 )" && cd -P "$( dirname "$SOURCE" )" && pwd )
INSTALL_DIR=${ROOT_PWD}/install/${TARGET_SOC}_linux
BUILD_DIR=${ROOT_PWD}/build/build_${TARGET_SOC}_linux

echo "==================================="
echo "TARGET_SOC=${TARGET_SOC}"
echo "INSTALL_DIR=${INSTALL_DIR}"
echo "BUILD_DIR=${BUILD_DIR}"
echo "ENABLE_DMA32=${ENABLE_DMA32}"
echo "DISABLE_RGA=${DISABLE_RGA}"
echo "BUILD_TYPE=${BUILD_TYPE}"
echo "ENABLE_ASAN=${ENABLE_ASAN}"
echo "CC=${CC}"
echo "CXX=${CXX}"
echo "==================================="

if [[ ! -d "${BUILD_DIR}" ]]; then
  mkdir -p ${BUILD_DIR}
fi

if [[ -d "${INSTALL_DIR}" ]]; then
  rm -rf ${INSTALL_DIR}
fi

export LD_LIBRARY_PATH=${QT_PREFIX}/lib:$LD_LIBRARY_PATH

cd ${BUILD_DIR}
cmake ../.. \
    -DTARGET_SOC=${TARGET_SOC} \
    -DCMAKE_SYSTEM_NAME=Linux \
    -DCMAKE_PREFIX_PATH=${QT_PREFIX} \
    -DENABLE_DMA32=${ENABLE_DMA32} \
    -DENABLE_ASAN=${ENABLE_ASAN} \
    -DCMAKE_BUILD_TYPE=${BUILD_TYPE} \
    -DDISABLE_RGA=${DISABLE_RGA} \
    -DCMAKE_INSTALL_PREFIX=${INSTALL_DIR}
make -j4
make install
#!/usr/bin/env bash
# Setup build environment for this Zephyr workspace.
#
# Usage (from anywhere):
#   source tools/script/setup.sh
#
# Optional env overrides:
#   ZEPHYR_SDK_VERSION      SDK version                   (default: 0.16.8)
#   ZEPHYR_SDK_INSTALL_DIR  Path to an existing Zephyr SDK
#   KF_SPI_GEN_REV          SPI image gen tool rev: reva | revb (default: revb)

_setup_main() {
    local script_dir os venv_act
    script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
    os="$(uname -s)"

    case "$os" in
        Linux)                venv_act=".venv/bin/activate" ;;
        MINGW*|MSYS*|CYGWIN*) venv_act=".venv/Scripts/activate" ;;
        *) echo "[setup] 未知的系統: $os" ; return 1 ;;
    esac

    export WORKSPACE="$(cd "${script_dir}/../.." && pwd)"

    if [ ! -f "${WORKSPACE}/${venv_act}" ]; then
        echo "[setup] venv not found, run: source tools/script/install.sh"
        return 1
    fi
    # shellcheck disable=SC1090
    source "${WORKSPACE}/${venv_act}"

    export ZES_ENABLE_SYSMAN=1
    export ZEPHYR_TOOLCHAIN_VARIANT=zephyr

    # ---- Zephyr SDK: env override > workspace > ~/Desktop/toolchain --------
    local sdk_ver="${ZEPHYR_SDK_VERSION:-0.16.8}"
    if [ -z "${ZEPHYR_SDK_INSTALL_DIR}" ] || [ ! -d "${ZEPHYR_SDK_INSTALL_DIR}" ]; then
        local d
        for d in "${WORKSPACE}/zephyr-sdk-${sdk_ver}" \
                 "${HOME}/Desktop/toolchain/zephyr-sdk-${sdk_ver}"; do
            if [ -d "$d" ]; then
                ZEPHYR_SDK_INSTALL_DIR="$d"
                break
            fi
        done
    fi
    export ZEPHYR_SDK_INSTALL_DIR
    if [ ! -d "${ZEPHYR_SDK_INSTALL_DIR}" ]; then
        echo "[setup] WARNING: Zephyr SDK ${sdk_ver} not found, set ZEPHYR_SDK_INSTALL_DIR"
    fi

    # ---- MCHP SPI image gen tool (used by board CMake via env) -------------
    local rev="${KF_SPI_GEN_REV:-revb}"
    local spi_dir="${WORKSPACE}/tools/kf_spi_gen_${rev}"
    if [ "$os" = "Linux" ]; then
        if [ "$rev" = "reva" ]; then
            export MEC172X_SPI_GEN="${spi_dir}/mec175x_spi_gen_lin_x86_64"
        else
            export MEC172X_SPI_GEN="${spi_dir}/mec175x_spi_gen_linux_x86_64"
        fi
    else
        export MEC172X_SPI_GEN="${spi_dir}/Kenai_Fjords_spi_gen.exe"
    fi
    export MEC172X_SPI_CFG="${spi_dir}/spi_cfg.ini"
    [ -f "${MEC172X_SPI_GEN}" ] || echo "[setup] WARNING: SPI gen tool not found: ${MEC172X_SPI_GEN}"

    # ---- Zephyr base -------------------------------------------------------
    if [ -f "${WORKSPACE}/zephyr-rtos/zephyr-env.sh" ]; then
        # shellcheck disable=SC1091
        source "${WORKSPACE}/zephyr-rtos/zephyr-env.sh"
    else
        echo "[setup] WARNING: zephyr-rtos not found, run: source tools/script/install.sh"
    fi

    echo "================ Zephyr ENV ======================="
    echo "WORKSPACE=${WORKSPACE}"
    echo "ZEPHYR_BASE=${ZEPHYR_BASE}"
    echo "ZES_ENABLE_SYSMAN=${ZES_ENABLE_SYSMAN}"
    echo "ZEPHYR_TOOLCHAIN_VARIANT=${ZEPHYR_TOOLCHAIN_VARIANT}"
    echo "ZEPHYR_SDK_INSTALL_DIR=${ZEPHYR_SDK_INSTALL_DIR}"
    echo "================= MCHP ENV ========================"
    echo "MEC172X_SPI_GEN=${MEC172X_SPI_GEN}"
    echo "MEC172X_SPI_CFG=${MEC172X_SPI_CFG}"

    cd "${WORKSPACE}" || return 1
}

_setup_main "$@"
unset -f _setup_main

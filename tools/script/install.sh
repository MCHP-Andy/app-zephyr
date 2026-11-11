#!/usr/bin/env bash
# Install the Zephyr workspace: python venv, west, zephyr-rtos, modules, SDK.
#
# Usage (from anywhere):
#   source tools/script/install.sh
#
# Optional env overrides:
#   ZEPHYR_SDK_VERSION   SDK version to download          (default: 0.16.8)
#   ZEPHYR_SDK_INSTALL_DIR  Use an existing SDK, skip download

_install_main() {
    local script_dir workspace os py
    script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
    workspace="$(cd "${script_dir}/../.." && pwd)"
    os="$(uname -s)"

    local sdk_ver="${ZEPHYR_SDK_VERSION:-0.16.8}"
    local sdk_url="https://github.com/zephyrproject-rtos/sdk-ng/releases/download/v${sdk_ver}"

    case "$os" in
        Linux)                    py=python3 ; local venv_act=".venv/bin/activate" ;;
        MINGW*|MSYS*|CYGWIN*)     py=python  ; local venv_act=".venv/Scripts/activate" ;;
        *) echo "[install] 未知的系統: $os" ; return 1 ;;
    esac

    pushd "$workspace" > /dev/null || return 1

    # ---- Python venv -------------------------------------------------------
    if [ ! -f "$venv_act" ]; then
        echo "[install] Create python venv"
        "$py" -m venv .venv || { popd > /dev/null; return 1; }
    fi
    # shellcheck disable=SC1090
    source "$venv_act"

    export PIP_TRUSTED_HOST="pypi.org files.pythonhosted.org pypi.python.org"
    python -m pip install --upgrade pip
    pip install west || { popd > /dev/null; return 1; }

    # ---- West workspace ----------------------------------------------------
    if [ ! -d .west ]; then
        echo "[install] west init"
        west init -l tools || { popd > /dev/null; return 1; }
    fi
    echo "[install] west update"
    west update || { popd > /dev/null; return 1; }
    west zephyr-export

    pip install -r zephyr-rtos/scripts/requirements.txt || { popd > /dev/null; return 1; }

    # ---- Zephyr SDK --------------------------------------------------------
    local sdk_dir="${ZEPHYR_SDK_INSTALL_DIR:-${workspace}/zephyr-sdk-${sdk_ver}}"
    if [ -d "${sdk_dir}/arm-zephyr-eabi" ]; then
        echo "[install] Zephyr SDK found: ${sdk_dir}"
    elif [ "$os" = "Linux" ]; then
        local sdk_pkg="zephyr-sdk-${sdk_ver}_linux-x86_64_minimal.tar.xz"
        local tc_pkg="toolchain_linux-x86_64_arm-zephyr-eabi.tar.xz"
        echo "[install] Download Zephyr SDK ${sdk_ver}"
        wget -q --show-progress "${sdk_url}/${sdk_pkg}" \
            && wget -q --show-progress "${sdk_url}/${tc_pkg}" \
            && tar -xf "$sdk_pkg" -C ./ \
            && tar -xf "$tc_pkg" -C "./zephyr-sdk-${sdk_ver}/"
        rm -f "$sdk_pkg" "$tc_pkg"
    else
        local sdk_pkg="zephyr-sdk-${sdk_ver}_windows-x86_64_minimal.7z"
        local tc_pkg="toolchain_windows-x86_64_arm-zephyr-eabi.7z"
        local sevenzip="/c/Program Files/7-Zip/7z.exe"
        command -v 7z > /dev/null 2>&1 && sevenzip=7z
        echo "[install] Download Zephyr SDK ${sdk_ver}"
        curl -L -O "${sdk_url}/${sdk_pkg}" \
            && curl -L -O "${sdk_url}/${tc_pkg}" \
            && "$sevenzip" x -y "$sdk_pkg" \
            && "$sevenzip" x -y "$tc_pkg" -o"zephyr-sdk-${sdk_ver}/"
        rm -f "$sdk_pkg" "$tc_pkg"
    fi

    # ---- SPI image gen tools must be executable ----------------------------
    chmod +x tools/kf_spi_gen_reva/mec175x_spi_gen_lin_x86_64 \
             tools/kf_spi_gen_revb/mec175x_spi_gen_linux_x86_64 2>/dev/null

    popd > /dev/null
    echo "[install] Done. Next: source tools/script/setup.sh"
}

_install_main "$@"
unset -f _install_main

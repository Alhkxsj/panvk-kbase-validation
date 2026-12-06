#!/usr/bin/env bash
# Shared environment auto-detection for Alhkxsj/panvk-kbase-validation.
# Supports both Dimensity 9400+ (Mali-G925, system deb) and
# Dimensity 9300+ (Mali-G720, /opt/panvk-9300-next, optional kbase-run wrapper).

# Preserve caller overrides before scripts clear unrelated vars
PANVK_CALLER_DISPLAY="${PANVK_X11_DISPLAY:-${DISPLAY:-}}"
PANVK_CALLER_ICD="${PANVK_ICD:-${VK_DRIVER_FILES:-${VK_ICD_FILENAMES:-}}}"

panvk_detect_env() {
    if [ -f /etc/profile.d/panvk-kbase.sh ]; then
        # shellcheck disable=SC1091
        source /etc/profile.d/panvk-kbase.sh
    fi

    # 1. Detect ICD manifest & library directory
    local icd="${PANVK_CALLER_ICD}"
    local libdir="${PANVK_LIBDIR:-}"

    if [ -z "$icd" ]; then
        if [ -n "${PANVK_PREFIX:-}" ] && [ -f "${PANVK_PREFIX}/share/vulkan/icd.d/panfrost_icd.aarch64.json" ]; then
            icd="${PANVK_PREFIX}/share/vulkan/icd.d/panfrost_icd.aarch64.json"
        elif [ -f /usr/share/vulkan/icd.d/panfrost_kbase_icd.aarch64.json ]; then
            icd=/usr/share/vulkan/icd.d/panfrost_kbase_icd.aarch64.json
        elif [ -f /opt/panvk-9300-next/share/vulkan/icd.d/panfrost_icd.aarch64.json ]; then
            icd=/opt/panvk-9300-next/share/vulkan/icd.d/panfrost_icd.aarch64.json
        elif [ -f /usr/share/vulkan/icd.d/panfrost_icd.aarch64.json ]; then
            icd=/usr/share/vulkan/icd.d/panfrost_icd.aarch64.json
        fi
    fi

    if [ -n "$icd" ] && [ -f "$icd" ]; then
        export PANVK_ICD="$icd"
        export VK_DRIVER_FILES="$icd"
        export VK_ICD_FILENAMES="$icd"
        if [ -z "$libdir" ]; then
            local so_path
            so_path=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["ICD"]["library_path"])' "$icd" 2>/dev/null || true)
            if [ -n "$so_path" ]; then
                export PANVK_SO="$so_path"
                local so_dir
                so_dir="$(dirname -- "$so_path")"
                if [ "$so_dir" != "/usr/lib/aarch64-linux-gnu" ] && [ -d "$so_dir" ]; then
                    libdir="$so_dir"
                fi
            fi
        fi
    fi

    if [ -n "$libdir" ] && [ -d "$libdir" ]; then
        export PANVK_LIBDIR="$libdir"
        case ":${LD_LIBRARY_PATH:-}:" in
            *":$libdir:"*) ;;
            *) export LD_LIBRARY_PATH="${libdir}${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" ;;
        esac
    fi

    if [ -z "${PANVK_SO:-}" ]; then
        if [ -f /usr/lib/aarch64-linux-gnu/libvulkan_panfrost_kbase.so ]; then
            export PANVK_SO=/usr/lib/aarch64-linux-gnu/libvulkan_panfrost_kbase.so
        elif [ -f /opt/panvk-9300-next/lib/aarch64-linux-gnu/libvulkan_panfrost.so ]; then
            export PANVK_SO=/opt/panvk-9300-next/lib/aarch64-linux-gnu/libvulkan_panfrost.so
        fi
    fi

    export PANVK_KBASE_DEVICE="${PANVK_KBASE_DEVICE:-/dev/mali0}"
    export PAN_KMOD_RESTRICT_TO_BACKENDS="${PAN_KMOD_RESTRICT_TO_BACKENDS:-kbase}"

    # 2. Detect host-PID-namespace wrapper (required on kernels where mali_kbase
    #    calls find_vpid() and rejects child PID namespaces with -ESRCH).
    if [ -z "${PANVK_RUN_WRAPPER+x}" ]; then
        if [ -x /run/anland-mobilegl/kbase-run ] && [ -S /run/anland-mobilegl/kbase_runner.sock ]; then
            export PANVK_RUN_WRAPPER=/run/anland-mobilegl/kbase-run
        else
            export PANVK_RUN_WRAPPER=""
        fi
    fi

    # 3. Detect X11 DISPLAY (prefer explicit override, else active socket)
    local disp="${PANVK_CALLER_DISPLAY}"
    if [ -z "$disp" ]; then
        for n in 1 5 9 0; do
            if [ -S "/tmp/.X11-unix/X${n}" ]; then
                disp=":${n}"
                break
            fi
        done
        disp="${disp:-:1}"
    fi
    export PANVK_X11_DISPLAY="$disp"
}

# Execute a GPU command directly or via PANVK_RUN_WRAPPER while preserving GPU env vars.
panvk_exec() {
    if [ -n "${PANVK_RUN_WRAPPER:-}" ]; then
        local unset_args=()
        local set_args=()
        local env_vars=(
            HOME XDG_RUNTIME_DIR DISPLAY WAYLAND_DISPLAY LC_ALL
            LD_LIBRARY_PATH LIBGL_DRIVERS_PATH MESA_SHADER_CACHE_DIR
            VK_DRIVER_FILES VK_ICD_FILENAMES VK_INSTANCE_LAYERS VK_LOADER_LAYERS_DISABLE
            DISABLE_WSI_LAYER WSI_X11_TERMUX PRESENT_DELAY_US PRESENT_SYNC2
        )
        local extra_var
        while IFS= read -r extra_var; do
            [ -n "$extra_var" ] && env_vars+=("$extra_var")
        done < <(compgen -v PANVK_ || true; compgen -v PAN_ || true)
        for var in "${env_vars[@]}"; do
            if [ -n "${!var+x}" ]; then
                set_args+=("${var}=${!var}")
            else
                unset_args+=("-u" "${var}")
            fi
        done
        "$PANVK_RUN_WRAPPER" /usr/bin/env "${unset_args[@]}" "${set_args[@]}" "$@"
    else
        "$@"
    fi
}

# Read current GPU frequency in kHz (supports both GED current_freqency and MT6989 gpufreqv2).
panvk_read_gpu_khz() {
    local khz=""
    if [ -r /sys/kernel/ged/hal/current_freqency ]; then
        khz=$(awk '{print $2}' /sys/kernel/ged/hal/current_freqency 2>/dev/null || true)
    elif sudo -n test -r /sys/kernel/ged/hal/current_freqency 2>/dev/null; then
        khz=$(sudo -n awk '{print $2}' /sys/kernel/ged/hal/current_freqency 2>/dev/null || true)
    fi
    if [ -z "$khz" ] && [ -r /proc/gpufreqv2/gpufreq_status ]; then
        khz=$(awk '/\[GPU[[:space:]]+REALOPP\]/{for(i=1;i<=NF;i++) if($i=="FmeterFreq:"){gsub(/,/,"",$(i+1)); print $(i+1); exit}}' /proc/gpufreqv2/gpufreq_status 2>/dev/null || true)
        if [ -z "$khz" ] || [ "$khz" = "0" ]; then
            khz=$(awk '/\[GPU[[:space:]]+OPP\]/{for(i=1;i<=NF;i++) if($i=="Freq:"){gsub(/,/,"",$(i+1)); print $(i+1); exit}}' /proc/gpufreqv2/gpufreq_status 2>/dev/null || true)
        fi
    fi
    if [ -n "$khz" ]; then
        echo "$khz"
    else
        echo "N/A"
    fi
}

panvk_gpu_has_rt() {
    local exts
    exts=$(unset DISPLAY WAYLAND_DISPLAY; panvk_exec vulkaninfo 2>/dev/null || true)
    case "$exts" in
        *VK_KHR_ray_query*)
            case "$exts" in
                *VK_KHR_acceleration_structure*) return 0 ;;
            esac
            ;;
    esac
    return 1
}

panvk_detect_env

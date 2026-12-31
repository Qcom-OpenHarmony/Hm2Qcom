#!/bin/sh
# Hm2Qcom SM8850 (OnePlus Pad 3 Pro) runtime performance, memory & latency tuning
# Applied once at boot after fs mount (safe, KMI-neutral, reversible).

w() { [ -w "$1" ] && echo "$2" > "$1" 2>/dev/null; }

# 1. MGLRU (Multi-Gen LRU) working-set thrashing protection (upstream Android/ChromeOS)
w /sys/kernel/mm/lru_gen/enabled 7
w /sys/kernel/mm/lru_gen/min_ttl_ms 1000

# 2. VM & zRAM reclaim tuning (eliminates swap-in stalls and direct-reclaim freezes)
w /proc/sys/vm/page-cluster 0
w /proc/sys/vm/swappiness 60
w /proc/sys/vm/watermark_scale_factor 50
w /proc/sys/vm/min_free_kbytes 65536
w /proc/sys/vm/vfs_cache_pressure 80
w /proc/sys/vm/dirty_background_ratio 5
w /proc/sys/vm/dirty_ratio 20
w /proc/sys/vm/dirty_expire_centisecs 1500
w /proc/sys/vm/stat_interval 10

# 3. Transparent Huge Pages: madvise + defer+madvise (prevents 300MB+ bloat & compaction stalls)
w /sys/kernel/mm/transparent_hugepage/enabled madvise
w /sys/kernel/mm/transparent_hugepage/defrag defer+madvise
w /sys/kernel/mm/transparent_hugepage/shmem_enabled advise

# 4. UFS 4.0 & dm-verity/erofs block queue low-latency tuning
for q in /sys/block/sd[a-h]/queue; do
    [ -d "$q" ] || continue
    w "$q/scheduler" none
    w "$q/read_ahead_kb" 128
    w "$q/iostats" 0
    w "$q/add_random" 0
    w "$q/rq_affinity" 2
done
for q in /sys/block/dm-*/queue; do
    [ -d "$q" ] || continue
    w "$q/read_ahead_kb" 128
    w "$q/iostats" 0
done

# 5. Qualcomm WALT scheduler tuning for SM8850 Oryon (6 Perf + 2 Prime)
#    Keep 20ms down_rate_limit_us (bridging 6.94ms 144Hz VSync intervals so UI/render
#    threads don't drop back to 768MHz between consecutive frames during drag/resize/scroll,
#    while still dropping immediately to idle min_freq after 20ms of inactivity).
w /proc/sys/walt/sched_upmigrate 65
w /proc/sys/walt/sched_downmigrate 45
w /proc/sys/walt/sched_group_upmigrate 85
w /proc/sys/walt/sched_group_downmigrate 70
for p in /sys/devices/system/cpu/cpufreq/policy0/walt /sys/devices/system/cpu/cpufreq/policy6/walt; do
    [ -d "$p" ] || continue
    w "$p/hispeed_load" 55
    w "$p/down_rate_limit_us" 20000
done
w /sys/devices/system/cpu/cpufreq/policy0/walt/hispeed_freq 2361600
w /sys/devices/system/cpu/cpufreq/policy6/walt/hispeed_freq 3129600

# 6. Adreno 840 KGSL + GMU Hardware DCVS tuning (120Hz/144Hz panel)
#    Stock GMU DCVS defaults to target_fps=60 (16.67ms budget) and num_samples_up=5,
#    keeping GPU at 282-422MHz during 120/144Hz desktop rendering/resize.
#    Tune GMU DCVS for 144Hz responsiveness while preserving 160MHz idle + IFPC.
w /sys/class/kgsl/kgsl-3d0/bus_split 0
w /sys/class/kgsl/kgsl-3d0/default_pwrlevel 11
w /sys/class/kgsl/kgsl-3d0/min_pwrlevel 17
w /sys/class/kgsl/kgsl-3d0/idle_timer 80
GMU_DCVS=/sys/class/kgsl/kgsl-3d0/gmu/dcvs_tunables
if [ -d "$GMU_DCVS" ]; then
    w "$GMU_DCVS/target_fps" 144
    w "$GMU_DCVS/num_samples_up" 2
    w "$GMU_DCVS/penalty_up" 80
    w "$GMU_DCVS/mod_percent" 125
    w "$GMU_DCVS/first_step_down" 8
    w "$GMU_DCVS/strict_frame" 0
fi

# 7. Network stack: BBR + FQ + TFO + bufferbloat reduction
w /proc/sys/net/core/default_qdisc fq
w /proc/sys/net/ipv4/tcp_congestion_control bbr
w /proc/sys/net/ipv4/tcp_fastopen 3
w /proc/sys/net/ipv4/tcp_notsent_lowat 131072

# 8. Novatek NT36536 touchpanel low-latency tuning (OnePlus Pad 3 Pro / OPD2513)
#    - One-shot load patched PID=0x5F9A FAE firmware (first-frame DOWN, 1200-frame active scan,
#      moving-avg + IIR coordinate smoothing disabled) into g_fw_buf so screen off/on preserves it.
#    - Minimize coordinate deadzone (DT index 5 -> raw 10 instead of boot default 0 -> raw 255).
#    - Bypass portrait-oriented kernel grip prevention (eliminates 70-120ms edge hold delay in landscape).
if [ -d /proc/touchpanel ]; then
    if [ -f /vendor/firmware/tp/25926/FW_NT36536_HUAXING_FAE.img ] && [ ! -f /log/.nt36536_fw_loaded ]; then
        w /proc/touchpanel/tp_fw_update 1
        touch /log/.nt36536_fw_loaded 2>/dev/null
    fi
    w /proc/touchpanel/sensitive_level 5
    w /proc/touchpanel/kernel_grip_handle "mod para grip_disable_level:0"
fi

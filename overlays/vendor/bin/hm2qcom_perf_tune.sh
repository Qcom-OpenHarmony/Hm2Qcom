#!/bin/sh
# Hm2Qcom SM8850 (OnePlus Pad 3 Pro) runtime performance, memory & latency tuning
# Applied once at boot after fs mount (safe, KMI-neutral, reversible).

w() { [ -w "$1" ] && echo "$2" > "$1" 2>/dev/null; }

# 1. MGLRU (Multi-Gen LRU) working-set thrashing protection (upstream Android/ChromeOS)
w /sys/kernel/mm/lru_gen/enabled 7
w /sys/kernel/mm/lru_gen/min_ttl_ms 1000

# 2. VM & zRAM reclaim tuning (eliminates swap-in stalls and direct-reclaim freezes)
w /proc/sys/vm/page-cluster 0
w /proc/sys/vm/swappiness 100
w /proc/sys/vm/watermark_scale_factor 125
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
w /proc/sys/walt/sched_upmigrate 80
w /proc/sys/walt/sched_downmigrate 60
w /proc/sys/walt/sched_group_upmigrate 85
w /proc/sys/walt/sched_group_downmigrate 70
for p in /sys/devices/system/cpu/cpufreq/policy0/walt /sys/devices/system/cpu/cpufreq/policy6/walt; do
    [ -d "$p" ] || continue
    w "$p/hispeed_load" 70
    w "$p/down_rate_limit_us" 2000
done

# 6. Adreno 840 KGSL independent core/bus scaling
w /sys/class/kgsl/kgsl-3d0/bus_split 1

# 7. Network stack: BBR + FQ + TFO + bufferbloat reduction
w /proc/sys/net/core/default_qdisc fq
w /proc/sys/net/ipv4/tcp_congestion_control bbr
w /proc/sys/net/ipv4/tcp_fastopen 3
w /proc/sys/net/ipv4/tcp_notsent_lowat 131072

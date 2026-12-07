# BPMP resume: reachability audit (mainline Linux v6.7)

## Verdict

The initial KUnit run [47738322473](https://github.com/James-Lu-none/L4T-case-study/actions/runs/47738322473) passed all 8 cases. This establishes the behavior of the extracted BPMP control flow under a forced overlap; it does **not** establish that two real outbound callers can overlap early reset in Tegra234 system resume. The source review below identifies several constraints and an independent receive path. Do not claim a confirmed upstream defect.

All source links are pinned to Linux v6.7 (0dd3ee31125508cd67f7e7172247f05b7fd1753a), not a specific L4T BSP.

## 1. PM ordering and the intended caller

- [suspend.c](https://github.com/torvalds/linux/blob/v6.7/kernel/power/suspend.c): on the deep-suspend path, device suspend_noirq precedes secondary CPU shutdown. On resume, syscore_resume and arch_suspend_enable_irqs precede pm_sleep_enable_secondary_cpus, which precedes platform_resume_noirq and dpm_resume_noirq. s2idle follows a different path.
- [cpu.c](https://github.com/torvalds/linux/blob/v6.7/kernel/cpu.c): thaw_secondary_cpus holds cpu_maps_update_begin/end and calls _cpu_up(cpu, 1, CPUHP_ONLINE) in a loop. _cpu_up holds cpus_write_lock; __cpuhp_kick_ap wakes the AP hotplug thread and waits for it. This serializes these hotplug operations, not arbitrary IPC users.
- [cpufreq.c](https://github.com/torvalds/linux/blob/v6.7/drivers/cpufreq/cpufreq.c): cpuhp_cpufreq_online -> cpufreq_online. An inactive/new policy with CPUFREQ_NEED_INITIAL_FREQ_CHECK and an unlisted current frequency can call __cpufreq_driver_target -> __target_index -> driver target_index. This is a conditional route, not every CPU-online event. The normal governor is suspended: cpufreq_suspend stops governors during dpm_suspend; cpufreq_start_governor checks cpufreq_suspended; cpufreq_resume runs near the end of dpm_resume.
- [tegra194-cpufreq.c](https://github.com/torvalds/linux/blob/v6.7/drivers/cpufreq/tegra194-cpufreq.c): tegra194_cpufreq_set_target -> tegra_cpufreq_set_bw when icc_dram_bw_scaling is enabled -> dev_pm_opp_set_opp. The online callback itself is a no-op. [OPP core](https://github.com/torvalds/linux/blob/v6.7/drivers/opp/core.c): _set_opp -> _set_opp_bw -> icc_set_bw, conditional on a bandwidth update being needed.
- [Interconnect core](https://github.com/torvalds/linux/blob/v6.7/drivers/interconnect/core.c): icc_set_bw holds icc_bw_lock across apply_constraints and provider->set; [tegra234.c](https://github.com/torvalds/linux/blob/v6.7/drivers/memory/tegra/tegra234.c): tegra234_mc_icc_set creates a local message, tags CPU cluster requests with RESET, calls tegra_bpmp_transfer synchronously. Tegra234 DT [defines CPU interconnect paths](https://github.com/torvalds/linux/blob/v6.7/arch/arm64/boot/dts/nvidia/tegra234.dtsi).
- Consequently two such icc_set_bw callers cannot overlap each other inside the BPMP reset/transfer path. The hotplug sequence additionally waits for completion before advancing to the next CPU. Neither is a global BPMP lock.

## 2. Other execution contexts

| Path | Source finding | Consequence |
|---|---|---|
| Userspace | [process.c](https://github.com/torvalds/linux/blob/v6.7/kernel/power/process.c) freezes userspace until suspend_finish | Normal userspace-triggered requests unavailable |
| Kernel threads/workqueues | [freezer.c](https://github.com/torvalds/linux/blob/v6.7/kernel/freezer.c) excludes PF_NOFREEZE; [workqueue.c](https://github.com/torvalds/linux/blob/v6.7/kernel/workqueue.c) distinguishes system_wq from WQ_FREEZABLE queues | Cannot infer all kernel execution is frozen |
| Thermal event work | [tegra-bpmp-thermal.c](https://github.com/torvalds/linux/blob/v6.7/drivers/thermal/tegra/tegra-bpmp-thermal.c) schedules ordinary work, but [thermal_core.c](https://github.com/torvalds/linux/blob/v6.7/drivers/thermal/thermal_core.c) sets in_suspend at PM_SUSPEND_PREPARE and __thermal_zone_device_update returns early until PM_POST_SUSPEND | Normal thermal update is excluded during this window; this is not proof about all thermal entry points or already-in-flight work |
| Clock / power domain | [clk-bpmp.c](https://github.com/torvalds/linux/blob/v6.7/drivers/clk/tegra/clk-bpmp.c), [powergate-bpmp.c](https://github.com/torvalds/linux/blob/v6.7/drivers/pmdomain/tegra/powergate-bpmp.c) call BPMP directly without icc_bw_lock | Independent callers exist; no concrete early-resume invocation established |
| Device noirq PM callbacks | [power/main.c](https://github.com/torvalds/linux/blob/v6.7/drivers/base/power/main.c) allows asynchronous callbacks but waits for parent/supplier dependencies; noirq phase follows CPU hotplug | Not automatically concurrent with the earlier synchronous CPU hotplug reset. Dependencies matter during later ordinary reset |
| HSP receive IRQ | [tegra-hsp.c](https://github.com/torvalds/linux/blob/v6.7/drivers/mailbox/tegra-hsp.c) registers doorbell with IRQF_NO_SUSPEND; [irq/pm.c](https://github.com/torvalds/linux/blob/v6.7/kernel/irq/pm.c) skips such IRQs in suspend_device_irq | A real independent execution context is permitted once IRQs are enabled; actual delivery/timing depends on hardware/firmware |

HSP call path: tegra_hsp_doorbell_irq -> mbox_chan_received_data -> mbox_handle_rx (bpmp-tegra186.c) -> tegra_bpmp_handle_rx (bpmp.c). This receive handler does not test bpmp->suspended; it inspects RX and busy threaded response channels, and can dispatch an MRQ. It is not the second outbound transfer tested by KUnit. The BPMP reset path does not take bpmp->lock around all channel resets. A receive-vs-reset investigation is justified, but a relevant firmware event or harmful access is not established. Tegra234 DT connects BPMP to the HSP doorbell. IRQF_NO_SUSPEND does not guarantee any event will occur.

## 3. The IVC transport has another readiness gate

[BPMP core](https://github.com/torvalds/linux/blob/v6.7/drivers/firmware/tegra/bpmp.c) sets suspended=false before the SoC callback. [bpmp-tegra186.c](https://github.com/torvalds/linux/blob/v6.7/drivers/firmware/tegra/bpmp-tegra186.c) resets TX, RX, and each threaded channel sequentially. Each channel reset starts tegra_ivc_reset and polls tegra_ivc_notified.

[ivc.c](https://github.com/torvalds/linux/blob/v6.7/drivers/firmware/tegra/ivc.c) implements SYNC/ACK/ESTABLISHED with memory ordering. tegra_ivc_check_write/read reject a non-ESTABLISHED local channel with -ECONNRESET. tegra_ivc_write_get_next_frame checks write readiness, and tegra_ivc_write_advance checks again. bpmp-tegra186.c converts failure to false via tegra186_bpmp_is_channel_free. The threaded path can then return -EBUSY; atomic path polls for a free channel and may time out (-ETIMEDOUT). This does not prove all overlaps are harmless: a channel may still look ESTABLISHED before its turn to reset, and checks alone do not serialize a local reset against submission. Neither corruption nor actual hardware error is established.

The original KUnit -EIO is explicitly injected by the test double, not a real IVC errno. Its global readiness flag intentionally abstracts all channel state. The harness does not test the per-channel IVC protocol.

## 4. Additional findings / scope limits

- The real tegra186_bpmp_resume returns 0 unconditionally after reset_channels; the injected -ETIMEDOUT return test is not evidence of an actual Tegra234 error propagation bug. The handshake polling loop has no explicit timeout in v6.7. Do not conflate an injected return with a real hang.
- The ordinary resume_noirq callback unconditionally resets again even if the early request already reset the channels. This is a separate sequential behavior; whether a second reset can interfere with real outstanding traffic depends on caller and firmware timing. It is not a demonstrated failure.
- Mailing-list context: [v2 cover](https://lists.openwall.net/linux-kernel/2023/10/09/393), [firmware patch](https://lists.openwall.net/linux-kernel/2023/10/09/394), [memory patch](https://lists.openwall.net/linux-kernel/2023/10/09/397). They establish motivation, not an exhaustive concurrency proof.

## 5. Hardware validation plan

On a Tegra234 board with the pinned or equivalent BSP source and deep suspend supported:
1. Confirm the actual kernel build/config, device tree, CPU OPP/ICC support, and sleep state; distinguish deep from s2idle.
2. Use ftrace/function graph or temporary tracepoints for CPU hotplug, tegra234_mc_icc_set, both transfer entry points, tegra_bpmp_resume, tegra186_bpmp_reset_channels, tegra186_bpmp_channel_reset and tegra_bpmp_handle_rx. Verify availability/inlining before enabling; record CPU, timestamp, caller, reset epoch, channel and result. Keep tracing lightweight around IRQ/reset.
3. Compare intervals [reset_begin, reset_end] against outbound transfer attempts from different callers and RX handler entries; distinguish the reset-triggering request, ordinary noirq reset and HSP IRQ. Record channel SYNC/ACK/ESTABLISHED state and whether a frame was posted, not merely transfer entry.
4. Repeated baseline cycles, then controlled workload and thermal/clock activity if supported; collect trace loss and error counters, and note that no observed overlap is not a proof of impossibility. Use a recoverable test system and serial console.

## Interview conclusion

The known early CPU bandwidth route is serialized by hotplug and the interconnect mutex. The forced KUnit overlap demonstrates a conditional software gate weakness, not a reachable Tegra bug. Real IVC channel checks mitigate part of the hypothetical failure. An IRQ path remains independently eligible; hardware tracing and a broader call-site audit are required before proposing a fix. No production driver patch is justified by the current evidence alone.

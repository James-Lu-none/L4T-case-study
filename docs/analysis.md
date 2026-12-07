# Scope and source review

Target: mainline Linux v6.7, not a specific Jetson L4T release.
Original fix: [ea608a01d4ee](https://github.com/torvalds/linux/commit/ea608a01d4ee66f8b51070e623f9adb8684c0dd4).
[Patch series and rationale](https://lists.openwall.net/linux-kernel/2023/10/09/393).
[CPU bandwidth caller patch](https://lists.openwall.net/linux-kernel/2023/10/09/397).

## Observations

- [BPMP core](https://github.com/torvalds/linux/blob/v6.7/drivers/firmware/tegra/bpmp.c): Tegra186/194/234 configure three threaded channels; the semaphore is initialized to the channel count. The allocation bitmap is protected by a spinlock; waiting for response occurs outside it. Multiple requests may be outstanding. The atomic path uses a dedicated channel; its lock is acquired **after** the suspended gate.
- Both transfer functions check suspended before their transport operations. A RESET-tagged message may trigger early resume; an ordinary message returns -EAGAIN while suspended.
- Resume clears suspended before invoking the SoC-specific resume operation. Therefore a caller that arrives during reset can pass the software gate under a forced interleaving. The test does not claim this interleaving is reachable on a physical Jetson.
- [System PM](https://github.com/torvalds/linux/blob/v6.7/kernel/power/suspend.c): pm_sleep_enable_secondary_cpus() precedes dpm_resume_noirq() on the relevant path. [CPU hotplug](https://github.com/torvalds/linux/blob/v6.7/kernel/cpu.c) brings secondary CPUs up in a loop. [Interconnect core](https://github.com/torvalds/linux/blob/v6.7/drivers/interconnect/core.c) serializes icc_set_bw() with icc_bw_lock. Neither observation alone proves that unrelated BPMP clients cannot run.
- [SoC transport](https://github.com/torvalds/linux/blob/v6.7/drivers/firmware/tegra/bpmp-tegra186.c) resets IVC channels and waits for notification/handshake. Its real timing and firmware behavior are not emulated.

## Validation and interpretation

The harness compiles the upstream message validator, suspend, resume and both transfer functions extracted verbatim from the pinned source. Mock channel operations reject requests while a separate readiness flag is false. The controlled worker/observer ordering uses completions, not arbitrary sleeps. Atomic observer runs with local interrupts disabled; mock resume only blocks in the threaded worker.

The characterization tests **pass when the hypothesized unsafe window is observed** (mock returns -EIO, attempt counter records not-ready access). This is not a regression suite claiming a corrected driver. The serialized control should observe no unsafe attempt. Fault injection also characterizes the ignored early-resume return value; it does not imply the real Tegra callback can return that injected error.

The completions deliberately establish the ordering, so this is a logical/state-publication test, not a KCSAN data-race test or a weak-memory experiment. The mock deliberately bypasses physical IPC, real channel allocation, interrupt delivery, and system PM sequencing. It cannot prove reachability, failure modes or frequency on Tegra.

## Next steps on real hardware

Trace BPMP transfer/transfer_atomic, SoC IPC reset entry/exit, CPU hotplug and device PM callbacks across repeated suspend/resume cycles (function tracing or temporary tracepoints). Record CPU, caller, timestamps and reset status. Audit callers in the resume window and whether kernel threads, IRQs or async PM callbacks can run at that point. Determine if reset and transfer can overlap before proposing a synchronization change; account for atomic-context requirements and the regular resume callback. Do not submit an upstream bug report based solely on mock results.

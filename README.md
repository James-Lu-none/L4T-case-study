# Tegra BPMP resume case study

[![BPMP KUnit](https://github.com/James-Lu-none/L4T-case-study/actions/workflows/kunit.yml/badge.svg)](https://github.com/James-Lu-none/L4T-case-study/actions/workflows/kunit.yml)

Hardware-independent analysis of Linux upstream commit [ea608a01d4ee](https://github.com/torvalds/linux/commit/ea608a01d4ee66f8b51070e623f9adb8684c0dd4).
The target is Linux v6.7 (0dd3ee31125508cd67f7e7172247f05b7fd1753a), not a particular NVIDIA L4T BSP.

## Research question

Can a second caller pass the suspended gate before the first caller finishes resetting BPMP IPC channels? Does the real PM sequence exclude this interleaving?

The build extracts the **actual upstream functions**, including both transfer APIs, and runs them inside KUnit with mock transport and SoC operations. No Jetson or proprietary firmware is required. CI uses a standard public GitHub-hosted Ubuntu runner and QEMU x86_64 with two virtual CPUs.

| Test | Expected observation in v6.7 |
| --- | --- |
| normal_transfer | Both transfer APIs succeed |
| suspended_rejects_ordinary | Both reject ordinary requests with -EAGAIN |
| flagged_threaded_resumes | Reset before transfer |
| flagged_atomic_resumes | Reset before transfer |
| serialized_control | No not-ready access |
| forced_threaded_overlap | Threaded observer attempts access before mock reset completes |
| forced_atomic_overlap | Atomic observer attempts access before mock reset completes |
| resume_error_characterization | Injected resume failure is not propagated by transfer gate |

**A passing characterization test means the modeled observation was reproduced, not that a real Jetson bug was confirmed or fixed.** The forced overlap might be unreachable during real system resume. See [source review and limitations](docs/analysis.md).

## Reproduce on Linux

Install build-essential, flex, bison, libssl-dev, libelf-dev, bc, qemu-system-x86 and Python 3. From this repository:

```sh
git clone --depth 1 --branch v6.7 https://github.com/torvalds/linux.git linux
test "$(git -C linux rev-parse HEAD)" = 0dd3ee31125508cd67f7e7172247f05b7fd1753a
python3 scripts/prepare_kunit.py linux
cd linux
python3 tools/testing/kunit/kunit.py run --arch=x86_64 \
  --qemu_args="-smp 2" --jobs=4 --timeout=180 \
  --kunitconfig=../tests/.kunitconfig 'bpmp-resume-case-study'
```

CI stores parsed JSON and kernel output for each run. See the Actions tab for actual results.
The new harness is GPL-2.0-only and preserves the copyright attribution in generated source.

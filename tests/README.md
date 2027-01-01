# Tests

| Directory | What is in it |
| --- | --- |
| `kernel/` | The host suite (`kernel_tests.c` and the `*_tests.c` it runs), the `*_torture.c` programs of the nightly, and the fake kernel that system-call handlers are tested on |
| `bootloader/` | The loader's host tests |
| `linux/` | musl programs the boot runs |
| `user/` | What stands in for a device when a program of `user/` is tested on the host |
| `win/`, `vsh/` | Tests of the Windows libraries and of the Giano OS shell |
| `corpus/` | Real programs, compared with what Linux prints ([README](corpus/README.md)) |
| `fuzz/` | Fuzzers for images, filesystems and packets |
| `selftest/` | Scripts of the boot's self-test |

The rest of the evidence is a boot: `scripts/dev/check.sh` builds, runs the host
suite and boots the image. See [docs/testing_strategy.md](../docs/testing_strategy.md).

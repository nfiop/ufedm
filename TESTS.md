# Tests

## Automatic tests

`run-ktests.sh` tests the kernel module in a VM with `nandsim`, so a bug
can't crash your machine. It doesn't need root permissions, and takes less than
a minute:

```sh
./build.sh
./run-ktests.sh            # All tests
./run-ktests.sh partition  # Only tests with "partition" in their name
```

You need QEMU, `cpio`, and a kernel which has `nandsim` as a module. KVM is used
if `/dev/kvm` is accessible, but it isn't required. For testing with another
installed kernel, set `KERNEL_RELEASE` for both commands:

```sh
export KERNEL_RELEASE=7.0.0-48-generic
```

GitHub runs the same tests for each push and pull request, see
`.github/workflows/ktests.yml`.

The tests are in `user/ktests/tests.c`. To add one, write a function and add it
to `g_tests` at the end of that file. Each test runs in its own process and
starts with freshly loaded modules. A test fails if:

- One of its `CHECK` macros fails, or it takes more than 60 seconds.
- The kernel log has a warning or a crash.
- `ufedm` or `nandsim` can't be unloaded afterwards, which usually means that a
  reference was leaked.

These tests don't cover real hardware, SPI NAND, or UBI.

## Functional tests

Besides `utests` tests' suite which help finding possible regressions,
here's a table of functional tests to perform before we know this driver
is actually "stable":

| Test Name                                          | What should be checked                               | Condition to pass                                       |
| :------------------------------------------------- | :--------------------------------------------------- | :------------------------------------------------------ |
| Timeout - no userspace running & processing        | Kernel watchdog thread stops I/O transaction         | Got ETIMEDOUT error from MTD ioctl                      |
| Timeout - userspace running & but delay processing | Kernel watchdog thread stops I/O transaction         | Got ETIMEDOUT error from MTD ioctl                      |
| User-mode Passthrough mode                         | User passthrough I/O as-is                           | No errors, read and write to MTD device are transparent |
| User-mode Erroneous processing mode                | User introducing I/O errors (bad ECC, etc)           | Upper layers complaining about bad blocks, bad ECC, etc |
| User-mode BCH-8 processing mode                    | User doing ECC on BCH-8 already-"corrected" data     | I/O transparent to upper layers                         |
| User-mode BCH-16 processing mode                   | User doing ECC on BCH-16 already-"corrected" data    | I/O transparent to upper layers                         |
| User-mode Hamming processing mode                  | User doing ECC on Hamming already-"corrected" data   | I/O transparent to upper layers                         |
| User-mode LDPC processing mode                     | User doing ECC on LDPC already-"corrected" data      | I/O transparent to upper layers                         |
| User-mode encountering bad block                   | User doing I/O on known bad block                    | I/O error propagated to upper layers                    |
| Attaching to NAND chip that requires scrambling?   | Define nandsim with chip that requires scrambling    | Kernel module refues to complete load sequence          |
| Replacing order of write and read queues in buffer | Self-explanatory                                                        | Every works correctly          |

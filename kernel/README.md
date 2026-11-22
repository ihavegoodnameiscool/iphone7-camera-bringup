# Sandcastle kernel integration

This directory contains the project versions of the Linux 5.4 Sandcastle Hx platform driver, its Kconfig and Makefile, the Hx DART driver and the D101 board description. Paths below this directory mirror their locations in the kernel. The surrounding kernel provides the common Hx drivers, headers, configuration and build system. [Sandcastle kernel](https://github.com/corellium/linux-sandcastle)

Start with [hx-isp.c](drivers/platform/hx/hx-isp.c) for firmware boot, mailbox handling, command submission, shared memory and the research interfaces. The platform option is `CONFIG_HX_ISP`. The [D101 tree](arch/arm64/boot/dts/hx/hx-h9p-d101.dts) describes device resources and the [DART source](drivers/iommu/hx-dart-iommu.c) supplies ISP address translation. This is a kernel integration snapshot. A standalone V4L2 capture driver and a working Android camera HAL remain future work.

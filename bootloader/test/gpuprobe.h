#ifndef DARWINTV_GPUPROBE_H
#define DARWINTV_GPUPROBE_H

#include <stdint.h>

/*
 * The GPU (V3D 7.1, VideoCore VII) probe of the test payload
 * (bootloader/test/gpuprobe.c), for open question Q56 on the Raspberry Pi 5.
 *
 * Built into the stub by scripts/mktestpayload.sh with VARIANT=gpu
 * (-DPROBE_GPU, read-only PM/mailbox/V3D) or VARIANT=gpu-power
 * (-DPROBE_GPU -DPROBE_GPU_POWER, also powers GRAFX, deasserts V3D reset,
 * enables clock 5 and runs the SMS bring-up sequence when not already up).
 */
void gpuprobe_run(void);

#ifdef GPUPROBE_HOST
/*
 * Host-test seams provided by tests/gpuprobe_host.c when compiled with
 * -DGPUPROBE_HOST. On target builds these are static inline accessors in
 * gpuprobe.c.
 */
uint32_t gpu_read32(uintptr_t addr);
void gpu_write32(uintptr_t addr, uint32_t value);
uint64_t gpu_counter(void);
uint64_t gpu_counter_hz(void);
void gpu_dsb(void);
uintptr_t gpu_mbox_phys(volatile uint32_t *buf);
#endif

#endif /* DARWINTV_GPUPROBE_H */

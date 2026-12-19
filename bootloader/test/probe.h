#ifndef DARWINTV_PROBE_H
#define DARWINTV_PROBE_H

/*
 * The read-only probe of the test payload (bootloader/test/probe.c): the state
 * in which the firmware leaves the blocks the first drivers will program. The
 * script that builds the payload adds it to the stub with the argument `probe`
 * (-DPROBE, scripts/mktestpayload.sh); without it nothing calls it.
 */
void probe_run(void);

#endif /* DARWINTV_PROBE_H */

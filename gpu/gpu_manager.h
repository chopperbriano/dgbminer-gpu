// dgbminergpu GPU manager — public API for CUDA device management
// and CLI option parsing. This header is safe to include from C and C++.

#ifndef DGB_GPU_MANAGER_H
#define DGB_GPU_MANAGER_H

#include <stdint.h>

// This header is consumed from both C and C++ translation units. We avoid
// <stdbool.h> because the project's own compat/stdbool.h (first on the
// include path) does `#define bool int`, which collides with the C++
// std library's xkeycheck protection. Use int for boolean return values
// in the public API instead.

#ifdef __cplusplus
extern "C" {
#endif

// Maximum number of GPUs we support simultaneously. Matches ccminer's
// convention so ported kernels can use MAX_GPUS-indexed arrays verbatim.
#define DGB_MAX_GPUS 16

// Probe the system for CUDA devices. Safe to call when built with or
// without CUDA — returns 0 and sets *count to 0 on a CPU-only build.
// Returns: 0 on success, -1 if CUDA runtime failed to initialize.
int gpu_enumerate_devices(int *count);

// Print a summary of detected GPUs to the log (name, CC, memory).
void gpu_print_devices(void);

// Parse a device selection string like "0,2,3" into the active
// device_map[]. If sel is NULL or empty, uses all detected devices.
// Returns: number of devices selected, or -1 on parse error.
int gpu_parse_device_list(const char *sel);

// CUDA toolchain self-test: enumerates devices, launches a trivial
// probe kernel, verifies the round-trip. Returns 0 on success.
int dgb_cuda_self_test(void);

// Non-zero if --no-gpu was passed (or no CUDA device is present).
int  gpu_is_disabled(void);
void gpu_set_disabled(int disabled);

// Number of active GPU threads (one per selected device).
int gpu_active_count(void);

// Total CUDA devices present on the host at enumerate time, regardless
// of -d selection. Used by the TUI header to show "N active / M detected".
int gpu_detected_count(void);

// Return the CUDA device ordinal bound to worker slot `thr_id`, or -1
// if the slot is out of range. Workers call cudaSetDevice on this
// value before touching any GPU resources.
int gpu_device_for_thread(int thr_id);

// Non-zero if a CUDA call on the calling thread failed since the last check.
int dgb_gpu_check_error(void);
// What dgb_gpu_check_error() last caught on this thread, "" if nothing; clears it.
const char *dgb_gpu_error_text(void);
// Why gpu_enumerate_devices() found no device ("" if it found some or none were present).
const char *gpu_enumerate_error(void);
// PCI address of slot idx's GPU, e.g. "01:00.0" ("" if unknown).
void gpu_pci_bus(int idx, char *out, int len);

// Destroy device_id's CUDA context so a failed worker can re-initialise.
void dgb_gpu_reset_device(int device_id);

// Fetch a device's display name, SM version, and memory size. Used by
// the C host code to format startup log lines via applog. Returns 0
// on success, -1 if idx is out of range or CUDA is not built-in.
int gpu_get_info(int idx, char *name_out, int name_len,
                 int *sm_major, int *sm_minor, int *mem_mb);

// Live sensor readings for a physical CUDA device (gpu_nvml.cpp). Fields a
// card or driver does not report are -1. Returns -1 when NVML is unavailable.
typedef struct {
    int temp_c;    // core temperature, C
    int power_w;   // board power draw, W
    int fan_pct;   // fan speed, % (-1 on passive cards)
    int sm_mhz;    // current SM clock, MHz
    int util_pct;  // time a kernel was running over the driver's last sample, %
    int throttle;  // GPU_THROTTLE_* bits: why the clock is below its maximum
    int power_limit_w; // board power limit in force, W
} GpuSensors;
#define GPU_THROTTLE_POWER   1   // power limit (software or hardware brake)
#define GPU_THROTTLE_THERMAL 2   // temperature (software or hardware)
#define GPU_THROTTLE_OTHER   4   // hardware slowdown with no cause given
int gpu_sensors_read(int device, GpuSensors *out);

// --power-limit: set device's board power limit to pct% (1-100) of its
// default, kept within what the card allows. Needs administrator rights
// unless the limit is already there. Writes a line for the log to msg.
// Returns 0 when the limit is in place, -1 otherwise (mining goes on).
int gpu_power_limit_set(int device, int pct, char *msg, int len);
// Why --power-limit could not be set on device, or NULL if it was set or
// not asked for. Stays until a later gpu_power_limit_set succeeds.
const char *gpu_power_limit_error(int device);
// 1 if device drives a display (a monitor is set up on it), 0 if not, -1 if
// NVML cannot tell.
int gpu_display_active(int device);
// NVIDIA driver version, e.g. "581.15" ("" and -1 if NVML is missing).
int gpu_driver_version(char *out, int len);
// device's default power limit and the range it allows, in W (-1 if unknown).
int gpu_power_range(int device, int *def_w, int *min_w, int *max_w);
// Put back every limit gpu_power_limit_set changed. Returns how many.
int gpu_power_limit_restore(void);

#ifdef __cplusplus
}
#endif

#endif // DGB_GPU_MANAGER_H

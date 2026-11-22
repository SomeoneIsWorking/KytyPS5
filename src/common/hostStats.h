#ifndef KYTY_COMMON_HOST_STATS_H_
#define KYTY_COMMON_HOST_STATS_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace Common {

enum class MemoryPressure { Unknown, Normal, Warning, Critical };
enum class ThermalPressure { Unknown, Nominal, Moderate, Heavy, Critical };

struct ThreadUsage {
	std::string name;
	double      cpu_percent = 0.0; // Of one core.
};

// Host-wide and process-wide resource usage. Missing values are std::nullopt; rates are per
// second since the previous sample.
struct HostStats {
	uint32_t logical_cores = 0;

	// Processing.
	std::optional<double>    process_cpu_percent; // Share of all logical cores, 0-100.
	std::optional<double>    system_cpu_percent;  // Whole machine, 0-100.
	std::optional<uint32_t>  thread_count;
	std::vector<ThreadUsage> busiest_threads; // Busiest first.
	std::optional<double>    context_switches_per_s;
	std::optional<double>    page_faults_per_s;
	std::optional<double>    page_ins_per_s; // Faults that read from disk.
	ThermalPressure          thermal_pressure = ThermalPressure::Unknown;

	// Emulator process memory.
	std::optional<uint64_t> process_memory; // Physical footprint / resident set.
	std::optional<uint64_t> process_resident;
	std::optional<uint64_t> process_compressed; // Compressed or swapped out.
	std::optional<uint64_t> process_file_backed;
	std::optional<uint64_t> process_virtual; // Reserved address space.

	// System memory.
	std::optional<uint64_t> system_memory_used;
	std::optional<uint64_t> system_memory_total;
	std::optional<uint64_t> system_wired;
	std::optional<uint64_t> system_compressed;
	std::optional<uint64_t> system_cached; // File cache, reclaimable.
	std::optional<uint64_t> system_free;
	std::optional<uint64_t> swap_used;
	std::optional<uint64_t> swap_total;
	MemoryPressure          memory_pressure = MemoryPressure::Unknown;

	// Disk I/O of the emulator process.
	std::optional<double> disk_read_per_s;
	std::optional<double> disk_write_per_s;

	// GPU, whole device (macOS IOAccelerator; Windows: hostGpuWindows.cpp).
	std::string             gpu_model;
	std::optional<uint32_t> gpu_cores;
	std::optional<double>   gpu_percent;
	std::optional<double>   gpu_renderer_percent;
	std::optional<double>   gpu_tiler_percent;
	std::optional<uint64_t> gpu_memory_in_use; // System memory the GPU driver has in use.
	std::optional<uint64_t> gpu_memory_allocated;
	std::optional<uint64_t> gpu_recoveries; // GPU resets since boot.

	// GPU on Windows (hostGpuWindows.cpp): the adapter the renderer uses (SetHostGpuAdapter), read
	// from the counters Task Manager shows for every vendor, DXGI, and the driver's own telemetry
	// where it has one (Intel IGCL, else D3DKMT performance data). Missing values stay unset.
	std::string             gpu_vendor;    // "Intel", "NVIDIA", "AMD", or empty.
	std::string             gpu_kind;      // "integrated", "discrete", or empty.
	std::string             gpu_core_name; // What gpu_cores counts ("Xe cores"); empty: "cores".
	std::string             gpu_driver;    // Driver version, e.g. "32.0.101.9175".
	std::optional<double>   gpu_process_percent; // The emulator's own share, busiest engine, 0-100.
	std::optional<double>   gpu_3d_percent;      // Busiest engine of each kind, whole device.
	std::optional<double>   gpu_compute_percent;
	std::optional<double>   gpu_copy_percent;
	std::optional<double>   gpu_video_percent;
	std::optional<double>   gpu_clock_mhz;
	std::optional<double>   gpu_max_clock_mhz;
	std::optional<double>   gpu_power_w;
	std::optional<double>   gpu_power_percent; // Of the board power limit.
	std::optional<double>   gpu_temperature_c;
	bool                    gpu_temperature_is_soc = false; // ACPI thermal zone (integrated GPUs).
	std::optional<uint32_t> gpu_fan_rpm;
	std::string             gpu_throttle; // What limits the clock now ("power", "thermal", ...).
	std::optional<uint64_t> gpu_dedicated_used;  // Whole device, all processes.
	std::optional<uint64_t> gpu_dedicated_total;
	std::optional<uint64_t> gpu_shared_used;     // System RAM the GPU uses (all of it on an iGPU).
	std::optional<uint64_t> gpu_shared_total;
	std::optional<uint64_t> gpu_process_dedicated; // The emulator's own.
	std::optional<uint64_t> gpu_process_shared;
};

// The adapter the renderer created its device on, so host statistics describe that GPU and not
// another one (laptops and handhelds list several). luid: VkPhysicalDeviceIDProperties::deviceLUID
// (nullptr when the driver gives none); vendor_id/device_id: PCI IDs. Any thread; Windows only,
// a no-op elsewhere.
void SetHostGpuAdapter(const uint8_t* luid, const char* name, uint32_t vendor_id, uint32_t device_id,
                       bool integrated);

// May block for a few milliseconds (thread enumeration, OS registry reads), so call it off the
// render thread. The first sample has no rates.
class HostStatsSampler final {
public:
	HostStatsSampler();
	~HostStatsSampler();
	HostStatsSampler(const HostStatsSampler&)            = delete;
	HostStatsSampler& operator=(const HostStatsSampler&) = delete;

	[[nodiscard]] HostStats Sample();

private:
	struct Impl;
	std::unique_ptr<Impl> m_impl;
};

} // namespace Common

#endif /* KYTY_COMMON_HOST_STATS_H_ */

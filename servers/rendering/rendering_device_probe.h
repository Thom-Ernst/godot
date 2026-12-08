/**************************************************************************/
/*  rendering_device_probe.h                                              */
/**************************************************************************/
/*  Opt-in GPU breadcrumb markers (probe build). Off unless the engine    */
/*  is started with --probe-markers; with it off nothing here runs.       */
/**************************************************************************/

#pragma once

#include "core/io/file_access.h"
#include "core/os/mutex.h"
#include "core/os/thread.h"
#include "core/string/ustring.h"
#include "core/templates/hash_map.h"
#include "core/templates/local_vector.h"
#include "core/templates/safe_refcount.h"

class RenderingDeviceDriver;

// Every unit of GPU work the render graph records (a draw list, a compute list, a copy, a clear, a resolve ...) is
// wrapped in two writes of a growing 32-bit sequence number into small host-visible memory: "begin" (written when the
// command processor reaches it) and "end" (written when everything before it has finished). After a GPU hang the
// memory still holds the last values: begin == N and end == N - 1 means workload N started and never finished.
// A plain CPU thread (the watchdog) polls that memory every 20 ms and appends to <dir>/<pid>-trail.csv, flushing every
// line, so the answer survives a wedged or killed process. Ids and their labels go to <dir>/<pid>-markers.json.
class RenderingDeviceProbe {
public:
	static constexpr uint32_t RING_SIZE = 65536; // Sequence number -> workload id, enough for many frames in flight.

	// Set once while parsing the command line, before the renderer starts.
	static bool markers_enabled;
	static bool labels_enabled; // Forces VK_EXT_debug_utils on so the graph keeps its labels (implied by markers).
	static String directory; // Empty: <folder of the executable>/probe.

	static RenderingDeviceProbe *get_singleton() { return singleton; }
	static void start(RenderingDeviceDriver *p_driver, const String &p_mechanism, const String &p_gpu, const String &p_driver_info); // Render thread, once, after the driver is ready.
	static void stop();

	// Called by the render graph for every command it records. Returns the sequence number the graph then writes to
	// the marker memory through RenderingDeviceDriver::command_probe_marker (begin before, end after the command).
	// p_label is the graph's label for the command (may be null), p_type a short constant string.
	uint32_t register_workload(const char *p_label, const char *p_type);
	void begin_frame_graph(); // Resets the per-label ordinals at the start of a graph run.
	void set_frame(uint64_t p_frame) { frame.set((uint32_t)p_frame); }

	// Device lost: writes the HANG row from the calling thread (the watchdog may be gone a moment later).
	void on_device_lost(const char *p_where);

private:
	struct Entry {
		String label; // "<label>|<type>#<ordinal>"
	};

	static RenderingDeviceProbe *singleton;

	RenderingDeviceDriver *driver = nullptr;
	const volatile uint32_t *marker_memory = nullptr; // [0] = last begin, [16] = last end (64-byte stride).
	String dir;
	String mechanism;
	String gpu;
	String driver_info;
	uint32_t pid = 0;

	Mutex registry_mutex;
	LocalVector<Entry> entries;
	HashMap<uint64_t, uint32_t> key_to_id;
	HashMap<uint64_t, uint32_t> ordinals; // per graph run: (label hash, type) -> next ordinal
	bool registry_dirty = false;

	SafeNumeric<uint32_t> ring_id[RING_SIZE];
	SafeNumeric<uint32_t> ring_frame[RING_SIZE];
	SafeNumeric<uint32_t> recorded_seq;
	SafeNumeric<uint32_t> frame;
	SafeNumeric<uint32_t> lost_flag;

	Thread thread;
	SafeFlag exit_thread;
	Mutex file_mutex;
	Ref<FileAccess> trail;
	uint64_t last_marker_json_ms = 0;

	static void _thread_func(void *p_self);
	void _run();
	void _write_row(const char *p_event, uint32_t p_begin, uint32_t p_end, const String &p_detail);
	void _write_markers_json();
	String _describe(uint32_t p_seq);
	String _label_of(uint32_t p_seq);
	uint32_t _id_of(uint32_t p_seq) const;
	String _in_flight_text(uint32_t p_begin, uint32_t p_end);
};

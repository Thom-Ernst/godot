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
//
// Two queues are marked, each with its own sequence: queue 0 = the main queue (the frame's command buffer: the frame
// start, the transfer barriers and every render graph command), queue 1 = the transfer queue (the command buffers of
// the transfer workers: each buffer or texture upload copy). The main queue waits for the transfer queue's semaphores
// before it runs the frame, so a hang "at the start of a frame" can be a transfer-queue copy that never finished.
class RenderingDeviceProbe {
public:
	static constexpr uint32_t RING_SIZE = 65536; // Sequence number -> workload id, enough for many frames in flight.
	static constexpr uint32_t QUEUE_COUNT = 2; // 0 = main queue, 1 = transfer queue (transfer workers).
	static constexpr uint32_t QUEUE_WORDS = 32; // 32-bit words per queue in the marker memory: [q * 32] begin, [q * 32 + 16] end.

	// Set once while parsing the command line, before the renderer starts.
	static bool markers_enabled;
	static bool labels_enabled; // Forces VK_EXT_debug_utils on so the graph keeps its labels (implied by markers).
	static String directory; // Empty: <folder of the executable>/probe.
	static String selftest_label; // --probe-selftest-hang=<label>: inject a never-ending compute dispatch under that label.
	static uint32_t selftest_delay_seconds; // --probe-selftest-after=<s>: not before this many seconds after the probe started.

	// ---- Kit s2 switches (one per run, all off by default; with none given nothing below changes the renderer). ----
	// Parsed in Main::setup from the whole command line, before and after the "--" (the viewer's own arguments).
	static int cascades; // --probe-cascades 1|2: the directional light uses 1 (orthogonal) or 2 PSSM splits; 0 = as authored.
	static bool shadow_barrier; // --probe-shadow-barrier: full barrier between consecutive directional-cascade draw lists.
	static bool prepass_barrier; // --probe-prepass-barrier: full barrier between the depth pre-pass and the first cascade.
	static bool shadow_nocompress; // --probe-shadow-nocompress: directional shadow atlas created without depth compression.
	static bool main_depth_nocompress; // --probe-main-depth-nocompress: the main (internal) depth buffer likewise.
	static String nocompress_mech; // --probe-nocompress-mech auto|ext|storage (default auto).
	static int shadow_atlas_bits; // --probe-shadow-atlas-format 16|32: forces the directional atlas to D16 or D32; 0 = as authored.
	static bool graph_log; // --probe-graph-log: once, the render graph's view of the barriers between pre-pass and cascades.

	enum Tag : uint8_t {
		TAG_NONE = 0,
		TAG_PREPASS = 1, // The main-depth pre-pass draw list.
		TAG_CASCADE = 2, // A directional-shadow cascade draw list.
	};
	// The renderer notes a tag right before it records a draw list; the render graph takes it when the list ends.
	static void note_tag(uint8_t p_tag);
	static uint8_t take_tag();
	static bool graph_tags_wanted() { return shadow_barrier || prepass_barrier || graph_log; }
	static bool any_s2() { return cascades != 0 || shadow_barrier || prepass_barrier || shadow_nocompress || main_depth_nocompress || shadow_atlas_bits != 0 || graph_log; }

	// The next texture_create on this thread must create the image without depth compression (consumed by the driver).
	struct NoCompressScope {
		NoCompressScope(const char *p_target, bool p_on);
		~NoCompressScope();
	};
	static const char *no_compress_target(); // null when no request is pending.

	// Command-line parsing: returns how many arguments p_arg (and p_next) used: 0 not an s2 switch, 1 or 2.
	static int parse_s2_argument(const String &p_arg, const String *p_next);
	static bool is_s2_switch(const String &p_arg, bool *r_takes_value = nullptr);
	static String s2_summary_line();
	static String output_directory(); // --probe-dir, else <folder of the executable>/probe.
	static void print_s2_startup(const String &p_driver_name);

	static RenderingDeviceProbe *get_singleton() { return singleton; }
	static void start(RenderingDeviceDriver *p_driver, const String &p_mechanism, const String &p_gpu, const String &p_driver_info); // Render thread, once, after the driver is ready.
	static void stop();

	// Called by the render graph for every command it records. Returns the sequence number the graph then writes to
	// the marker memory through RenderingDeviceDriver::command_probe_marker (begin before, end after the command).
	// p_label is the graph's label for the command (may be null), p_type a short constant string, p_detail what else
	// names the work (the shader of the first pipeline a list binds; may be empty).
	uint32_t register_workload(const char *p_label, const char *p_type, const String &p_detail = String(), uint32_t p_queue = 0);
	// A workload outside the render graph, named by the caller (no per-run ordinal).
	uint32_t register_named(const String &p_name, uint32_t p_queue);
	void begin_frame_graph(); // Resets the per-label ordinals at the start of a graph run.
	void set_frame(uint64_t p_frame) { frame.set((uint32_t)p_frame); }

	// The first shader a recording thread binds in the current draw or compute list (probe names for unlabelled lists).
	static void note_shader(const String &p_shader_name);
	static String take_noted_shader();

	// Device lost: prints the sent-but-not-executed and the executed workloads (named) to the log and writes the HANG
	// rows from the calling thread (the watchdog may be gone a moment later).
	void on_device_lost(const char *p_where);

	// True once, when the self-test label matches, the delay has passed and nothing fired yet.
	bool selftest_take(const String &p_label);
	void selftest_retry() { selftest_fired.set(0); }

private:
	struct Entry {
		String label; // "<label>|<type>[<detail>]#<ordinal>" or a free name
	};

	static RenderingDeviceProbe *singleton;

	RenderingDeviceDriver *driver = nullptr;
	const volatile uint32_t *marker_memory = nullptr; // Per queue: [q * 32] = last begin, [q * 32 + 16] = last end.
	String dir;
	String mechanism;
	String gpu;
	String driver_info;
	uint32_t pid = 0;
	uint64_t start_msec = 0;

	Mutex registry_mutex;
	LocalVector<Entry> entries;
	HashMap<uint64_t, uint32_t> key_to_id;
	HashMap<uint64_t, uint32_t> ordinals; // per graph run: (label hash, type) -> next ordinal
	bool registry_dirty = false;

	SafeNumeric<uint32_t> ring_id[QUEUE_COUNT][RING_SIZE];
	SafeNumeric<uint32_t> ring_frame[QUEUE_COUNT][RING_SIZE];
	SafeNumeric<uint32_t> recorded_seq[QUEUE_COUNT];
	SafeNumeric<uint32_t> frame;
	SafeNumeric<uint32_t> lost_flag;
	SafeNumeric<uint32_t> selftest_fired;

	Thread thread;
	SafeFlag exit_thread;
	Mutex file_mutex;
	Ref<FileAccess> trail;
	uint64_t last_marker_json_ms = 0;

	static void _thread_func(void *p_self);
	void _run();
	uint32_t _register_key(uint64_t p_key, const String &p_name);
	uint32_t _next_seq(uint32_t p_queue, uint32_t p_id);
	void _write_row(const char *p_event, uint32_t p_queue, uint32_t p_begin, uint32_t p_end, const String &p_detail);
	void _write_markers_json();
	String _describe(uint32_t p_queue, uint32_t p_seq);
	String _label_of(uint32_t p_queue, uint32_t p_seq);
	uint32_t _id_of(uint32_t p_queue, uint32_t p_seq) const;
	String _in_flight_text(uint32_t p_queue, uint32_t p_begin, uint32_t p_end);
	void _print_lost_report(uint32_t p_queue, uint32_t p_begin, uint32_t p_end, const char *p_where);
};

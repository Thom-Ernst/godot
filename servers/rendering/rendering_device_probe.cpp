/**************************************************************************/
/*  rendering_device_probe.cpp                                            */
/**************************************************************************/
/*  Opt-in GPU breadcrumb markers (probe build). See the header.          */
/**************************************************************************/

#include "rendering_device_probe.h"

#include "core/io/dir_access.h"
#include "core/math/math_funcs.h"
#include "core/os/os.h"
#include "core/os/time.h"
#include "core/string/print_string.h"
#include "core/variant/variant.h"
#include "servers/rendering/rendering_device_driver.h"

bool RenderingDeviceProbe::markers_enabled = false;
bool RenderingDeviceProbe::labels_enabled = false;
String RenderingDeviceProbe::directory;
String RenderingDeviceProbe::selftest_label;
uint32_t RenderingDeviceProbe::selftest_delay_seconds = 30;
RenderingDeviceProbe *RenderingDeviceProbe::singleton = nullptr;
int RenderingDeviceProbe::cascades = 0;
bool RenderingDeviceProbe::shadow_barrier = false;
bool RenderingDeviceProbe::prepass_barrier = false;
bool RenderingDeviceProbe::shadow_nocompress = false;
bool RenderingDeviceProbe::main_depth_nocompress = false;
String RenderingDeviceProbe::nocompress_mech = "auto";
int RenderingDeviceProbe::shadow_atlas_bits = 0;
bool RenderingDeviceProbe::graph_log = false;

namespace {
uint64_t fnv(uint64_t p_hash, const char *p_text) {
	for (; *p_text; p_text++) {
		p_hash = (p_hash ^ (uint8_t)*p_text) * 1099511628211ULL;
	}
	return p_hash;
}

String csv(const String &p_text) {
	return "\"" + p_text.replace("\"", "\"\"") + "\"";
}

const char *queue_name(uint32_t p_queue) {
	return p_queue == 0 ? "main" : "transfer";
}

// The first shader a thread binds while it records a draw or compute list (see note_shader).
thread_local String noted_shader;
thread_local bool noted_more = false;
// Kit s2: the tag the renderer set for the next draw list, and the pending "create without compression" request.
thread_local uint8_t noted_tag = 0;
thread_local const char *pending_no_compress = nullptr;
} // namespace

void RenderingDeviceProbe::note_tag(uint8_t p_tag) {
	noted_tag = p_tag;
}

uint8_t RenderingDeviceProbe::take_tag() {
	const uint8_t tag = noted_tag;
	noted_tag = 0;
	return tag;
}

RenderingDeviceProbe::NoCompressScope::NoCompressScope(const char *p_target, bool p_on) {
	pending_no_compress = p_on ? p_target : nullptr;
}

RenderingDeviceProbe::NoCompressScope::~NoCompressScope() {
	pending_no_compress = nullptr;
}

const char *RenderingDeviceProbe::no_compress_target() {
	return pending_no_compress;
}

bool RenderingDeviceProbe::is_s2_switch(const String &p_arg, bool *r_takes_value) {
	static const char *with_value[] = { "--probe-cascades", "--probe-nocompress-mech", "--probe-shadow-atlas-format" };
	static const char *without_value[] = { "--probe-shadow-barrier", "--probe-prepass-barrier", "--probe-shadow-nocompress", "--probe-main-depth-nocompress", "--probe-graph-log" };
	for (const char *name : with_value) {
		if (p_arg == name || p_arg.begins_with(String(name) + "=")) {
			if (r_takes_value != nullptr) {
				*r_takes_value = !p_arg.contains("=");
			}
			return true;
		}
	}
	for (const char *name : without_value) {
		if (p_arg == name) {
			if (r_takes_value != nullptr) {
				*r_takes_value = false;
			}
			return true;
		}
	}
	return false;
}

int RenderingDeviceProbe::parse_s2_argument(const String &p_arg, const String *p_next) {
	bool takes_value = false;
	if (!is_s2_switch(p_arg, &takes_value)) {
		return 0;
	}
	String name = p_arg;
	String value;
	int used = 1;
	if (p_arg.contains("=")) {
		name = p_arg.get_slicec('=', 0);
		value = p_arg.substr(p_arg.find("=") + 1);
	} else if (takes_value) {
		if (p_next != nullptr) {
			value = *p_next;
			used = 2;
		}
	}
	if (name == "--probe-cascades") {
		const int count = value.to_int();
		if (count == 1 || count == 2) {
			cascades = count;
		} else {
			print_line("PROBE: --probe-cascades needs 1 or 2 (got '" + value + "'); ignored.");
		}
	} else if (name == "--probe-shadow-barrier") {
		shadow_barrier = true;
	} else if (name == "--probe-prepass-barrier") {
		prepass_barrier = true;
	} else if (name == "--probe-shadow-nocompress") {
		shadow_nocompress = true;
	} else if (name == "--probe-main-depth-nocompress") {
		main_depth_nocompress = true;
	} else if (name == "--probe-nocompress-mech") {
		if (value == "auto" || value == "ext" || value == "storage") {
			nocompress_mech = value;
		} else {
			print_line("PROBE: --probe-nocompress-mech needs auto, ext or storage (got '" + value + "'); using auto.");
		}
	} else if (name == "--probe-shadow-atlas-format") {
		const int bits = value.to_int();
		if (bits == 16 || bits == 32) {
			shadow_atlas_bits = bits;
		} else {
			print_line("PROBE: --probe-shadow-atlas-format needs 16 or 32 (got '" + value + "'); ignored.");
		}
	} else if (name == "--probe-graph-log") {
		graph_log = true;
		labels_enabled = true; // The graph log names the passes, which needs the GPU labels.
	}
	return used;
}

String RenderingDeviceProbe::output_directory() {
	return directory.is_empty() ? OS::get_singleton()->get_executable_path().get_base_dir().path_join("probe") : directory;
}

String RenderingDeviceProbe::s2_summary_line() {
	String line = "PROBE s2 requested:";
	line += " cascades=" + (cascades == 0 ? String("as_authored") : itos(cascades));
	line += String(" shadow_barrier=") + (shadow_barrier ? "on" : "off");
	line += String(" prepass_barrier=") + (prepass_barrier ? "on" : "off");
	line += String(" shadow_nocompress=") + (shadow_nocompress ? "on" : "off");
	line += String(" main_depth_nocompress=") + (main_depth_nocompress ? "on" : "off");
	line += " nocompress_mech=" + nocompress_mech;
	line += " shadow_atlas_format=" + (shadow_atlas_bits == 0 ? String("as_authored") : "D" + itos(shadow_atlas_bits));
	line += String(" graph_log=") + (graph_log ? "on" : "off");
	return line;
}

void RenderingDeviceProbe::print_s2_startup(const String &p_driver_name) {
	if (!any_s2()) {
		return;
	}
	print_line(s2_summary_line() + " (driver " + p_driver_name + ")");
	if (p_driver_name.to_lower() != "vulkan") {
		print_line("PROBE s2: the barrier, compression and graph-log switches are implemented for the Vulkan driver only; on this driver only --probe-cascades and --probe-shadow-atlas-format act.");
	}
}

void RenderingDeviceProbe::start(RenderingDeviceDriver *p_driver, const String &p_mechanism, const String &p_gpu, const String &p_driver_info) {
	if (!markers_enabled || singleton != nullptr || p_driver == nullptr) {
		return;
	}
	const volatile uint32_t *memory = p_driver->probe_marker_memory();
	if (memory == nullptr) {
		print_line("PROBE markers: requested, but the driver has no marker memory; markers are off.");
		return;
	}
	RenderingDeviceProbe *probe = memnew(RenderingDeviceProbe);
	probe->driver = p_driver;
	probe->marker_memory = memory;
	probe->mechanism = p_mechanism;
	probe->gpu = p_gpu;
	probe->driver_info = p_driver_info;
	probe->pid = (uint32_t)OS::get_singleton()->get_process_id();
	probe->start_msec = OS::get_singleton()->get_ticks_msec();
	probe->dir = directory.is_empty() ? OS::get_singleton()->get_executable_path().get_base_dir().path_join("probe") : directory;
	DirAccess::make_dir_recursive_absolute(probe->dir);
	const String trail_path = probe->dir.path_join(itos(probe->pid) + "-trail.csv");
	probe->trail = FileAccess::open(trail_path, FileAccess::WRITE);
	if (probe->trail.is_null()) {
		print_line("PROBE markers: cannot open " + trail_path + "; markers are off.");
		memdelete(probe);
		return;
	}
	probe->trail->store_string("qpc,wall_iso,pid,frame,queue,last_begin_id,last_begin_label,last_end_id,last_end_label,event,begin_seq,end_seq,recorded_seq,detail\n");
	probe->trail->flush();
	singleton = probe;
	print_line(vformat("PROBE markers: on, mechanism=%s, dir=%s, pid=%d, gpu=%s, driver=%s", p_mechanism, probe->dir, probe->pid, p_gpu, p_driver_info));
	print_line("PROBE markers: queue 0 = main queue (frame start, transfer barriers, every render graph command), queue 1 = transfer queue (transfer-worker uploads).");
	if (!selftest_label.is_empty()) {
		print_line(vformat("PROBE SELFTEST armed: a never-ending compute dispatch will be injected under the label '%s' %d s after start. This WILL hang the GPU.", selftest_label, (int)selftest_delay_seconds));
	}
	probe->_write_markers_json();
	probe->thread.start(_thread_func, probe);
}

void RenderingDeviceProbe::stop() {
	if (singleton == nullptr) {
		return;
	}
	RenderingDeviceProbe *probe = singleton;
	probe->exit_thread.set();
	probe->thread.wait_to_finish();
	probe->_write_markers_json();
	singleton = nullptr;
	memdelete(probe);
}

void RenderingDeviceProbe::begin_frame_graph() {
	MutexLock lock(registry_mutex);
	ordinals.clear();
}

void RenderingDeviceProbe::note_shader(const String &p_shader_name) {
	if (p_shader_name.is_empty()) {
		return;
	}
	if (noted_shader.is_empty()) {
		noted_shader = p_shader_name;
	} else if (noted_shader != p_shader_name) {
		noted_more = true;
	}
}

String RenderingDeviceProbe::take_noted_shader() {
	String result = noted_shader;
	if (noted_more && !result.is_empty()) {
		result += "+";
	}
	noted_shader = String();
	noted_more = false;
	return result;
}

uint32_t RenderingDeviceProbe::_register_key(uint64_t p_key, const String &p_name) {
	// registry_mutex held by the caller.
	HashMap<uint64_t, uint32_t>::Iterator found = key_to_id.find(p_key);
	if (found) {
		return found->value;
	}
	Entry entry;
	entry.label = p_name;
	entries.push_back(entry);
	const uint32_t id = entries.size();
	key_to_id.insert(p_key, id);
	registry_dirty = true;
	return id;
}

uint32_t RenderingDeviceProbe::_next_seq(uint32_t p_queue, uint32_t p_id) {
	const uint32_t seq = recorded_seq[p_queue].increment();
	ring_id[p_queue][seq & (RING_SIZE - 1)].set(p_id);
	ring_frame[p_queue][seq & (RING_SIZE - 1)].set(frame.get());
	return seq;
}

uint32_t RenderingDeviceProbe::register_workload(const char *p_label, const char *p_type, const String &p_detail, uint32_t p_queue) {
	const char *label = p_label != nullptr ? p_label : "(no label)";
	const CharString detail = p_detail.utf8();
	const uint64_t label_hash = fnv(fnv(fnv(14695981039346656037ULL, label), p_type), detail.get_data());
	uint32_t id = 0;
	{
		MutexLock lock(registry_mutex);
		const uint32_t ordinal = ordinals[label_hash]++;
		const uint64_t key = (label_hash ^ ((uint64_t)ordinal * 0x9E3779B97F4A7C15ULL)) + ordinal;
		HashMap<uint64_t, uint32_t>::Iterator found = key_to_id.find(key);
		if (found) {
			id = found->value;
		} else {
			String name = String::utf8(label) + "|" + String(p_type);
			if (!p_detail.is_empty()) {
				name += "[" + p_detail + "]";
			}
			name += "#" + itos(ordinal);
			id = _register_key(key, name);
		}
	}
	return _next_seq(p_queue, id);
}

uint32_t RenderingDeviceProbe::register_named(const String &p_name, uint32_t p_queue) {
	const CharString name = p_name.utf8();
	const uint64_t key = fnv(fnv(14695981039346656037ULL, "named:"), name.get_data());
	uint32_t id = 0;
	{
		MutexLock lock(registry_mutex);
		id = _register_key(key, p_name);
	}
	return _next_seq(p_queue, id);
}

uint32_t RenderingDeviceProbe::_id_of(uint32_t p_queue, uint32_t p_seq) const {
	return p_seq == 0 ? 0 : ring_id[p_queue][p_seq & (RING_SIZE - 1)].get();
}

String RenderingDeviceProbe::_label_of(uint32_t p_queue, uint32_t p_seq) {
	const uint32_t id = _id_of(p_queue, p_seq);
	if (id == 0) {
		return "";
	}
	MutexLock lock(registry_mutex);
	return id <= entries.size() ? entries[id - 1].label : String("?");
}

String RenderingDeviceProbe::_describe(uint32_t p_queue, uint32_t p_seq) {
	return vformat("seq=%d frame=%d id=%d %s", p_seq, ring_frame[p_queue][p_seq & (RING_SIZE - 1)].get(), _id_of(p_queue, p_seq), _label_of(p_queue, p_seq));
}

// The workloads that were started but have not been confirmed finished: end < seq <= begin.
String RenderingDeviceProbe::_in_flight_text(uint32_t p_queue, uint32_t p_begin, uint32_t p_end) {
	String text;
	const int32_t count = (int32_t)(p_begin - p_end);
	if (count <= 0) {
		return "nothing in flight";
	}
	text = vformat("in flight (%d, oldest first; the GPU is in the first one unless they overlap): ", count);
	const int32_t shown = MIN(count, 8);
	for (int32_t i = 1; i <= shown; i++) {
		text += (i > 1 ? " ; " : "") + _describe(p_queue, p_end + (uint32_t)i);
	}
	if (count > shown) {
		text += vformat(" ; ... %d more", count - shown);
	}
	const uint32_t after = p_begin + 1;
	if (after != 0 && (int32_t)(recorded_seq[p_queue].get() - p_begin) > 0) {
		text += " ; next recorded: " + _describe(p_queue, after);
	}
	return text;
}

void RenderingDeviceProbe::_write_row(const char *p_event, uint32_t p_queue, uint32_t p_begin, uint32_t p_end, const String &p_detail) {
	MutexLock lock(file_mutex);
	if (trail.is_null()) {
		return;
	}
	const double unix_time = Time::get_singleton()->get_unix_time_from_system();
	const int milliseconds = (int)((unix_time - Math::floor(unix_time)) * 1000.0);
	const String wall = Time::get_singleton()->get_datetime_string_from_unix_time((int64_t)unix_time) + vformat(".%03dZ", milliseconds);
	const String line = vformat("%d,%s,%d,%d,%d,%d,%s,%d,%s,%s,%d,%d,%d,%s\n",
			(int64_t)OS::get_singleton()->get_ticks_usec(), wall, pid, ring_frame[p_queue][p_begin & (RING_SIZE - 1)].get(), (int)p_queue,
			_id_of(p_queue, p_begin), csv(_label_of(p_queue, p_begin)), _id_of(p_queue, p_end), csv(_label_of(p_queue, p_end)), String(p_event),
			p_begin, p_end, recorded_seq[p_queue].get(), csv(p_detail));
	trail->store_string(line);
	trail->flush();
}

void RenderingDeviceProbe::_write_markers_json() {
	MutexLock lock(registry_mutex);
	Ref<FileAccess> file = FileAccess::open(dir.path_join(itos(pid) + "-markers.json"), FileAccess::WRITE);
	if (file.is_null()) {
		return;
	}
	String text = vformat("{\"pid\":%d,\"mechanism\":%s,\"gpu\":%s,\"driver\":%s,\"entries\":[\n", pid, csv(mechanism), csv(gpu), csv(driver_info));
	for (uint32_t i = 0; i < entries.size(); i++) {
		text += vformat("%s{\"id\":%d,\"label\":%s}\n", i == 0 ? " " : ",", i + 1, csv(entries[i].label));
	}
	text += "]}\n";
	file->store_string(text);
	registry_dirty = false;
}

void RenderingDeviceProbe::_thread_func(void *p_self) {
	static_cast<RenderingDeviceProbe *>(p_self)->_run();
}

void RenderingDeviceProbe::_run() {
	uint32_t last_begin[QUEUE_COUNT] = {};
	uint32_t last_end[QUEUE_COUNT] = {};
	uint64_t last_change[QUEUE_COUNT] = {};
	uint64_t last_heartbeat[QUEUE_COUNT] = {};
	uint64_t last_stall_row[QUEUE_COUNT] = {};
	bool stall_printed[QUEUE_COUNT] = {};
	for (uint32_t q = 0; q < QUEUE_COUNT; q++) {
		last_change[q] = OS::get_singleton()->get_ticks_msec();
	}
	while (!exit_thread.is_set()) {
		OS::get_singleton()->delay_usec(20000);
		const uint64_t now = OS::get_singleton()->get_ticks_msec();
		if (lost_flag.get() == 0) {
			// D3D12: a removed device is found here (DRED text); Vulkan finds it in the queue submit and returns an empty string.
			const String removed = driver->probe_device_removed_report();
			if (!removed.is_empty()) {
				print_error("PROBE device removed: " + removed);
				on_device_lost("device removed (watchdog)");
			}
		}
		for (uint32_t q = 0; q < QUEUE_COUNT; q++) {
			const uint32_t begin = marker_memory[q * QUEUE_WORDS];
			const uint32_t end = marker_memory[q * QUEUE_WORDS + 16];
			if (begin != last_begin[q] || end != last_end[q]) {
				last_begin[q] = begin;
				last_end[q] = end;
				last_change[q] = now;
				last_heartbeat[q] = now;
				stall_printed[q] = false;
				_write_row("change", q, begin, end, "");
			} else if (now - last_heartbeat[q] >= 1000) {
				last_heartbeat[q] = now;
				_write_row("heartbeat", q, begin, end, "");
			}
			// Work was recorded that the GPU has not retired and nothing moved for half a second: a stall (not yet a lost device).
			if ((int32_t)(recorded_seq[q].get() - end) > 0 && now - last_change[q] > 500 && now - last_stall_row[q] >= 500) {
				last_stall_row[q] = now;
				const String text = _in_flight_text(q, begin, end);
				_write_row("STALL", q, begin, end, text);
				if (!stall_printed[q]) {
					stall_printed[q] = true;
					print_error(vformat("PROBE STALL queue %d (%s): no marker moved for %d ms. begin=%d end=%d recorded=%d. %s", (int)q, queue_name(q), (int)(now - last_change[q]), begin, end, recorded_seq[q].get(), text));
				}
			}
		}
		if (registry_dirty && now - last_marker_json_ms >= 1000) {
			last_marker_json_ms = now;
			_write_markers_json();
		}
	}
}

// Prints, to the engine log (which is flushed for error lines), the workloads that were sent to the GPU and never
// executed ("started, not finished" and "sent, not started") and the ones that did execute, each with its name.
void RenderingDeviceProbe::_print_lost_report(uint32_t p_queue, uint32_t p_begin, uint32_t p_end, const char *p_where) {
	const uint32_t recorded = recorded_seq[p_queue].get();
	print_error(vformat("PROBE LOST queue %d (%s) at %s: GPU reached seq %d (begin marker), finished seq %d (end marker), CPU recorded up to seq %d; frame %d.",
			(int)p_queue, queue_name(p_queue), p_where, p_begin, p_end, recorded, ring_frame[p_queue][p_begin & (RING_SIZE - 1)].get()));
	const int32_t started = (int32_t)(p_begin - p_end);
	const int32_t sent = (int32_t)(recorded - p_begin);
	print_error(vformat("PROBE LOST queue %d: NOT EXECUTED = %d started but not finished (the GPU is stuck in the first of these), %d sent but never started.", (int)p_queue, MAX(started, 0), MAX(sent, 0)));
	uint32_t listed = 0;
	for (int32_t i = 1; i <= started && listed < 64; i++, listed++) {
		print_error(vformat("PROBE LOST queue %d STARTED-NOT-FINISHED: %s", (int)p_queue, _describe(p_queue, p_end + (uint32_t)i)));
	}
	for (int32_t i = 1; i <= sent && listed < 64; i++, listed++) {
		print_error(vformat("PROBE LOST queue %d SENT-NOT-STARTED: %s", (int)p_queue, _describe(p_queue, p_begin + (uint32_t)i)));
	}
	if (started + sent > 64) {
		print_error(vformat("PROBE LOST queue %d: ... %d more not shown", (int)p_queue, started + sent - 64));
	}
	for (uint32_t i = 0; i < 24 && i <= p_end && p_end - i != 0; i++) {
		print_error(vformat("PROBE LOST queue %d EXECUTED (newest first): %s", (int)p_queue, _describe(p_queue, p_end - i)));
	}
}

void RenderingDeviceProbe::on_device_lost(const char *p_where) {
	if (lost_flag.get() != 0) {
		return;
	}
	lost_flag.set(1);
	for (uint32_t q = 0; q < QUEUE_COUNT; q++) {
		const uint32_t begin = marker_memory[q * QUEUE_WORDS];
		const uint32_t end = marker_memory[q * QUEUE_WORDS + 16];
		_write_row("HANG", q, begin, end, String("device lost at ") + p_where + ": " + _in_flight_text(q, begin, end));
		_print_lost_report(q, begin, end, p_where);
	}
	_write_markers_json();
}

bool RenderingDeviceProbe::selftest_take(const String &p_label) {
	if (selftest_label.is_empty() || selftest_fired.get() != 0) {
		return false;
	}
	bool match = p_label == selftest_label;
	if (!match && selftest_label.ends_with("*")) {
		match = p_label.begins_with(selftest_label.left(selftest_label.length() - 1));
	}
	if (!match || OS::get_singleton()->get_ticks_msec() - start_msec < (uint64_t)selftest_delay_seconds * 1000) {
		return false;
	}
	selftest_fired.set(1);
	return true;
}

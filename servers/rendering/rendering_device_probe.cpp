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
RenderingDeviceProbe *RenderingDeviceProbe::singleton = nullptr;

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
} // namespace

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

uint32_t RenderingDeviceProbe::register_workload(const char *p_label, const char *p_type) {
	const char *label = p_label != nullptr ? p_label : "(no label)";
	const uint64_t label_hash = fnv(fnv(14695981039346656037ULL, label), p_type);
	uint32_t id = 0;
	{
		MutexLock lock(registry_mutex);
		const uint32_t ordinal = ordinals[label_hash]++;
		const uint64_t key = (label_hash ^ ((uint64_t)ordinal * 0x9E3779B97F4A7C15ULL)) + ordinal;
		HashMap<uint64_t, uint32_t>::Iterator found = key_to_id.find(key);
		if (found) {
			id = found->value;
		} else {
			Entry entry;
			entry.label = String::utf8(label) + "|" + String(p_type) + "#" + itos(ordinal);
			entries.push_back(entry);
			id = entries.size();
			key_to_id.insert(key, id);
			registry_dirty = true;
		}
	}
	const uint32_t seq = recorded_seq.increment();
	ring_id[seq & (RING_SIZE - 1)].set(id);
	ring_frame[seq & (RING_SIZE - 1)].set(frame.get());
	return seq;
}

uint32_t RenderingDeviceProbe::_id_of(uint32_t p_seq) const {
	return p_seq == 0 ? 0 : ring_id[p_seq & (RING_SIZE - 1)].get();
}

String RenderingDeviceProbe::_label_of(uint32_t p_seq) {
	const uint32_t id = _id_of(p_seq);
	if (id == 0) {
		return "";
	}
	MutexLock lock(registry_mutex);
	return id <= entries.size() ? entries[id - 1].label : String("?");
}

String RenderingDeviceProbe::_describe(uint32_t p_seq) {
	return vformat("seq=%d frame=%d id=%d %s", p_seq, ring_frame[p_seq & (RING_SIZE - 1)].get(), _id_of(p_seq), _label_of(p_seq));
}

// The workloads that were started but have not been confirmed finished: end < seq <= begin.
String RenderingDeviceProbe::_in_flight_text(uint32_t p_begin, uint32_t p_end) {
	String text;
	const int32_t count = (int32_t)(p_begin - p_end);
	if (count <= 0) {
		return "nothing in flight";
	}
	text = vformat("in flight (%d, oldest first; the GPU is in the first one unless they overlap): ", count);
	const int32_t shown = MIN(count, 8);
	for (int32_t i = 1; i <= shown; i++) {
		text += (i > 1 ? " ; " : "") + _describe(p_end + (uint32_t)i);
	}
	if (count > shown) {
		text += vformat(" ; ... %d more", count - shown);
	}
	const uint32_t after = p_begin + 1;
	if (after != 0 && (int32_t)(recorded_seq.get() - p_begin) > 0) {
		text += " ; next recorded: " + _describe(after);
	}
	return text;
}

void RenderingDeviceProbe::_write_row(const char *p_event, uint32_t p_begin, uint32_t p_end, const String &p_detail) {
	MutexLock lock(file_mutex);
	if (trail.is_null()) {
		return;
	}
	const double unix_time = Time::get_singleton()->get_unix_time_from_system();
	const int milliseconds = (int)((unix_time - Math::floor(unix_time)) * 1000.0);
	const String wall = Time::get_singleton()->get_datetime_string_from_unix_time((int64_t)unix_time) + vformat(".%03dZ", milliseconds);
	const String line = vformat("%d,%s,%d,%d,0,%d,%s,%d,%s,%s,%d,%d,%d,%s\n",
			(int64_t)OS::get_singleton()->get_ticks_usec(), wall, pid, ring_frame[p_begin & (RING_SIZE - 1)].get(),
			_id_of(p_begin), csv(_label_of(p_begin)), _id_of(p_end), csv(_label_of(p_end)), String(p_event),
			p_begin, p_end, recorded_seq.get(), csv(p_detail));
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
	uint32_t last_begin = 0;
	uint32_t last_end = 0;
	uint64_t last_change = OS::get_singleton()->get_ticks_msec();
	uint64_t last_heartbeat = 0;
	uint64_t last_stall_row = 0;
	while (!exit_thread.is_set()) {
		OS::get_singleton()->delay_usec(20000);
		const uint32_t begin = marker_memory[0];
		const uint32_t end = marker_memory[16];
		const uint64_t now = OS::get_singleton()->get_ticks_msec();
		if (begin != last_begin || end != last_end) {
			last_begin = begin;
			last_end = end;
			last_change = now;
			last_heartbeat = now;
			_write_row("change", begin, end, "");
		} else if (now - last_heartbeat >= 1000) {
			last_heartbeat = now;
			_write_row("heartbeat", begin, end, "");
		}
		// Work was recorded that the GPU has not retired and nothing moved for half a second: a stall (not yet a lost device).
		if ((int32_t)(recorded_seq.get() - end) > 0 && now - last_change > 500 && now - last_stall_row >= 500) {
			last_stall_row = now;
			_write_row("STALL", begin, end, _in_flight_text(begin, end));
		}
		if (registry_dirty && now - last_marker_json_ms >= 1000) {
			last_marker_json_ms = now;
			_write_markers_json();
		}
	}
}

void RenderingDeviceProbe::on_device_lost(const char *p_where) {
	if (lost_flag.get() != 0) {
		return;
	}
	lost_flag.set(1);
	const uint32_t begin = marker_memory[0];
	const uint32_t end = marker_memory[16];
	_write_row("HANG", begin, end, String("device lost at ") + p_where + ": " + _in_flight_text(begin, end));
	_write_markers_json();
}

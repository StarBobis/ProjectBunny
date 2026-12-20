"""ProjectBunny DX12 MCP over stdio and the local DX12 render pipe."""

import argparse
from collections import defaultdict
import base64
from importlib.util import module_from_spec, spec_from_file_location
import json
from pathlib import Path
import re
import sys

from dx12_minidump import Minidump

_spec = spec_from_file_location("projectbunny_mcp_bridge", Path(__file__).with_name("dx11-mcp.py"))
bridge = module_from_spec(_spec)
_spec.loader.exec_module(bridge)
integer, choice, string = bridge.integer, bridge.choice, bridge.string
CHUNK = 24 * 1024
BOOL = {"type": "boolean"}
CRASH_DUMP = re.compile(r"(?:(?:d3d12|dx12)_crash_[0-9]{8}-[0-9]{6}|3DM-[0-9]{14})\.dmp")


def page(items, offset, limit):
    return {"items": items[offset:offset + limit], "total": len(items),
            "next_offset": min(len(items), offset + limit)}


def resource_key(value):
    return value.lower().removeprefix("0x").lstrip("0") if value else ""


def safe_file(root, name):
    target = (root / name).resolve()
    if not target.is_relative_to(root.resolve()) or not target.is_file():
        raise ValueError("File is unavailable in the selected artifact directory.")
    return target


def artifact_file(root, name):
    if Path(name).name == name and (root / "deduped" / name).is_file():
        return safe_file(root, f"deduped/{name}")
    return safe_file(root, name)


def file_bytes(path, offset, length):
    with path.open("rb") as stream:
        size = stream.seek(0, 2)
        if offset > size:
            raise ValueError("Offset exceeds file size.")
        stream.seek(offset)
        data = stream.read(length)
    return {"name": path.name, "offset": offset, "next_offset": offset + len(data), "total_bytes": size,
            "bytes_base64": base64.b64encode(data).decode("ascii")}


def read_manifest(root):
    with safe_file(root, "log.jsonl").open(encoding="utf-8-sig", errors="replace") as stream:
        for line in stream:
            try:
                yield json.loads(line)
            except json.JSONDecodeError:
                # Older and in-progress captures may have partial diagnostic lines.
                continue


def range_overlap(offset, length, event):
    return not length or not event["bytes"] or (
        offset < event["offset"] + event["bytes"] and event["offset"] < offset + length)


def source_range(offset, length, event):
    if not length or not event["bytes"]:
        return event["source_offset"], event["bytes"]
    start = max(offset, event["offset"])
    end = min(offset + length, event["offset"] + event["bytes"])
    return event["source_offset"] + start - event["offset"], end - start


class Dx12Pipe(bridge.Pipe):
    prefix = "ProjectBunny-DX12-"
    backend = "DX12"


class Dx12Bridge(bridge.Bridge):
    backend = "dx12"
    pipe_class = Dx12Pipe

    def __init__(self, pid, output_dir, crash_dir=None):
        self.last_status = {}
        self.crash_dir = crash_dir
        super().__init__(pid, output_dir)

    def _register(self):
        offset = integer("Byte or record offset.")
        length = integer("Chunk length in bytes.", 1, 60 * 1024)
        limit = integer("Page size.", 1, 128)
        name = string("Name from the corresponding catalog.")
        trace_id = integer("ID from resource_trace.", 1, bridge.ANY)
        event = integer("Event number from resource_trace_list.", 1)
        selector = {
            "call_index": integer("Serial from the frame analysis manifest.", 1, bridge.ANY),
            "draw": integer("DX12 draw ID.", 1, bridge.ANY),
            "dispatch": integer("DX12 dispatch ID.", 1, bridge.ANY),
            "hash": string("Native Hunting, resource, descriptor or file hash."),
            "kind": string("Binding role or descriptor kind, such as IB, VB, CBV, SRV or UAV."),
            "slot": integer("IA slot or shader register.", 0, 65535),
            "resource": string("Resource address from a binding or trace event."),
        }
        self.add("discover", "List live DX12 process instances.", self.discover, pipe=False)
        self.add("status", "Read live frame, Hunting, configuration and dump state.", self.status)
        self.add("stage_gates", "Read requested and effective switches from [DX12Gates].",
                 lambda p: p.request("STAGE_GATES"))
        self.add("recording_variants", "Read or switch independent recording optimizations for paired measurements.",
                 lambda p, mask=None: p.request("RECORDING_VARIANTS", *([] if mask is None else [mask])),
                 {"mask": integer("Bits 1 prepared variables, 2 native binding plans, 4 combined barrier and cache experiment, 8 mod variant, 16 barrier batch, 32 wrapper cache, 64 repeat earlier recording work, 128 interpret compute actions, 256 reinsert buffer state, 512 interpret grouped conditions, 1024 look up barrier resources in the wrapper registry.", 0, 2047)})
        self.add("hotkeys", "List built-ins and paginated namespaced mod triggers.", self.hotkeys, {"offset": offset})
        self.add("hotkey", "Invoke a native or mod action. F8 through F12 are also accepted.",
                 self.hotkey, {"action": name, "phase": choice("Action phase.", "tap", "press", "release"),
                               "trigger": integer("Zero-based mod trigger index."), "confirm_wipe": BOOL}, ("action",))
        self.add("reload", "Reload the active configuration and refresh resident runtime state.",
                 lambda p: self.hotkey(p, "reload_config"))
        self.add("hunting", "Read live Hunting overlay state.", lambda p: p.request("HUNTING"))
        self.add("profiling", "Read the latest performance HUD report.", lambda p: p.request("PROFILE"))
        self.add("command_lists", "List loaded INI command lists.", lambda p, offset=0: p.request("COMMAND_LISTS", offset),
                 {"offset": offset})
        self.add("command_list", "Read a loaded INI command list and its ordered actions.",
                 lambda p, name, offset=0: p.request("COMMAND_LIST", name, offset),
                 {"name": name, "offset": offset}, ("name",))
        self.add("custom_buffers", "List declared mod resources and initialized buffer metadata.",
                 lambda p, offset=0: p.request("MOD_RESOURCES", offset), {"offset": offset})
        self.add("custom_buffer", "Read resident mod buffer bytes available in the DX12 content cache.",
                 lambda p, name, offset=0, length=CHUNK: self.blob(p.request("CUSTOM_BUFFER", name, offset, length)),
                 {"name": name, "offset": offset, "length": length}, ("name",))
        live_selection = {
            "call": choice("Application command.", "draw", "draw_indexed", "dispatch"),
            "slot": integer("VB slot or shader register.", 0, 65535),
            "space": integer("Shader register space."),
            "ordinal": integer("Select the Nth matching call with a usable binding.", 1),
            "frames": integer("Maximum Presents to search.", 1, 300),
            "command_list": string("Optional command-list address from the trace."),
            "resource": string("Optional resource address from a previous capture."),
            "shader": string("Optional shader hash from the timeline."),
            "elements": integer("Match vertex/index count or group count X.", 1),
        }
        self.add("live_capture", "Record a GPU copy around a matching draw or dispatch on its command list.",
                 self.live_capture, {**live_selection, "kind": choice("Buffer binding.", "ib", "vb", "cbv", "srv", "uav"),
                                     "phase": choice("Capture phase.", "before", "after", "both"),
                                     "offset": offset, "length": integer("Bytes from the binding.", 0, 16 * 1024 * 1024),
                                     "indexed_range": BOOL}, ("call", "kind"))
        self.add("gpu_readback", "Schedule a separate GPU buffer copy by live GPU virtual address.",
                 lambda p, gpu_address, length: p.request("LIVE_BUFFER", gpu_address, length),
                 {"gpu_address": string("Live GPU virtual address in hex."), "length": integer("Byte count.", 1, 16 * 1024 * 1024)},
                 ("gpu_address", "length"))
        self.add("texture_dhash", "Sample one live Texture2D SRV using the DX11 dHash shader.",
                 self.texture_dhash, {**live_selection, "mip_min": integer("Preferred minimum mip dimension.", 0, 32768)},
                 ("call", "slot"))
        live_id = integer("Live GPU capture ID.", 1, bridge.ANY)
        self.add("live_capture_status", "Poll a draw/dispatch capture, GPU readback or dHash result.",
                 lambda p, capture_id: p.request("LIVE_STATUS", capture_id), {"capture_id": live_id}, ("capture_id",))
        self.add("live_capture_cancel", "Cancel pending result delivery.",
                 lambda p, capture_id: p.request("LIVE_CANCEL", capture_id), {"capture_id": live_id}, ("capture_id",))
        self.add("live_capture_bytes", "Read a bounded byte chunk from the GPU capture.",
                 self.live_capture_bytes, {"capture_id": live_id, "phase": choice("Capture phase.", "before", "after"),
                                           "offset": offset, "length": length}, ("capture_id", "phase"))
        self.add("frame_timeline", "Page F8 draw and dispatch order with bound resource references, shader usage and targets.",
                 self.frame_timeline, {"offset": offset, "limit": limit, "command_list": name})
        self.add("draw_plan", "Identify indexed F8 passes and produce selectors for one IB and index range.",
                 self.draw_plan, {"hash": name, "first_index": integer("Original first index.", 0, 2**32-1),
                                  "index_count": integer("Original index count.", 1, 2**32-1), "slot": integer("Pixel SRV slot.", 0, 65535),
                                  "trace_id": trace_id}, ("hash", "first_index", "index_count"))
        self.add("command_list_execution", "Read a submitted command list instance from a resource trace.",
                 self.command_list_execution, {"trace_id": trace_id, "submission": event, "offset": offset,
                                               "limit": limit}, ("trace_id", "submission"))
        self.add("capture", "Arm native single-frame analysis. Use metadata_only for a timeline without GPU file copies.",
                 self.capture, {**selector, "metadata_only": BOOL})
        self.add("capture_status", "Read the latest frame capture state and identify matching bindings.",
                 self.capture_status, {**selector, "offset": offset, "limit": limit})
        self.add("capture_cancel", "Cancel active native frame capture.", lambda p: p.request("CAPTURE_CANCEL"))
        self.add("calls", "Page recorded draw/dispatch calls, optionally selecting a command list.",
                 self.calls, {"command_list": name, "offset": offset, "limit": limit})
        self.add("bindings", "Select rendered IB/VB/SRV/UAV/CBV and other bindings by call, hash or resource.",
                 self.bindings, {**selector, "offset": offset, "limit": limit})
        self.add("capture_bytes", "Read a chunk of a captured resource file, including DDS and buffer bytes.",
                 self.frame_analysis_read, {"name": name, "offset": offset, "length": length}, ("name",))
        self.add("capture_save", "Copy a captured resource to a new file in the bridge output directory.",
                 self.capture_save, {"name": name}, ("name",))
        self.add("frame_analysis_files", "List current native F8 capture artifacts.", self.frame_analysis_files,
                 {"offset": offset, "limit": limit})
        self.add("frame_analysis_read", "Read a chunk of a native F8 artifact.", self.frame_analysis_read,
                 {"name": name, "offset": offset, "length": length}, ("name",))
        self.add("shaders", "List F9 shader dumps and ShaderFixes binaries.",
                 self.shaders, {"offset": offset, "limit": limit})
        self.add("shader", "Read a shader dump, disassembly, or compiled ShaderFixes binary.", self.shader,
                 {"name": name, "offset": offset, "length": length}, ("name",))
        self.add("resource_trace", "Observe CPU resource calls, recordings and submissions for a bounded number of Presents.",
                 lambda p, frames=30, stacks=True, samples=False: p.request("TRACE_ARM", frames, int(stacks), int(samples)),
                 {"frames": integer("Number of Presents to observe.", 1, 300), "stacks": BOOL, "samples": BOOL})
        self.add("resource_trace_status", "Read trace progress and dropped event count.", lambda p: p.request("TRACE_STATUS"))
        self.add("gpu_timeline", "Record hardware GPU timestamps for command entries, queue packets and optional Fence waits.",
                 lambda p, frames=2, waits=True: p.request("GPU_TIMELINE_ARM", frames, int(waits)),
                 {"frames": integer("Presents to instrument.", 1, 4), "waits": BOOL})
        self.add("gpu_timeline_status", "Read GPU timeline coverage and check whether timestamp readback finished.",
                 lambda p: p.request("GPU_TIMELINE_STATUS"))
        self.add("gpu_timeline_stop", "Stop instrumenting new work and preserve the GPU timeline.",
                 lambda p: p.request("GPU_TIMELINE_STOP"))
        self.add("gpu_timeline_events", "Page GPU command, queue packet and Fence wait intervals.",
                 lambda p, trace_id, offset=0: p.request("GPU_TIMELINE_EVENTS", trace_id, offset),
                 {"trace_id": trace_id, "offset": offset}, ("trace_id",))
        probe_id = integer("Skin probe ID from skin_probe.", 0, bridge.ANY)
        self.add("skin_probe", "Arm a multi-frame runtime skinning lineage probe (works with descriptor_native_palette_views=1).",
                 lambda p, frames=2: p.request("SKIN_PROBE_ARM", frames),
                 {"frames": integer("Number of Presents to capture.", 1, 8)})
        self.add("skin_probe_status", "Read runtime skinning probe status and summary counts.",
                 lambda p: p.request("SKIN_PROBE_STATUS"))
        self.add("skin_probe_results", "Page runtime skinning probe preskins, draws, or static shader resource layouts.",
                 lambda p, probe_id=0, section="draws", offset=0: p.request("SKIN_PROBE_RESULTS", probe_id, section, offset),
                 {"probe_id": probe_id, "section": choice("Result section.", "preskins", "draws", "shaders"), "offset": offset})
        self.add("skin_probe_clear", "Clear stored runtime skinning probe results and disarm if active.",
                 lambda p: p.request("SKIN_PROBE_CLEAR"))
        self.add("submit_wake_trace", "Trace CPU thread waits, matching signal calls, and D3D12 queue calls. TIMING builds only.",
                 lambda p, thread="SRPSubmitThread", duration_ms=4000, cpu_stages=False, descriptor_details=False, worker="", handoff="":
                     p.request("SUBMIT_WAKE_ARM", thread, duration_ms,
                               *([int(cpu_stages), int(descriptor_details), worker, handoff] if handoff else
                                 [int(cpu_stages), int(descriptor_details), worker] if descriptor_details or worker else
                                 ([1] if cpu_stages else []))),
                 {"thread": name, "duration_ms": integer("Capture duration in milliseconds.", 250, 10000),
                  "cpu_stages": BOOL, "descriptor_details": BOOL,
                  "worker": {"type": "string", "maxLength": 1024,
                             "description": "Thread name or # followed by its Windows thread ID. Leave empty to disable samples."},
                  "handoff": {"type": "string", "maxLength": 1024,
                              "description": "Additional wait thread by name or #ID. Also records CPU Fence event registrations and signal-side CPU time."}})
        self.add("submit_wake_status", "Read submit wake trace progress and the waited object type.", lambda p: p.request("SUBMIT_WAKE_STATUS"))
        self.add("timing_background", "Read or switch TIMING per-call counters when the HUD is off.",
                 lambda p, enabled=None: p.request("TIMING_BACKGROUND", *([] if enabled is None else [int(enabled)])),
                 {"enabled": BOOL})
        self.add("submit_wake_stop", "Stop tracing and keep the captured events.", lambda p: p.request("SUBMIT_WAKE_STOP"))
        self.add("submit_wake_events", "Page the completed wake trace with QPC timestamps, thread names and stack module offsets.",
                 lambda p, trace_id, offset=0: p.request("SUBMIT_WAKE_EVENTS", trace_id, offset),
                 {"trace_id": trace_id, "offset": offset}, ("trace_id",))
        self.add("submit_worker_samples", "Page opt-in instruction samples from the named render worker.",
                 lambda p, trace_id, offset=0: p.request("SUBMIT_WORKER_SAMPLES", trace_id, offset),
                 {"trace_id": trace_id, "offset": offset}, ("trace_id",))
        self.add("resource_trace_cancel", "End recording and retain the evidence collected so far.", lambda p: p.request("TRACE_CANCEL"))
        self.add("resource_trace_list", "Page recorded API events. Replayed command lists have a submission reference.",
                 lambda p, trace_id, offset=0: p.request("TRACE_LIST", trace_id, offset),
                 {"trace_id": trace_id, "offset": offset}, ("trace_id",))
        self.add("resource_trace_event", "Read one command-list or CPU upload event.", self.trace_event,
                 {"trace_id": trace_id, "event": event}, ("trace_id", "event"))
        self.add("resource_trace_bytes", "Read an opt-in CPU upload byte sample.",
                 lambda p, trace_id, event: self.blob(p.request("TRACE_BYTES", trace_id, event)),
                 {"trace_id": trace_id, "event": event}, ("trace_id", "event"))
        self.add("resource_trace_chain", "Trace a captured draw/dispatch binding to candidate GPU producers, CPU uploads and earlier API calls.",
                 self.trace_chain, {"trace_id": trace_id, "call_index": selector["call_index"], "event": event,
                                    "resource": selector["resource"], "offset": offset, "length": integer("Resource byte length.")},
                 ("trace_id",))
        self.add("monitor_start", "Arm independent startup, crash, stall and log capture. Debug is the most verbose level.",
                 self.monitor.start, {"target_exe": name, "level": choice("Log verbosity.", "warning", "info", "debug"),
                                      "stall_ms": integer("Stall threshold in milliseconds.", 2000, 120000)}, pipe=False)
        self.add("monitor_poll", "Read retained diagnostic records and process state, including after a stall or exit.",
                 self.monitor.poll, {"after_seq": integer("Last monitor sequence seen.", 0, bridge.ANY),
                                     "limit": limit, "wait_ms": integer("Wait for records.", 0, 10000),
                                     "pid": integer("Process ID filter.", 1)}, pipe=False)
        self.add("monitor_stop", "Stop collecting diagnostic records and keep the current history.",
                 self.monitor.stop, pipe=False)
        self.add("log_tail", "Read the main log or crash report without going through Present.",
                 self.log_tail, {"pid": integer("Monitored process ID.", 1), "target_id": name,
                                 "name": name, "length": length}, pipe=False)
        dump_source = {"pid": integer("Previously observed process ID.", 1), "target_id": name,
                       "directory": string("Local directory containing the DX12 crash dumps.")}
        dump = {**dump_source, "name": string("Timestamped DX12 dump name. Defaults to the newest dump.")}
        self.add("crash_dumps", "List retained DX12 minidumps, including after the game process exits.",
                 self.crash_dumps, {**dump_source, "offset": offset, "limit": limit}, pipe=False)
        self.add("crash_dump_state", "Read the saved exception, registers, threads and loaded modules.",
                 self.crash_dump_state, {**dump, "thread_id": integer("Thread to inspect. Defaults to the exception thread.", 1),
                                         "offset": offset, "limit": limit}, pipe=False)
        self.add("crash_dump_regions", "List captured address ranges or recorded virtual memory mappings.",
                 self.crash_dump_regions, {**dump, "view": choice("Memory view.", "captured", "virtual"),
                                           "offset": offset, "limit": limit}, pipe=False)
        self.add("crash_dump_read", "Read saved bytes at a virtual address in a crash dump.",
                 self.crash_dump_read, {**dump, "address": string("Virtual address in hexadecimal."),
                                        "length": length}, ("address", "length"), pipe=False)

    def status(self, pipe):
        status = pipe.request("STATUS")
        self.last_status[status["target_id"]] = status
        return status

    def hotkey(self, pipe, action, phase="tap", trigger=0, confirm_wipe=False):
        result = pipe.request("KEY", action, phase, trigger, int(confirm_wipe), timeout=30)
        if "target_id" in result:
            self.last_status[result["target_id"]] = result
        return result

    @staticmethod
    def hotkeys(pipe, offset=0):
        return pipe.request("HOTKEYS", offset)

    @staticmethod
    def blob(data):
        return {"bytes": len(data), "bytes_base64": base64.b64encode(data).decode("ascii")}

    @staticmethod
    def live_capture(pipe, call, kind, slot=0, space=0, ordinal=1, frames=30, phase="both", offset=0,
                     length=0, command_list="0", resource="0", shader="0", elements=0, indexed_range=False,
                     mip_min=256):
        return pipe.request("LIVE_ARM", call, kind, slot, space, ordinal, frames, phase, offset, length,
                            command_list, resource, shader, elements, int(indexed_range), mip_min)

    def texture_dhash(self, pipe, **selector):
        return self.live_capture(pipe, kind="texture", phase="before", **selector)

    def live_capture_bytes(self, pipe, capture_id, phase, offset=0, length=CHUNK):
        block = pipe.request("LIVE_BYTES", capture_id, int(phase == "after"), offset, length)
        return {"capture_id": capture_id, "phase": phase, "offset": offset,
                "next_offset": offset + len(block), **self.blob(block)}

    def frame_timeline(self, pipe, offset=0, limit=16, command_list=None):
        root = self.frame_root(pipe)
        calls = []
        bindings = defaultdict(list)
        usage = defaultdict(int)
        for row in read_manifest(root):
            if row.get("type") in ("call.draw", "call.dispatch"):
                if command_list and resource_key(row.get("cmdlist")) != resource_key(command_list):
                    continue
                calls.append(row)
                for stage in ("vs", "ps", "cs"):
                    value = row.get(stage)
                    if value and value != "-":
                        usage[(stage, value)] += 1
            elif row.get("func") in ("BindIA", "BindResource"):
                index = row.get("call_index")
                if index is not None:
                    bindings[index].append(row)
        calls.sort(key=lambda row: row["call_index"])
        result = page(calls, offset, limit)
        for item in result["items"]:
            resources = bindings[item["call_index"]]
            item["binding_count"] = len(resources)
            item["bindings"] = [{key: row[key] for key in
                ("kind", "role", "slot", "space", "reg", "bind", "resource", "offset", "bytes",
                 "file", "hash", "producer_call_index") if key in row} for row in resources[:32]]
        result["shader_call_associations"] = [
            {"stage": stage, "hash": shader, "calls": count}
            for (stage, shader), count in sorted(usage.items(), key=lambda item: (-item[1], item[0]))[:64]]
        result["shader_count"] = len(usage)
        return result

    def draw_plan(self, pipe, hash, first_index, index_count, slot=3, trace_id=None):
        events = []
        if trace_id is not None:
            state = pipe.request("TRACE_STATUS")
            if state["trace_id"] != trace_id or state["state"] == "recording":
                raise ValueError("Use a completed or cancelled trace ID.")
            while len(events) < state["events"]:
                batch = pipe.request("TRACE_LIST", trace_id, len(events))["events"]
                if not batch:
                    raise ValueError("The submission trace expired while reading it.")
                events.extend(batch)
        return build_draw_plan(self.frame_root(pipe), hash, first_index, index_count, slot, events)

    def command_list_execution(self, pipe, trace_id, submission, offset=0, limit=32):
        marker = self.trace_event(pipe, trace_id, submission)
        if marker["kind"] != "submit":
            raise ValueError("Select a submit event from the resource trace.")
        items = []
        cursor = submission
        while True:
            batch = pipe.request("TRACE_LIST", trace_id, cursor)
            for event in batch["events"]:
                if event["submission"] != submission:
                    return {"submit": marker, **page(items, offset, limit)}
                items.append(event)
            if cursor == batch["next_offset"] or batch["next_offset"] >= batch["total"]:
                return {"submit": marker, **page(items, offset, limit)}
            cursor = batch["next_offset"]

    def capture(self, pipe, metadata_only=False, **selector):
        result = pipe.request("FRAME_METADATA") if metadata_only else self.hotkey(pipe, "analyse_frame")
        capture_id = Path(result["frame_analysis_path"]).name
        pipe.capture_selector = (capture_id, selector)
        return {"capture_id": capture_id, "state": "pending", "selector": selector}

    def capture_status(self, pipe, offset=0, limit=32, **selector):
        status = self.status(pipe)
        path = status["frame_analysis_path"]
        if not path or status["frame_analysis_active"]:
            return {"capture_id": Path(path).name if path else None,
                    "state": "pending" if status["frame_analysis_active"] else "idle"}
        root = Path(path)
        previous_id, previous_selector = getattr(pipe, "capture_selector", (None, {}))
        selection = selector or (previous_selector if previous_id == root.name else {})
        complete = next((row for row in read_manifest(root) if row.get("func") in
                         ("FrameAnalysisComplete", "McpCaptureCancelled")), None) if (root / "log.jsonl").is_file() else None
        if not complete or complete["func"] == "McpCaptureCancelled":
            return {"capture_id": root.name, "state": "cancelled" if complete else "incomplete"}
        result = self.find_bindings(root, offset, limit, selection) if selection else {"path": path}
        return {"capture_id": root.name, "state": "ready", "summary": complete, **result}

    def frame_root(self, pipe):
        status = self.status(pipe)
        path = status["frame_analysis_path"]
        if not path or status["frame_analysis_active"]:
            raise ValueError("Wait for native F8 frame analysis to finish.")
        return Path(path)

    def calls(self, pipe, offset=0, limit=32, command_list=None):
        calls = [row for row in read_manifest(self.frame_root(pipe))
                 if row.get("type") in ("call.draw", "call.dispatch") and (
                     not command_list or resource_key(row.get("cmdlist")) == resource_key(command_list))]
        return page(calls, offset, limit)

    @staticmethod
    def find_bindings(root, offset, limit, selector):
        rows = list(read_manifest(root))
        call_ids = {row["call_index"] for row in rows if row.get("type") in ("call.draw", "call.dispatch")
                    and ("draw" not in selector or row.get("draw_id") == selector["draw"])
                    and ("dispatch" not in selector or row.get("dispatch_id") == selector["dispatch"])}
        items = []
        for row in rows:
            if row.get("func") not in ("BindIA", "BindResource"):
                continue
            call = row.get("call_index")
            if ("draw" in selector or "dispatch" in selector) and call not in call_ids:
                continue
            if "call_index" in selector and call != selector["call_index"]:
                continue
            if "kind" in selector and selector["kind"].casefold() != (row.get("role") or row.get("kind", "")).casefold():
                continue
            if "slot" in selector and row.get("slot", row.get("reg")) != selector["slot"]:
                continue
            if "resource" in selector and resource_key(row.get("resource")) != resource_key(selector["resource"]):
                continue
            if "hash" in selector and resource_key(selector["hash"]) not in {
                    resource_key(row.get(key)) for key in ("hash", "hunt_hash", "file_hash", "content_hash", "descriptor_hash")}:
                continue
            if row.get("file"):
                name = row["file"]
                if (root / name).is_file():
                    row["artifact"] = name
                elif Path(name).name == name and (root / "deduped" / name).is_file():
                    row["artifact"] = f"deduped/{name}"
            items.append(row)
        return page(items, offset, limit)

    def bindings(self, pipe, offset=0, limit=32, **selector):
        return self.find_bindings(self.frame_root(pipe), offset, limit, selector)

    def frame_analysis_files(self, pipe, offset=0, limit=32):
        root = self.frame_root(pipe)
        items = sorted(path.relative_to(root).as_posix() for path in root.rglob("*") if path.is_file())
        return page(items, offset, limit)

    def frame_analysis_read(self, pipe, name, offset=0, length=CHUNK):
        return file_bytes(artifact_file(self.frame_root(pipe), name), offset, length)

    def capture_save(self, pipe, name):
        source = artifact_file(self.frame_root(pipe), name)
        self.output_dir.mkdir(parents=True, exist_ok=True)
        from tempfile import NamedTemporaryFile
        from shutil import copyfileobj
        with source.open("rb") as data, NamedTemporaryFile(
                prefix=f"dx12-{source.stem}-", suffix=source.suffix,
                dir=self.output_dir, delete=False) as output:
            copyfileobj(data, output)
        return {"path": output.name, "bytes": source.stat().st_size}

    def shader_root(self, pipe):
        status = self.status(pipe)
        if "shader_fixes_path" not in status:  # Older proxy DLLs use this fixed directory.
            return Path(status["module"]).parent / "ShaderFixes"
        return Path(status["shader_fixes_path"]) if status["shader_fixes_path"] else None

    def shaders(self, pipe, offset=0, limit=32):
        root = self.shader_root(pipe)
        if root is None:
            return page([], offset, limit)
        names = sorted(path.name for path in root.glob("*.bin")
                       if path.is_file() and self.shader_name.fullmatch(path.name))
        return page(names, offset, limit)

    shader_name = re.compile(r"[0-9a-f]{16}-[a-z]+(?:\.bin|_replace\.bin|\.asm\.txt)", re.IGNORECASE | re.ASCII)

    def shader(self, pipe, name, offset=0, length=CHUNK):
        if not self.shader_name.fullmatch(name):
            raise ValueError("Select a shader .bin, _replace.bin, or .asm.txt file.")
        root = self.shader_root(pipe)
        if root is None:
            raise ValueError("The shader override directory is disabled.")
        return file_bytes(safe_file(root, name), offset, length)

    @staticmethod
    def trace_event(pipe, trace_id, event):
        data = pipe.request("TRACE_LIST", trace_id, event - 1)["events"]
        if not data:
            raise ValueError("Unknown trace event.")
        return data[0]

    def trace_chain(self, pipe, trace_id, call_index=None, event=None, resource=None, offset=0, length=0):
        state = pipe.request("TRACE_STATUS")
        if state["trace_id"] != trace_id or state["state"] == "recording":
            raise ValueError("Use a completed or cancelled trace ID.")
        events = []
        while len(events) < state["events"]:
            batch = pipe.request("TRACE_LIST", trace_id, len(events))
            events.extend(batch["events"])
        if event is not None and event > len(events):
            raise ValueError("Unknown anchor event.")
        if event is not None and call_index is not None:
            raise ValueError("Select either an event or a manifest call index.")
        anchor = events[event - 1] if event else None
        roots, frame_rows, call_anchors = [], [], {}
        if call_index:
            frame_rows = list(read_manifest(self.frame_root(pipe)))
            call = next((row for row in frame_rows if row.get("call_index") == call_index and
                         row.get("type") in ("call.draw", "call.dispatch")), None)
            if call is None:
                raise ValueError("Unknown call index in the latest frame analysis.")
            before, after = [next((row.get("mcp_qpc", 0) for row in frame_rows if row.get("func") == phase), 0)
                             for phase in ("FrameCaptureBegin", "FrameCaptureEnd")]
            by_list = defaultdict(list)
            for item in events:
                if item["submission"] and before <= events[item["submission"] - 1]["qpc"] <= after:
                    by_list[resource_key(item["command_list"])].append(item)
            roots = [row for row in frame_rows if row.get("call_index") == call_index and resource_key(row.get("resource"))]
            producer_ids = {row["producer_call_index"] for row in roots if row.get("producer_call_index")}
            calls_by_list = defaultdict(list)
            for row in frame_rows:
                if row.get("type") in ("call.draw", "call.dispatch"):
                    calls_by_list[resource_key(row["cmdlist"])].append(row)
            for command_list, calls in calls_by_list.items():
                if not any(row["call_index"] == call_index or row["call_index"] in producer_ids for row in calls):
                    continue
                calls.sort(key=lambda row: row["call_index"])
                submitted = [item for item in by_list[command_list]
                             if item["kind"] in ("draw", "draw_indexed", "dispatch")]
                if len(calls) == len(submitted) and all(matches_call(item, row) for row, item in zip(calls, submitted)):
                    call_anchors.update({row["call_index"]: [item] for row, item in zip(calls, submitted)})
                    continue
                for row in calls:
                    index = row["call_index"]
                    if index == call_index or index in producer_ids:
                        call_anchors[index] = [item for item in submitted if matches_call(item, row)]
            candidates = call_anchors[call_index]
            if len(candidates) == 1:
                anchor = candidates[0]
            else:
                return {"call": call, "state": "ambiguous_anchor" if candidates else "anchor_not_observed",
                        "candidate_events": [item["event"] for item in candidates[:128]]}
        if resource:
            roots = [row for row in roots if resource_key(row["resource"]) == resource_key(resource)] if roots else [
                {"resource": resource, "offset": offset, "bytes": length}]
        if not roots and anchor and resource_key(anchor["resource"]) and anchor["kind"] != "submit":
            roots = [{"resource": anchor["resource"], "offset": anchor["offset"], "bytes": anchor["bytes"]}]
        if not roots:
            raise ValueError("Supply a resource or a captured call with resource bindings.")
        cutoff = anchor["event"] if anchor else len(events) + 1
        queue = events[anchor["submission"] - 1]["resource"] if anchor and anchor["submission"] else None
        budget = [96]
        graph = [follow(events, frame_rows, call_anchors, root, cutoff, queue, budget) for root in roots[:16]]
        return {"anchor": anchor, "roots": graph, "total_roots": len(roots), "dropped": state["dropped"],
                "ordering": "queue_order_and_cpu_observation", "cross_queue": "candidate_requires_fence_order",
                "potential_gaps": ["shaders_may_write_part_of_a_uav", "persistent_mapping_writes", "pre_observation_history"]}

    def diagnostic_directory(self, pid=None, target_id=None):
        status = self.last_status.get(target_id) if target_id else next(
            (item for item in reversed(list(self.last_status.values())) if item["pid"] == (pid or self.default_pid)), None)
        if status is None and not target_id and not pid and len(self.last_status) == 1:
            status = next(iter(self.last_status.values()))
        module = status["module"] if status else self.monitor.module_path(pid or self.default_pid, target_id)
        if not module:
            raise ValueError("Select a monitored process or an instance previously read through dx12_status.")
        return Path(module).parent

    def log_tail(self, pid=None, target_id=None, name="d3d12_log.txt", length=CHUNK):
        if not re.fullmatch(r"d3d12_(?:log|crash_[0-9]{8}-[0-9]{6})\.txt", name):
            raise ValueError("Select d3d12_log.txt or a timestamped crash report.")
        root = self.diagnostic_directory(pid, target_id)
        path = safe_file(root, name)
        start = max(0, path.stat().st_size - length)
        data = file_bytes(path, start, length)
        return {"name": name, "offset": start, "text": base64.b64decode(data["bytes_base64"]).decode("utf-8", "replace"),
                "crash_reports": sorted(p.name for p in root.glob("d3d12_crash_*.txt"))}

    def crash_directory(self, pid, target_id, directory):
        if directory:
            return Path(directory).resolve(strict=True)
        if self.crash_dir is not None and not pid and not target_id:
            return self.crash_dir
        return self.diagnostic_directory(pid, target_id)

    @staticmethod
    def retained_dumps(root):
        found = {}
        search_dirs = [root]
        crash_subdir = root / "CrashDumps"
        if crash_subdir.is_dir():
            search_dirs.append(crash_subdir)
        for directory in search_dirs:
            for item in directory.iterdir():
                if CRASH_DUMP.fullmatch(item.name) and item.is_file():
                    found[item.name] = item
        return sorted(found.values(), key=lambda item: item.name, reverse=True)

    def crash_dump_path(self, pid, target_id, directory, name):
        root = self.crash_directory(pid, target_id, directory)
        if name is None:
            latest = next(iter(self.retained_dumps(root)), None)
            if latest is None:
                raise ValueError("No DX12 minidump in the selected directory.")
            name = latest.name
        if not CRASH_DUMP.fullmatch(name):
            raise ValueError("Select a timestamped DX12 crash dump from the catalog.")
        if (root / "CrashDumps" / name).is_file():
            return safe_file(root, f"CrashDumps/{name}")
        return safe_file(root, name)

    def crash_dumps(self, pid=None, target_id=None, directory=None, offset=0, limit=64):
        root = self.crash_directory(pid, target_id, directory)
        dumps = self.retained_dumps(root)
        items = [{"name": item.name, "bytes": item.stat().st_size}
                 for item in dumps[offset:offset + limit]]
        return {"directory": str(root), "items": items, "total": len(dumps),
                "next_offset": min(len(dumps), offset + limit)}

    def crash_dump_state(self, pid=None, target_id=None, directory=None, name=None,
                         thread_id=None, offset=0, limit=64):
        path = self.crash_dump_path(pid, target_id, directory, name)
        with path.open("rb") as stream:
            result = Minidump(stream).summary(thread_id)
        result["modules"] = page(result["modules"], offset, limit)
        return {"name": path.name, **result}

    def crash_dump_regions(self, pid=None, target_id=None, directory=None, name=None,
                           view="captured", offset=0, limit=64):
        path = self.crash_dump_path(pid, target_id, directory, name)
        with path.open("rb") as stream:
            reader = Minidump(stream)
            if view == "virtual":
                ranges = reader.virtual_regions()
            else:
                ranges = [{"address": hex(address), "size": size} for address, size, _ in reader.memory()]
        return {"name": path.name, "view": view, **page(ranges, offset, limit)}

    def crash_dump_read(self, address, length, pid=None, target_id=None, directory=None, name=None):
        if not re.fullmatch(r"(?:0x)?[0-9a-f]{1,16}", address, re.IGNORECASE):
            raise ValueError("Supply a 64-bit hexadecimal virtual address.")
        path = self.crash_dump_path(pid, target_id, directory, name)
        start = int(address, 16)
        with path.open("rb") as stream:
            data = Minidump(stream).read_memory(start, length)
        return {"name": path.name, "address": hex(start), "requested_bytes": length,
                "complete": len(data) == length, **self.blob(data)}


def matches_call(event, call):
    args = event["args"]
    if call["type"] == "call.dispatch":
        return event["kind"] == "dispatch" and args == [call.get("groups_" + a) for a in "xyz"]
    if event["source_offset"] != call.get("start_instance"):
        return False
    if event["kind"] == "draw_indexed":
        return args == [call.get("index_count"), call.get("instance_count"), call.get("base_vertex", 0) & 0xffffffff] and (
            event["offset"] == call.get("start_index"))
    return event["kind"] == "draw" and args[:2] == [call.get("vertex_count"), call.get("instance_count")] and (
        event["offset"] == call.get("start_vertex"))


def pixel_shader_condition(shader):
    value = int(shader, 16)
    return " && ".join(f"ps_hash{i} == {(value >> (16 * i)) & 0xffff}" for i in range(4))


def build_draw_plan(root, ib_hash, first_index, index_count, slot=3, events=()):
    if not re.fullmatch(r"[0-9a-fA-F]{8}", ib_hash):
        raise ValueError("Supply the eight-digit F8 IB hash.")
    rows = list(read_manifest(root))
    calls = {r["call_index"]: r for r in rows if r.get("type") in ("call.draw", "call.dispatch")}
    bindings = defaultdict(list)
    for row in rows:
        if row.get("func") in ("BindIA", "BindResource") and "call_index" in row:
            bindings[row["call_index"]].append(row)
    begin, end = [next((row.get("mcp_qpc", 0) for row in rows if row.get("func") == marker), 0)
                  for marker in ("FrameCaptureBegin", "FrameCaptureEnd")]
    markers = {event["event"]: event for event in events if event.get("kind") == "submit"}
    submitted = defaultdict(list)
    ordered = {}
    if begin and end:
        for event in events:
            marker = markers.get(event.get("submission"))
            if marker and begin <= marker["qpc"] <= end and event["kind"] in ("draw", "draw_indexed", "dispatch"):
                submitted[resource_key(event.get("command_list"))].append(event)
        calls_by_list = defaultdict(list)
        for _, call in sorted(calls.items()):
            calls_by_list[resource_key(call.get("cmdlist"))].append(call)
        for key, trace_calls in submitted.items():
            frame_calls = calls_by_list[key]
            if len(frame_calls) == len(trace_calls) and all(matches_call(event, call)
                                                             for event, call in zip(trace_calls, frame_calls)):
                ordered.update((call["call_index"], event) for call, event in zip(frame_calls, trace_calls))
    result = []
    for index, call in sorted(calls.items()):
        if call.get("func") != "DrawIndexedInstanced" or (call["start_index"], call["index_count"]) != (first_index, index_count):
            continue
        resources = bindings[index]
        ib = next((row for row in resources if row.get("role") == "IB" and
                   row.get("hash", "").lower() == ib_hash.lower()), None)
        if ib is None:
            continue
        slot_textures = [row for row in resources if row.get("kind") == "SRV" and
                         row.get("reg") == slot and row.get("space", 0) == 0 and
                         str(row.get("dim", "")).upper() == "TEXTURE2D" and
                         not row.get("bind", "").startswith("compute")]
        # D3D12_SHADER_VISIBILITY_ALL and PIXEL. Older manifests omitted visibility.
        textures = [row for row in slot_textures if row.get("shader_visibility") in (0, 5)]
        unverified = [row for row in slot_textures if "shader_visibility" not in row]
        candidates = [ordered[index]] if index in ordered else [
            event for event in submitted[resource_key(call["cmdlist"])] if matches_call(event, call)]
        submission = markers[candidates[0]["submission"]] if len(candidates) == 1 else None
        result.append({"call": call, "ib": ib, "vertex_streams": [r for r in resources if r.get("role") == "VB"],
                       "pixel_slot": {"register": slot, "textures": textures, "unverified_textures": unverified},
                       "ini_condition": pixel_shader_condition(call["ps"]) if call.get("ps") not in (None, "-") else None,
                       "submission": submission, "submission_candidates": [event["event"] for event in candidates]})
    return {"capture": str(root), "match": {"hash": ib_hash.lower(), "first_index": first_index, "index_count": index_count},
            "passes": result}


def fence_candidates(events, producer, consumer_queue, cutoff):
    if not consumer_queue or producer["resource"] == consumer_queue:
        return []
    signals = defaultdict(list)
    waits = []
    for event in events[producer["event"]:cutoff - 1]:
        if event["kind"] == "signal" and event["resource"] == producer["resource"]:
            signals[event["source"]].append(event)
        if event["kind"] == "wait" and event["resource"] == consumer_queue:
            waits.append(event)
    return [{"signal": signal["event"], "wait": wait["event"], "value": wait["args"][0]}
            for wait in waits[:32] for signal in signals[wait["source"]][:32]
            if signal["args"][0] >= wait["args"][0]][:24]


def follow(events, frame_rows, call_anchors, binding, cutoff, queue, budget, depth=0):
    resource, offset, length = binding["resource"], binding.get("offset", 0), binding.get("bytes", 0)
    result = {"resource": resource, "offset": offset, "bytes": length, "evidence": []}
    if depth == 6 or budget[0] <= 0:
        return {**result, "state": "limit_reached"}
    budget[0] -= 1
    key = resource_key(resource)
    producer_call = binding.get("producer_call_index")
    if producer_call:
        producers = call_anchors.get(producer_call, [])
        if len(producers) == 1 and producers[0]["event"] < cutoff:
            producer = producers[0]
            producer_queue = events[producer["submission"] - 1]["resource"]
            inputs = [row for row in frame_rows if row.get("call_index") == producer_call
                      and row.get("kind", "").upper() in {"SRV", "CBV", "UAV"}
                      and resource_key(row.get("resource")) not in ("", key)]
            result["gpu_producer"] = {"event": producer, "call_index": producer_call,
                                      "evidence": "native_uav_binding_candidate",
                                      "inputs": [follow(events, frame_rows, call_anchors, row, producer["event"],
                                                        producer_queue, budget, depth + 1) for row in inputs[:12]]}
        else:
            result["gpu_producer"] = {"call_index": producer_call, "evidence": "native_uav_binding_candidate",
                                      "candidate_events": [p["event"] for p in producers[:24]]}
    writers = {"unmap", "upload_sample", "write_subresource", "copy_buffer", "copy_resource", "copy_texture"}
    for index in range(cutoff - 2, -1, -1):
        item = events[index]
        if resource_key(item["resource"]) != key:
            continue
        kind = item["kind"]
        if kind == "destroy":
            break
        if kind in ("map", "create"):
            result["evidence"].append(item)
            if kind == "create":
                break
        if kind not in writers or not range_overlap(offset, length, item):
            continue
        if resource_key(item["command_list"]) and not item["submission"]:
            continue
        result["evidence"].append(item)
        if item["submission"]:
            submit = events[item["submission"] - 1]
            result["evidence"][-1] = {**item, "queue": submit["resource"],
                                      "queue_order_confirmed": queue == submit["resource"],
                                      "fence_edges": fence_candidates(events, submit, queue, cutoff)}
            begin, size = source_range(offset, length, item)
            result["evidence"][-1]["source_trace"] = follow(
                events, frame_rows, call_anchors, {"resource": item["source"], "offset": begin, "bytes": size},
                item["event"], submit["resource"], budget, depth + 1)
        if len(result["evidence"]) >= 6:
            result["limited"] = True
            break
    result["state"] = "observed_candidates" if result["evidence"] or result.get("gpu_producer") else "writer_not_observed"
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pid", type=int)
    parser.add_argument("--monitor", action="store_true")
    parser.add_argument("--monitor-exe")
    parser.add_argument("--monitor-level", choices=bridge.LEVELS, default="warning")
    parser.add_argument("--output-dir", type=Path,
                        default=Path(__file__).resolve().parents[1] / "build" / "mcp-captures-dx12")
    parser.add_argument("--crash-dir", type=Path, help="Default directory for offline DX12 crash dump access.")
    parser.add_argument("transport", nargs="?", choices=("stdio",), default="stdio")
    args = parser.parse_args()
    sys.stdin.reconfigure(encoding="utf-8")
    server = Dx12Bridge(args.pid, args.output_dir.resolve(), args.crash_dir.resolve() if args.crash_dir else None)
    try:
        if args.monitor or args.monitor_exe:
            server.monitor.start(args.monitor_exe, args.monitor_level)
        bridge.serve(server)
    finally:
        server.close()

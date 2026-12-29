"""Run the DX12 MCP bridge against the actual proxy and a WARP workload."""

import argparse
import base64
import ctypes
from ctypes import wintypes
import json
from pathlib import Path
import queue
import shutil
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory
from threading import Thread
import time
import zlib


def require(condition, detail):
    if not condition:
        raise AssertionError(detail)


def check_incomplete_dump():
    from io import BytesIO
    from dx12_minidump import HEADER, Minidump

    header = HEADER.pack(int.from_bytes(b"MDMP", "little"), 0xa793, 0, 0, 0, 0, 0)
    try:
        Minidump(BytesIO(header))
    except ValueError as error:
        require("empty" in str(error), error)
    else:
        raise AssertionError("A header without diagnostic streams must be rejected")


def check_draw_plan_visibility():
    from importlib import import_module
    build_plan = import_module("dx12-mcp").build_draw_plan
    rows = [{"type": "call.draw", "func": "DrawIndexedInstanced", "call_index": 1, "start_index": 0,
             "index_count": 3, "cmdlist": "1234", "ps": "abcd"},
            {"func": "BindIA", "role": "IB", "hash": "000000ab", "call_index": 1}]
    for visibility in (0, 1, 5, None):
        row = {"func": "BindResource", "kind": "SRV", "reg": 3, "dim": "TEXTURE2D",
               "call_index": 1, "resource": str(visibility)}
        if visibility is not None:
            row["shader_visibility"] = visibility
        rows.append(row)
    with TemporaryDirectory() as tmp:
        root = Path(tmp)
        (root / "log.jsonl").write_text("\n".join(map(json.dumps, rows)), encoding="utf-8")
        pixel = build_plan(root, "000000ab", 0, 3)["passes"][0]["pixel_slot"]
        require([r["resource"] for r in pixel["textures"]] == ["0", "5"], pixel)
        require([r["resource"] for r in pixel["unverified_textures"]] == ["None"], pixel)


class Client:
    def __init__(self):
        script = Path(__file__).with_name("dx12-mcp.py")
        self.process = subprocess.Popen([sys.executable, str(script)], text=True, encoding="utf-8",
                                        stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                        creationflags=subprocess.CREATE_NO_WINDOW)
        self.replies = queue.Queue()
        self.sequence = 0
        self.reader = Thread(target=self.read_replies, daemon=True)
        self.reader.start()

    def read_replies(self):
        for line in self.process.stdout:
            self.replies.put(json.loads(line))
        self.replies.put(None)

    def rpc(self, method, params=None):
        self.sequence += 1
        self.process.stdin.write(json.dumps({"jsonrpc": "2.0", "id": self.sequence, "method": method,
                                             "params": params or {}}) + "\n")
        self.process.stdin.flush()
        reply = self.replies.get(timeout=45)
        require(reply is not None and reply.get("id") == self.sequence and "result" in reply, reply)
        return reply["result"]

    def tool(self, tool_name, expect_error=None, **arguments):
        result = self.rpc("tools/call", {"name": f"dx12_{tool_name}", "arguments": arguments})
        content = result["content"][0]["text"]
        if expect_error:
            require(result.get("isError") and expect_error in content, result)
            return result
        require(not result.get("isError"), (tool_name, result))
        return json.loads(content)

    def close(self):
        self.process.stdin.close()
        try:
            self.process.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait()


def until(callback, predicate, timeout=15):
    deadline = time.monotonic() + timeout
    while True:
        result = callback()
        if predicate(result):
            return result
        if time.monotonic() >= deadline:
            raise AssertionError(result)
        time.sleep(0.15)


def read_published_bytes(path):
    # The published name can be visible before Windows allows a reader to open it.
    def read():
        try:
            return path.read_bytes()
        except (FileNotFoundError, PermissionError) as error:
            return error

    return until(read, lambda result: isinstance(result, bytes))


def abandon_pipe_connection(pid):
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.CreateFileW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, ctypes.c_void_p,
                                  wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
    kernel.CreateFileW.restype = wintypes.HANDLE
    kernel.GetNamedPipeServerProcessId.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD)]
    kernel.CloseHandle.argtypes = [wintypes.HANDLE]
    handle = kernel.CreateFileW(f"\\\\.\\pipe\\ProjectBunny-DX12-{pid}", 0xC0000000, 0, None, 3, 0, None)
    require(handle != ctypes.c_void_p(-1).value, ctypes.get_last_error())
    try:
        server = wintypes.DWORD()
        require(kernel.GetNamedPipeServerProcessId(handle, ctypes.byref(server)) and server.value == pid, server.value)
    finally:
        kernel.CloseHandle(handle)


def run_submit_wake(client, target, work):
    client.rpc("initialize", {"protocolVersion": "2025-11-25"})
    until(lambda: client.tool("discover"), lambda value: target.pid in value["pids"] or target.poll() is not None)
    require(target.poll() is None, f"workload exited during startup: {target.returncode}")

    def call(tool, **kwargs):
        return client.tool(tool, pid=target.pid, **kwargs)

    # Leave the connection before the process can accept it. The next client
    # must still be able to connect once the WARP workload resumes presenting.
    stalled = work / "stall"
    stalled.touch()
    try:
        time.sleep(0.3)
        abandon_pipe_connection(target.pid)
    finally:
        stalled.unlink()

    initial = call("submit_wake_status")
    require(initial["state"] == "idle" and initial["events"] == 0, initial)
    require(not call("timing_background")["background"], "detailed timings default to off")
    require(call("timing_background", enabled=True)["background"], "enable detailed background timings")
    require(not call("timing_background", enabled=False)["background"], "disable detailed background timings")
    call("submit_wake_trace", thread="MissingWakeProbe", expect_error="The requested wait thread is unavailable in this process.")
    prior = initial["trace_id"]
    for object_type, signal_api in (("Event", "SetEvent"), ("Semaphore", "ReleaseSemaphore")):
        thread = "WakeProbe" + object_type
        cpu_stages = object_type == "Semaphore"
        armed = call("submit_wake_trace", thread=thread, duration_ms=650, cpu_stages=cpu_stages,
                     descriptor_details=cpu_stages, worker="WakeProbeProducer" if cpu_stages else "")
        require(armed["state"] == "running" and armed["trace_id"] > prior, armed)
        require(armed[f"{signal_api}_install_result"] == 0, armed)
        status = until(lambda: call("submit_wake_status"), lambda value: value["state"] != "running")
        require(status["state"] == "complete" and status["object_type"] == object_type, status)
        trace_id = status["trace_id"]
        if prior:
            call("submit_wake_events", trace_id=prior, expect_error="Unknown trace ID")
        prior = trace_id
        events = []
        while len(events) < status["events"]:
            page = call("submit_wake_events", trace_id=trace_id, offset=len(events))
            require(page["events"] and page["next_offset"] > len(events), page)
            events.extend(page["events"])
        waits = [event for event in events if event["call"] == "WaitForSingleObjectEx" and event["result"] == 0]
        signals = [event for event in events if event["call"] == signal_api and event["result"] == 1]
        require(waits and signals, (status, events[:12]))
        require(all(wait["thread_name"] == thread and wait["object"] == status["handle"] and wait["stack"]
                    for wait in waits), waits[:4])
        require(all(signal["thread_name"] == "WakeProbeProducer" and signal["object"] == status["handle"] and
                    signal["stack"] for signal in signals), signals[:4])
        require(any(wait["begin_qpc"] <= signal["begin_qpc"] <= wait["end_qpc"]
                    for wait in waits for signal in signals), (waits[:4], signals[:4]))
        submits = [event for event in events if event["call"] == "ExecuteCommandLists"]
        require(any(event["queue_type"] == 0 and event["begin_qpc"] <= event["end_qpc"] for event in submits), status)
        stages = [sample for event in submits for sample in event.get("cpu_stages", [])]
        if cpu_stages:
            require(any(s["stage"] == "CopyBufferRegion" and s["calls"] > 0 and s["ticks"] > 0
                        for s in stages), (status, stages[:12]))
            require(any(s["stage"] == "ResetCommandList" and s["calls"] > 0 for s in stages), status)
            names = {s["stage"] for s in stages if s["calls"]}
            require({"CopyDetail.HeapResolve", "CbvDetail.Hash", "CbvDetail.VersionProbe"} <= names, names)
            samples = call("submit_worker_samples", trace_id=trace_id)
            require(samples["total"] == status["worker_samples"] and any(
                sample["instruction"] and sample["suspend_ticks"] > 0 for sample in samples["samples"]), samples)
        else:
            require(not stages, (status, stages[:12]))
            require(status["worker_samples"] == 0, status)
        require(any(event["call"] == "post_present" and event["value"] > 0 for event in events), status)
        require(call("submit_wake_status")["events"] == len(events), status)
        print(f"{object_type}: {len(waits)} waits, {len(signals)} matching signal calls, {len(events)} total events")

    gpu_trace = call("gpu_timeline", frames=3, waits=True)
    trace_id = gpu_trace["trace_id"]
    done = until(lambda: call("gpu_timeline_status"), lambda s: s["state"] == "complete")
    gpu = []
    while len(gpu) < done["rows"]:
        page = call("gpu_timeline_events", trace_id=trace_id, offset=len(gpu))
        require(page["items"] and page["next_offset"] > len(gpu), page)
        gpu.extend(page["items"])
    names = {event["kind"] for event in gpu}
    require({"ExecuteCommandLists", "QueueWait", "DrawInstanced", "Dispatch", "ResourceBarrier", "CopyBufferRegion"}
            <= names, (done, names))
    require(all(event["gpu_frequency"] > 0 and event["gpu_end_ticks"] >= event["gpu_begin_ticks"]
                for event in gpu), (done, gpu[:5]))
    require(any(event["kind"] == "QueueWait" and event["args"][0] <= event["args"][1]
                for event in gpu), (done, gpu[:5]))
    require(any(event["kind"] == "QueueWait" and event["args"][0] > event["args"][1]
                for event in gpu), (done, gpu[:5]))
    require(done["invalid_results"] == 0, done)
    print(f"GPU timeline: {len(gpu)} timestamped rows, {done['packets']} queue packets, {len(names)} entry kinds")
    for label, satisfied in (("ready", True), ("pending", False)):
        values = [(e["gpu_end_ticks"] - e["gpu_begin_ticks"]) * 1000 / e["gpu_frequency"]
                  for e in gpu if e["kind"] == "QueueWait" and (e["args"][1] >= e["args"][0]) == satisfied]
        print(f"GPU {label} fence brackets: {len(values)}, max {max(values):.3f} ms")


def run_hunting_hud_only(client, target, work):
    client.rpc("initialize", {"protocolVersion": "2025-11-25"})
    until(lambda: client.tool("discover"), lambda value: target.pid in value["pids"] or target.poll() is not None)
    require(target.poll() is None, f"workload exited during startup: {target.returncode}")

    def call(tool, **kwargs):
        return client.tool(tool, pid=target.pid, **kwargs)

    status = call("status")
    require(status["hunting_hud_only"] and not status["hunting"], status)
    require(not call("timing_background")["hud"], "HUD stays off until requested")
    require(not call("command_lists")["total"], "the test Mod must remain unloaded")
    require(Path(status["shader_fixes_path"]) == work / "HUD Fixes", status)
    config = work / "d3dx.ini"
    config.write_text(config.read_text(encoding="ascii").replace("HUD Fixes", "Other Fixes"), encoding="ascii")
    require(call("hotkey", action="reload_config")["reload_result"] == "ok",
            "F10 reloads the primary configuration even with Mod loading disabled")
    require(not call("command_lists")["total"], "F10 did not load the disabled Mod")
    require(Path(call("status")["shader_fixes_path"]) == work / "Other Fixes", "F10 updates the diagnostics-only directory")
    call("hotkey", action="analyse_frame", expect_error="requires descriptor tracking")
    call("hotkey", action="monitor_performance")
    require(call("timing_background")["hud"] and not call("status")["hunting"],
            "the HUD works with Hunting off")
    until(lambda: call("profiling"), lambda value: value["version"] > 0 and value["mode"] == "Overview")
    for _ in range(4):
        if not call("timing_background")["hud"]:
            break
        call("hotkey", action="monitor_performance")
    require(not call("timing_background")["hud"], "the HUD cycles back to off")
    status = call("hotkey", action="toggle_hunting")
    require(status["hunting"] and not call("timing_background")["hud"],
            "Hunting works with the HUD off")
    # A hunting action must still see the actual native vertex-buffer binds.
    call("hotkey", action="next_vertexbuffer")
    hunted = until(lambda: call("hunting"), lambda value: value["enabled"] and "VB:1/" in value["text"])

    trace = call("submit_wake_trace", thread="WakeProbeSemaphore", duration_ms=650,
                 cpu_stages=True, descriptor_details=True)
    finished = until(lambda: call("submit_wake_status"), lambda value: value["state"] == "complete")
    stages = set()
    offset = 0
    while offset < finished["events"]:
        page = call("submit_wake_events", trace_id=trace["trace_id"], offset=offset)
        require(page["next_offset"] > offset, page)
        offset = page["next_offset"]
        stages.update(s["stage"] for row in page["events"] for s in row.get("cpu_stages", []) if s["calls"])
    require("CopyDescriptors.Original" in stages, stages)
    require(not any("Descriptors.Record" in stage or stage.startswith(("CbvDetail.", "CopyDetail."))
                    or stage == "CreateConstantBufferView.Record" for stage in stages), stages)
    call("hotkey", action="monitor_performance")
    status = call("hotkey", action="toggle_hunting")
    require(not status["hunting"] and call("timing_background")["hud"],
            "turning off Hunting leaves the HUD enabled")
    print(json.dumps({"hunting": hunted, "hud": call("profiling")["mode"], "descriptor_stages": sorted(stages)},
                     ensure_ascii=False))


def check_named_texture_dumps(client, pid, work, shader, graphics_shader, capture, read_manifest):
    source = work / "named-mips.dds"
    header = [124, 0x2100f, 2, 3, 12, 0, 2] + [0] * 11
    rgba = [32, 0x41, 0, 32, 0xff, 0xff00, 0xff0000, 0xff000000]
    header = b"DDS " + struct.pack("<31I", *(header + rgba + [0x401008, 0, 0, 0, 0]))
    # Keep the GPU's top-left red sample dark/light. Separate RGB channels
    # and reverse row brightness so swaps and row errors survive JPEG loss.
    dark = bytes.fromhex("022a5eff 0d3569ff 184074ff 21497dff 2c5488ff 375f93ff 213141ff")
    light = bytes.fromhex("fad4aaff ecc69cff deb88eff 926c42ff a07a50ff ae885eff 417191ff")
    source.write_bytes(header + dark)
    cube = bytes(range(96))  # Six faces, two mips of one BC1 block each.
    bc1 = [32, 4, int.from_bytes(b"DXT1", "little"), 0, 0, 0, 0, 0]
    cube_header = [124, 0xa1007, 4, 4, 8, 0, 2] + [0] * 11 + bc1 + [0x401008, 0xfe00, 0, 0, 0]
    (work / "named-cube.dds").write_bytes(b"DDS " + struct.pack("<31I", *cube_header) + cube)
    # Each R8 array slice has 5, 2 and 1 texels. The GPU upload aligns each subresource separately.
    dx10 = [32, 4, int.from_bytes(b"DX10", "little"), 0, 0, 0, 0, 0]
    palette_header = [124, 0x2100f, 1, 5, 5, 0, 3] + [0] * 11 + dx10 + [0x401008, 0, 0, 0, 0]
    palette_header = b"DDS " + struct.pack("<34I", *palette_header, 61, 2, 0)
    array_header = palette_header + struct.pack("<2I", 2, 0)
    palette = bytes(range(16))
    new_palette = bytes(range(40, 56))
    palette_file = work / "named-palette.dds"
    palette_file.write_bytes(array_header + palette)
    (work / "single-palette.dds").write_bytes(palette_header + struct.pack("<2I", 1, 0) + palette[:8])
    (work / "short-palette.dds").write_bytes(array_header + palette[:-1])

    # The same 12 slices describe a flat array or two cubes of six faces each.
    def layer_header(cubes, width=4):
        base = [124, 0x2100f, 4, width, width * 4, 0, 3] + [0] * 11 + dx10
        caps = [0x401008, 0xfe00 if cubes else 0, 0, 0, 0]
        return b"DDS " + struct.pack("<36I", *base, *caps, 29, 3, 4 if cubes else 0, 2 if cubes else 12, 0)

    # Distinct top rows survive JPEG loss. Each other mip has its own slice and level marker.
    tail = b"".join(bytes((face, mip, 120 + 3 * face + mip, 255)) * size
                    for face in range(12) for mip, size in enumerate((16, 4, 1)) if face or mip)
    tiles = b"".join(bytes((r, r + 40, r + 92, 255)) * 4 for r in (4, 37, 70, 103)) + tail
    sky = b"".join(bytes((r, r - 38, r - 80, 255)) * 4 for r in (249, 216, 183, 150)) + tail
    (work / "tiles.dds").write_bytes(layer_header(False) + tiles)
    (work / "sky.dds").write_bytes(layer_header(True) + sky)
    (work / "short-sky.dds").write_bytes(layer_header(True) + sky[:-1])
    (work / "rect-sky.dds").write_bytes(layer_header(True, 3) + bytes(12 * (12 + 2 + 1) * 4))
    layer_previews = {}
    rules = (shader + "if thread_group_count_y == 1\nResourceCursor=ref ResourceImage\nResourceAlias=ref ResourceCursor\n"
             "ResourceCursor=ref ResourceCube\nResourcePaletteAlias=ref ResourcePalette\ncs-t1=ResourceAlias\nendif\n"
             "dump=desc dds ResourcePaletteAlias\ndump=desc ResourceShortPalette\n"
             "dump=DdS JpEg ResourceAlias\ndump=JpS ResourceImage\npost dump=ResourceImage\ndump=ResourceMissing\n" + graphics_shader +
             "dump=ResourceImage\ndump=JpG_DdS ResourceImage\ndump=jps_dds ResourceCursor\ndump=desc ResourceCube\ndump=jpg ResourceCube\n"
             "dump=jpeg_dds ResourcePaletteSingle\nif frame_analysis\nResourceCopy=copy ResourceImage\ndump=ResourceCopy\n"
             # Resolving a single-sample 4x4 cube must leave the previous 3x2 GPU copy intact.
             "ResourceCopy=resolve_msaa ResourceCube\n"
             "dump=desc ResourceCopy\nResourceCopyAlias=ref ResourceCopy\nResourceCopy=ref ResourceCube\n"
             "dump=desc jpg_dds ResourceCopyAlias\n"
             # The pinned copy survives a failed resolve into a cleared name until its alias is refreshed.
             "ResourceRetry=ref ResourceCopyAlias\nResourceRetryAlias=ref ResourceRetry\nResourceRetry=null\n"
             "ResourceRetry=resolve_msaa ResourceCube\ndump=desc jpg_dds ResourceRetry\n"
             "dump=desc ResourceRetryAlias\nResourceRetryAlias=ref ResourceRetry\ndump=desc jpg_dds ResourceRetryAlias\n"
             "ResourceNative=ref ps-t3\ndump=desc dds ResourceNative\nResourcePinned=ref ResourceNative\n"
             "ResourceNative=ref ResourceCube\ndump=desc ResourcePinned\nResourceRebound=ref ResourceNative\ndump=desc ResourceRebound\n"
             "dump=jpg dds ResourceRebound\n"
             "dump=jpg dds ResourceTiles\ndump=jpg dds ResourceSky\nResourceSkyAlias=ref ResourceSky\n"
             "dump=dds ResourceSkyAlias\ndump=dds ResourceSkyAlias\ndump=jpg_dds ResourceSkyAlias\n"
             "dump=jpg_dds ResourceShortSky\ndump=jpg dds ResourceRectSky\n"
             "ResourceCleared=ref ResourcePinned\nResourceCleared=null\ndump=desc ResourceCleared\nendif\n"
             "[ResourceImage]\nfilename=named-mips.dds\ncolor_space=sRGB\n[ResourceAlias]\n[ResourceCursor]\n"
             "[ResourceCopy]\n[ResourceCopyAlias]\n[ResourceNative]\n"
             "[ResourceRetry]\n[ResourceRetryAlias]\n"
             "[ResourceTiles]\nfilename=tiles.dds\n[ResourceSky]\nfilename=sky.dds\n[ResourceSkyAlias]\n"
             "[ResourceShortSky]\nfilename=short-sky.dds\n[ResourceRectSky]\nfilename=rect-sky.dds\n"
             "[ResourceCube]\nfilename=named-cube.dds\n[ResourceMissing]\nfilename=missing-dump.dds\n"
             "[ResourcePinned]\n[ResourceRebound]\n[ResourceCleared]\n"
             "[ResourcePalette]\nfilename=named-palette.dds\n[ResourcePaletteAlias]\n[ResourceShortPalette]\nfilename=short-palette.dds\n"
             "[ResourcePaletteSingle]\nfilename=single-palette.dds\n")
    original = struct.pack("<12f", -0.6, -0.6, 0, 1, 0, 0.6, 0, 1, 0.6, -0.6, 0, 1)

    def gpu_sample(expected):
        before = {p: p.stat().st_mtime_ns for p in work.glob("FrameAnalysis-*/cmd-*")}
        output = work / "dispatch-cbv-restore.bin"
        output.unlink(missing_ok=True)
        (work / "dispatch-cbv-restore").touch()
        pair = read_published_bytes(output)
        require(pair == expected + original, ("named texture sample and restored host SRV", pair.hex()))
        require(before == {p: p.stat().st_mtime_ns for p in work.glob("FrameAnalysis-*/cmd-*")}, "dump emitted outside F8")

    def replace_resident_file():
        gpu_sample(bytes(48))
        source.write_bytes(header + light)
        palette_file.write_bytes(array_header + new_palette)

    (work / "captured-graphics-texture").touch()
    (work / "capture-copied-texture").touch()
    for mips, pixels, before_capture in ((1, dark, replace_resident_file), (0, light[:-4], lambda: gpu_sample(original))):
        if not mips:
            (work / "capture-mip-subview").touch()
        capture(rules, dump_mips=mips, global_options="dds", before_capture=before_capture)
        root = Path(client.tool("capture_status", pid=pid)["path"])
        files = sorted(root.glob("cmd-*"))
        names = {p.name.lower().split("-", 2)[2] for p in files}
        expected_names = {"[shaderoverrideanalysiscompute]-resourcealias.dds",
                          "[shaderoverrideanalysiscompute]-resourcealias.jpg",
                          "[shaderoverrideanalysiscompute]-resourceimage.jpg",
                          "[shaderoverrideanalysiscompute]-resourcepalettealias.dds",
                          "[shaderoverrideanalysiscompute]-resourcepalettealias.dsc",
                          "[shaderoverrideanalysiscompute]-resourceimage.dds",
                          "[shaderoverrideanalysisgraphics]-resourcecursor.dds",
                          "[shaderoverrideanalysisgraphics]-resourcecube.dsc",
                          "[shaderoverrideanalysisgraphics]-resourcecopy.dds",
                          "[shaderoverrideanalysisgraphics]-resourcecopy.dsc",
                          "[shaderoverrideanalysisgraphics]-resourcecopyalias.jpg",
                          "[shaderoverrideanalysisgraphics]-resourcecopyalias.dsc",
                          "[shaderoverrideanalysisgraphics]-resourceretryalias.dsc",
                          "[shaderoverrideanalysisgraphics]-resourcenative.dsc",
                          "[shaderoverrideanalysisgraphics]-resourcepinned.dsc",
                          "[shaderoverrideanalysisgraphics]-resourcerebound.dsc",
                          "[shaderoverrideanalysisgraphics]-resourcerebound.dds",
                          "[shaderoverrideanalysisgraphics]-resourcepalettesingle.dds",
                          "[shaderoverrideanalysisgraphics]-resourcetiles.dds",
                          "[shaderoverrideanalysisgraphics]-resourcetiles.jpg",
                          "[shaderoverrideanalysisgraphics]-resourcesky.dds",
                          "[shaderoverrideanalysisgraphics]-resourcesky.jpg",
                          "[shaderoverrideanalysisgraphics]-resourceskyalias.dds",
                          "[shaderoverrideanalysisgraphics]-resourceskyalias.jpg",
                          "[shaderoverrideanalysisgraphics]-resourceimage.dds",
                          "[shaderoverrideanalysisgraphics]-resourceimage.jpg"}
        if mips:
            expected_names.add("[shaderoverrideanalysisgraphics]-resourcenative.dds")
        require(names == expected_names, names)
        skip_rows = [row for row in read_manifest(root) if row.get("func") == "CommandDumpSkipped"]
        skipped = {row["target"].lower(): row["reason"] for row in skip_rows}
        skip_numbers = {(row["target"].lower(), row["occurrence"]) for row in skip_rows}
        expected_skipped = {"[shaderoverrideanalysisgraphics]-resourceretry": "no_immutable_upload",
                            "[shaderoverrideanalysisgraphics]-resourceretryalias": "no_immutable_upload",
                            "[shaderoverrideanalysisgraphics]-resourceshortsky": "no_immutable_upload",
                            "[shaderoverrideanalysisgraphics]-resourcerectsky": "no_immutable_upload",
                            "[shaderoverrideanalysisgraphics]-resourcecube": "texture_write_failed",
                            "[shaderoverrideanalysisgraphics]-resourcerebound": "texture_write_failed",
                            "[shaderoverrideanalysisgraphics]-resourcecleared": "no_immutable_upload",
                            "[shaderoverrideanalysiscompute]-resourcemissing": "no_immutable_upload",
                            "[shaderoverrideanalysiscompute]-resourceshortpalette": "no_immutable_upload"}
        if not mips:
            expected_skipped["[shaderoverrideanalysisgraphics]-resourcenative"] = "partial_or_reinterpreted_view"
        require(skipped == expected_skipped, skipped)
        # Multiple draws may repeat a target. Each occurrence must have the expected reason.
        require(len(skip_rows) == len(skip_numbers) and
                all(skipped[row["target"].lower()] == row["reason"] for row in skip_rows), skip_rows)
        retry = "[shaderoverrideanalysisgraphics]-resourceretry"
        empty = sorted(n for target, n in skip_numbers if target == retry)
        pinned = sorted(int(p.name.split("-")[1]) for p in files if p.name.lower().endswith("-resourceretryalias.dsc"))
        refreshed = sorted(n for target, n in skip_numbers if target == retry + "alias")
        require(len(empty) == len(pinned) == len(refreshed) and
                all(a < b < c for a, b, c in zip(empty, pinned, refreshed)), (empty, pinned, refreshed))

        # A repeated DDS request gets its own occurrence even when the alias still points to the same faces.
        def emitted(suffix):
            return [p for p in files if p.name.lower().endswith("-resource" + suffix)]

        flat_dds, cube_dds = emitted("tiles.dds"), emitted("sky.dds")
        aliases, auto = emitted("skyalias.dds"), emitted("skyalias.jpg")
        numbers = [int(p.name.split("-")[1]) for p in flat_dds + cube_dds + aliases + auto]
        require(len(flat_dds) == len(cube_dds) == len(auto) and len(aliases) == 2 * len(auto) and
                len(numbers) == len(set(numbers)) and all(p.with_suffix(".jpg").exists() for p in flat_dds + cube_dds),
                numbers)
        for path in files:
            data = path.read_bytes()
            if path.suffix == ".jpg":
                # Explicit JPEG + DDS share an occurrence. Auto succeeds on RGBA, but
                # the BC1 cube and 1D palette above must retain their exact DDS bytes.
                paired = path.name.lower().endswith(("-resourcealias.jpg", "-resourcetiles.jpg", "-resourcesky.jpg"))
                require(data.startswith(b"\xff\xd8") and data.endswith(b"\xff\xd9") and
                        path.with_suffix(".dds").exists() == paired, path.name)
                if path.name.lower().endswith("-resourcealias.jpg"):
                    (work / f"preview-{mips}.jpg").write_bytes(data)
                elif path.name.lower().endswith(("-resourcetiles.jpg", "-resourcesky.jpg", "-resourceskyalias.jpg")):
                    top = (tiles if path.name.lower().endswith("-resourcetiles.jpg") else sky)[:64]
                    require(layer_previews.setdefault(data, top) == top, path.name)
                continue
            if path.suffix == ".dsc":
                if path.name.lower().endswith(("-resourcenative.dsc", "-resourcepinned.dsc")):
                    expected = {"type": "Texture2D", "width": "16", "height": "8", "mips": "3",
                                "array": "1", "format": '"R8G8B8A8_UNORM"', "format_id": "28"}
                    if path.name.lower().endswith("-resourcenative.dsc"):
                        _, occurrence, target = path.stem.lower().split("-", 2)
                        if mips:
                            require(path.with_suffix(".dds").exists(), path.name)
                        else:
                            require((target, int(occurrence)) in skip_numbers, path.name)
                elif path.name.lower().endswith(("-resourcecopy.dsc", "-resourcecopyalias.dsc", "-resourceretryalias.dsc")):
                    # The alias keeps the 3x2 GPU copy even after its source is rebound to the cube.
                    # GPU readback now dumps the preview JPEG for ResourceCopyAlias on the same occurrence.
                    expected = {"type": "Texture2D", "width": "3", "height": "2", "mips": "2",
                                "array": "1", "format": '"R8G8B8A8_UNORM_SRGB"', "format_id": "29"}
                    _, occurrence, target = path.stem.lower().split("-", 2)
                    require((target, int(occurrence)) not in skip_numbers, path.name)
                    if target.endswith("-resourcecopyalias"):
                        require(path.with_suffix(".jpg").exists(), path.name)
                elif path.name.lower().endswith("-resourcepalettealias.dsc"):
                    require(path.with_suffix(".dds").exists(), path.name)
                    expected = {"type": "Texture1D", "width": "5", "height": "1", "mips": "3",
                                "array": "2", "format": '"R8_UNORM"', "format_id": "61"}
                else:
                    expected = {"type": "Texture2D", "width": "4", "height": "4", "mips": "2",
                                "array": "6", "format": '"BC1_UNORM"', "format_id": "71"}
                fields = dict(word.split("=", 1) for word in data.decode("ascii").split())
                require(expected.items() <= fields.items() and fields["msaa"] == "1"
                        and fields["flags"] == "0x0", (path.name, fields))
                continue
            if path.name.lower().endswith(("-resourcepalettealias.dds", "-resourcepalettesingle.dds")):
                array = path.name.lower().endswith("-resourcepalettealias.dds")
                expected = palette if array else palette[:8]
                if not mips:
                    expected = new_palette[:5] if array else palette[:5]
                require(data[:4] == b"DDS " and data[84:88] == b"DX10" and struct.unpack_from("<II", data, 12) == (1, 5)
                        and struct.unpack_from("<I", data, 28)[0] == (3 if mips else 1)
                        and struct.unpack_from("<5I", data, 128) == (61, 2, 0, 2 if array and mips else 1, 0)
                        and data[148:] == expected, (path.name, data.hex()))
                continue
            if path.name.lower().endswith(("-resourcetiles.dds", "-resourcesky.dds", "-resourceskyalias.dds")):
                flat = path.name.lower().endswith("-resourcetiles.dds")
                cubes = mips and not flat
                count = (12 if flat else 2) if mips else 1
                expected = tiles if flat else sky
                require(data[:4] == b"DDS " and data[84:88] == b"DX10" and struct.unpack_from("<II", data, 12) == (4, 4)
                        and struct.unpack_from("<I", data, 28)[0] == (3 if mips else 1)
                        and struct.unpack_from("<I", data, 112)[0] == (0xfe00 if cubes else 0)
                        and struct.unpack_from("<5I", data, 128) == (29, 3, 4 if cubes else 0, count, 0)
                        and data[148:] == (expected if mips else expected[:64]), (path.name, data.hex()))
                continue
            if path.name.lower().endswith(("-resourcecursor.dds", "-resourcerebound.dds")):
                # Only the explicit pair reports JPEG failure. The independent
                # DDS request must succeed on that very occurrence, even for BC1.
                _, occurrence, target = path.stem.lower().split("-", 2)
                require(((target, int(occurrence)) in skip_numbers) == target.endswith("-resourcerebound"), path.name)
                require(data[:4] == b"DDS " and data[84:88] == b"DXT1" and struct.unpack_from("<II", data, 12) == (4, 4)
                        and struct.unpack_from("<I", data, 28)[0] == 1 + mips
                        and struct.unpack_from("<I", data, 112)[0] == (0xfe00 if mips else 0)
                        and data[128:] == (cube if mips else cube[:8]), (path.name, data.hex()))
                continue
            if path.name.lower().endswith("-resourcenative.dds"):
                # R8G8B8A8_UNORM writes standard 128-byte legacy RGBA8 DDS (ddpf.dwFlags = 0x41)
                require(mips and data[:4] == b"DDS " and struct.unpack_from("<II", data, 12) == (8, 16)
                        and struct.unpack_from("<II", data, 80) == (0x41, 0)
                        and len(data[128:]) == 16 * 8 * 4, (path.name, data[:128].hex()))
                continue
            if path.name.lower().endswith("-resourcecopy.dds"):
                require(data[:4] == b"DDS " and struct.unpack_from("<II", data, 12) == (2, 3)
                        and data[84:88] == b"DX10" and struct.unpack_from("<I", data, 128)[0] == 29
                        and data[148:] == pixels[:24], (path.name, data.hex()))
                continue
            require(data[:4] == b"DDS " and struct.unpack_from("<II", data, 12) == (2, 3)
                    and struct.unpack_from("<I", data, 28)[0] == 1 + mips
                    and data[84:88] == b"DX10" and struct.unpack_from("<I", data, 128)[0] == 29
                    and data[148:] == pixels, (path.name, data.hex()))
    (work / "captured-graphics-texture").unlink()
    (work / "capture-copied-texture").unlink()
    (work / "capture-mip-subview").unlink()

    # Decode the previews through the production WIC loader to check the top mip,
    # row pitch and which resident image was used on either side of the reload.
    cases = [("ResourceDark", "preview-1.jpg", dark[:24]), ("ResourceLight", "preview-0.jpg", light[:24])]
    # Decode each distinct JPEG once, including previews from both dump_mips settings.
    for i, (jpeg, top) in enumerate(layer_previews.items()):
        filename = f"layer-{i}.jpg"
        (work / filename).write_bytes(jpeg)
        cases.append((f"ResourceLayer{i}", filename, top))
    capture(graphics_shader + "".join(f"dump={label}\n" for label, _, _ in cases) +
            "".join(f"[{label}]\nfilename={filename}\n" for label, filename, _ in cases), global_options="dds")
    root = Path(client.tool("capture_status", pid=pid)["path"])
    for label, _, expected in cases:
        previews = list(root.glob(f"cmd-*-{label}.dds"))
        require(previews, label)
        for path in previews:
            data = path.read_bytes()
            require(data[:4] == b"DDS " and data[84:88] == b"DX10" and
                    struct.unpack_from("<5I", data, 128) == (29, 3, 0, 1, 0), (path.name, data[:148].hex()))
            rgba = data[148:]
            shape = (4, 4) if label.startswith("ResourceLayer") else (2, 3)
            require(struct.unpack_from("<II", data, 12) == shape and len(rgba) == len(expected) == shape[0] * shape[1] * 4 and
                    all(abs(a - b) <= 16 for a, b in zip(rgba, expected)), (path.name, rgba.hex()))
            if label in ("ResourceDark", "ResourceLight"):
                require(min(rgba[::4]) > 128 if label == "ResourceLight" else max(rgba[::4]) < 64, path.name)


def check_bound_buffer_descriptions(client, pid, shader, capture, manifest):
    global_roles = "dump_cb dump_vb dump_ib"
    data_formats = {role: "buf" for role in ("CBV", "VB", "IB")}
    expected = {"CBV": (2560, 0), "VB": (48, 4), "IB": (6, 0)}
    scenarios = [
        ("global", "", global_roles + " buf desc"),
        ("dispatch", shader + "analyse_options=dump_cb buf desc\n", "dump_vb dump_ib buf"),
        ("description", "", global_roles + " desc"),
        ("no description", "", global_roles + " buf"),
    ]
    for name, rules, options in scenarios:
        capture(rules, formats=data_formats, global_options=options)
        root = Path(client.tool("capture_status", pid=pid)["path"])
        rows = list(manifest.read_manifest(root))
        bindings = [r for r in rows if r.get("func") in ("BindResource", "BindIA") and
                    (r.get("role") or r.get("kind")) in expected]
        roles = set()
        windows = set()
        cb_descriptions = set()
        for row in bindings:
            role = row.get("role") or row["kind"]
            desc = row.get("description")
            if row["dim"] != "BUFFER":
                require(not desc, row)
                continue
            if role == "VB":
                # The workload transitions the VB from VERTEX_AND_CONSTANT_BUFFER
                # to COPY_DEST after drawing and before the capture reads it.
                require(row["stride"] == 16 and row["state_known"] and int(row["state"], 16) == 0x400, row)
            wanted = name in ("global", "description") or (name == "dispatch" and bool(row.get("dispatch_id")))
            require(bool(desc) == wanted, (name, role, row))
            if not wanted:
                continue
            roles.add(role)
            fields = dict(word.split("=", 1) for word in manifest.artifact_file(root, desc).read_text().split())
            require(fields["type"] == "Buffer" and int(fields["stride"]) == 0 and
                    (int(fields["byte_width"]), int(fields["flags"], 16)) == expected[role], (name, role, fields))
            if role == "CBV":
                cb_descriptions.add(desc)
                windows.add((row["offset"], row["bytes"]))
            if name == "description":
                require(not row["file"] and not row["text"], row)
            else:
                require(row["file"].endswith(".buf") and manifest.artifact_file(root, row["file"]).stat().st_size ==
                        row["bytes"], row)
        expected_roles = set() if name == "no description" else {"CBV"} if name == "dispatch" else set(expected)
        require(roles == expected_roles, (name, roles))
        if roles:
            require(len(cb_descriptions) == 1 and {(256, 2304), (512, 256)} <= windows, (name, cb_descriptions, windows))
        if name == "description":
            queued = next(row for row in rows if row.get("func") == "ResourceDumpTasksQueued")
            require(queued["tasks"] == 0 and queued["metadataBufferBytes"] == 0, queued)
            result = next(row for row in rows if row.get("func") == "ResourceCopyResult")
            require(result["copied"] == 0 and result["directMap"] == 0, result)


def check_bound_shader_buffer_descriptions(client, pid, work, shader, capture, manifest):
    roles = "dump_tex dump_rt"
    vertices = struct.pack("<12f", -0.6, -0.6, 0, 1, 0, 0.6, 0, 1, 0.6, -0.6, 0, 1)
    # Offset, first element, count, view stride, and expected bytes. Root descriptors carry only a VA.
    windows = {("SRV", 3): (2048, 512, 4, 0, struct.pack("<4I", 20, 21, 22, 23)),
               ("SRV", 4): (2048, 128, 1, 16, struct.pack("<4I", 20, 21, 22, 23)),
               ("SRV", 5): (2304, 576, 4, 0, struct.pack("<4I", 40, 41, 42, 43)),
               ("UAV", 1): (4, 1, 3, 0, vertices[4:16]), ("UAV", 2): (16, 4, 4, 0, vertices[16:32]),
               ("UAV", 3): (16, 2, 2, 8, vertices[16:32]), ("SRV", 0): (0, 0, 0, 0, vertices),
               ("UAV", 0): (0, 0, 0, 0, vertices), ("SRV", 6): (16, 0, 0, 0, vertices[16:]),
               ("UAV", 4): (16, 0, 0, 0, vertices[16:])}
    for name, rules, options in [
            ("combined", "", roles + " buf txt desc"), ("metadata", "", roles + " desc"),
            ("counter", shader + "analyse_options=dump_rt buf desc\n", "dds"),
            ("null", shader + "analyse_options=dump_tex desc\n", "dds"), ("restored", "", roles + " buf")]:
        for marker, active in (("counter-game-uav", name == "counter"), ("null-static-srv", name == "null")):
            if active:
                (work / marker).touch()
            else:
                (work / marker).unlink(missing_ok=True)
        buffer_format = "both" if name == "combined" else "buf"
        capture(rules, formats={"SRV": buffer_format, "UAV": buffer_format}, global_options=options)
        root = Path(client.tool("capture_status", pid=pid)["path"])
        rows = list(manifest.read_manifest(root))
        bindings = [r for r in rows if r.get("func") == "BindResource" and r["dim"] == "BUFFER" and
                    r["dispatch_id"] and r["kind"] in ("SRV", "UAV")]
        expected = windows.copy()
        if name == "counter":
            expected = {slot: window for slot, window in windows.items() if slot[0] == "UAV"}
            expected["UAV", 1] = expected["UAV", 3]
        if name == "null":
            expected = {slot: window for slot, window in windows.items() if slot[0] == "SRV" and slot[1] != 3}
        require({(r["kind"], r["reg"]) for r in bindings} == expected.keys(), (name, bindings))
        descriptions = {}
        for row in bindings:
            slot = row["kind"], row["reg"]
            offset, first, count, stride, data = expected[slot]
            require((row["offset"], row["bytes"], row["first_element"], row["num_elements"], row["structure_byte_stride"])
                    == (offset, len(data), first, count, stride), (name, row))
            width = 2560 if slot in (("SRV", 3), ("SRV", 4), ("SRV", 5)) else 48
            flags = 4 if slot[0] == "UAV" else 0
            require(row["width"] == width and bool(row["description"]) == (name != "restored"), (name, row))
            if row["description"]:
                fields = dict(word.split("=", 1) for word in manifest.artifact_file(root, row["description"]).read_text().split())
                require(fields["type"] == "Buffer" and (int(fields["byte_width"]), int(fields["flags"], 16),
                        int(fields["stride"])) == (width, flags, 0), (name, row, fields))
                require(descriptions.setdefault((width, flags), row["description"]) == row["description"], (name, row, descriptions))
            if name in ("metadata", "null"):
                require(not row["file"] and not row["text"], row)
            else:
                require(row["file"] and manifest.artifact_file(root, row["file"]).read_bytes() == data, (name, row))
            if name == "combined":
                # u1 starts at byte four and ends at the first register boundary.
                # u2 and u3 share bytes but need different slot and stride labels.
                lines = manifest.artifact_file(root, row["text"]).read_text(encoding="ascii").splitlines()
                headers = ([f"offset: {offset}"] if offset else []) + ([f"stride: {stride}"] if stride else [])
                labels = [f"buf{slot[1]}[{byte // 16}].{'xyzw'[byte % 16 // 4]}"
                          for byte in range(offset, offset + len(data), 4)]
                entries = [line.split(": ", 1) for line in lines[len(headers):]]
                require(lines[:len(headers)] == headers and [key for key, _ in entries] == labels, (row, lines))
                if width == len(vertices):
                    require(struct.pack(f"<{len(entries)}f", *(float(v) for _, v in entries)) == data, (row, lines))
        if name in ("metadata", "null"):
            queued = next(r for r in rows if r.get("func") == "ResourceDumpTasksQueued")
            result = next(r for r in rows if r.get("func") == "ResourceCopyResult")
            require(not queued["tasks"] and not result["copied"] and not result["directMap"], (name, queued, result))


def check_bound_texture_descriptions(client, pid, work, graphics_shader, capture, manifest):
    roles = "dump_tex dump_rt dump_depth"
    markers = [work / name for name in ("captured-graphics-texture", "capture-copied-texture", "analysis-texture-uav")]
    for marker in markers:
        marker.touch()
    expected = {
        ("compute_cbv_srv_uav", "SRV", 1): (16, 8, 3, 28, 0),
        ("compute_cbv_srv_uav", "SRV", 7): (1, 1, 1, 41, 0),
        ("graphics_cbv_srv_uav", "SRV", 3): (16, 8, 3, 28, 0),
        ("compute_cbv_srv_uav", "UAV", 1): (5, 3, 1, 42, 4),
        ("output", "DSV", 0): (64, 64, 2, 40, 2),
        ("output", "RTV", 0): (64, 64, 1, 28, 1),
    }
    for name, options, rules, mips in (
        ("both", roles + " dds desc", "", 1), ("only", roles + " desc", "", 0), ("top", roles + " dds desc", "", 0),
        ("draw", "dds", graphics_shader + "analyse_options=dump_tex dump_depth desc\n", 0),
        ("mixed", "dump_depth desc dds", "", 0), ("no desc", roles + " dds", "", 1),
    ):
        if name == "only":
            (work / "capture-mip-subview").touch()
        mixed = work / "analysis-mixed-depth"
        if name == "mixed":
            mixed.touch()
        if name == "no desc":
            # Leave mixed subresource tracking through the workload's real
            # all-subresource DEPTH_WRITE -> DEPTH_READ transition.
            (work / "analysis-read-only-depth").touch()
        pixels = name in ("both", "top", "no desc")
        capture(rules, dump_mips=mips, global_options=options, verify_mips=pixels)
        mixed.unlink(missing_ok=True)
        root = Path(client.tool("capture_status", pid=pid)["path"])
        rows = list(manifest.read_manifest(root))
        selected = {key for key in expected if
                    (name != "draw" or key[0] == "graphics_cbv_srv_uav" or key[1] == "DSV") and
                    (name != "mixed" or key[1] == "DSV")}
        seen = {}
        for row in rows:
            if row.get("func") != "BindResource" or row["dim"] != "TEXTURE2D":
                continue
            key = row["bind"], row["kind"], row["reg"]
            require(key in selected, (name, row))
            desc, data = row.get("description"), row["file"]
            require(bool(desc) == (name != "no desc") and bool(data) == pixels, (name, row))
            seen[key] = desc
            if desc:
                fields = dict(field.split("=", 1) for field in manifest.artifact_file(root, desc).read_text().split())
                dimensions = tuple(int(fields[field]) for field in ("width", "height", "mips", "format_id"))
                require(fields["type"] == "Texture2D" and fields["array"] == "1" and fields["msaa"] == "1"
                        and dimensions + (int(fields["flags"], 16),) == expected[key], (key, fields))
            if row["kind"] == "UAV" and data:
                dds = manifest.artifact_file(root, data).read_bytes()
                header = 148 if dds[84:88] == b"DX10" else 128
                require(dds[header:] == struct.pack("<15I", *([0x12345678] * 15)), (row, dds[header:]))
        require(set(seen) == selected, (name, seen))
        if name in ("both", "top", "only"):
            require(seen["compute_cbv_srv_uav", "SRV", 1] == seen["graphics_cbv_srv_uav", "SRV", 3], seen)
        if name in ("only", "draw"):
            queued = next(row for row in rows if row.get("func") == "ResourceDumpTasksQueued")
            result = next(row for row in rows if row.get("func") == "ResourceCopyResult")
            require(not queued["tasks"] and not result["copied"] and not result["directMap"], (queued, result))
    for marker in [*markers, work / "capture-mip-subview", work / "analysis-read-only-depth"]:
        marker.unlink()


def check_gpu_dump_command_order(client, pid, shader, capture, read_manifest):
    rules = (shader + "if frame_analysis\nclear=ResourceMoment 0x3f800000\n"
             "dump=desc buf ResourceMoment\nendif\n"
             "post clear=ResourceMoment 0x40000000\npost dump=buf txt ResourceMoment\n"
             "post clear=ResourceMoment 0x40400000\n"
             "[ResourceMoment]\ntype=RWBuffer\nformat=R32_UINT\narray=4\ncompute_scope=recording\n")
    capture(rules, global_options="dds")
    root = Path(client.tool("capture_status", pid=pid)["path"])
    files = sorted(root.glob("cmd-*.buf"))
    skipped = [row for row in read_manifest(root) if row.get("func") == "CommandDumpSkipped"]
    require(files and not skipped, ("missing GPU command-time bytes", files, skipped))
    expected = {struct.pack("<4f", *([value] * 4)) for value in (1, 2)}
    require({path.read_bytes() for path in files} == expected, [path.read_bytes().hex() for path in files])
    for path in files:
        if path.read_bytes() == struct.pack("<4f", 1, 1, 1, 1):
            require(path.with_suffix(".dsc").is_file(), ("pre", path))
        else:
            require("buf[0].w: 2" in path.with_suffix(".txt").read_text(), ("post", path))


def check_written_buffer_dumps(client, pid, work, shader, capture, read_manifest):
    (work / "write-raw.hlsl").write_text(
        "RWByteAddressBuffer dst:register(u0);[numthreads(1,1,1)] void main(){dst.Store(0,0x12345678);}",
        encoding="ascii")
    for elements in (3, 5):
        rules = (shader + "if frame_analysis\nResourceAlias=ref ResourceSeed\ndump=buf ResourceAlias\n"
                 "dump=desc ResourceTyped\nclear=ResourceTyped 1 2 3 4\n"
                 "clear=ResourceStructured 0x40800000\nrun=CustomShaderWriteRaw\n"
                 "dump=desc buf ResourceTyped\nResourceAlias=ref ResourceRaw\ndump=desc buf ResourceAlias\n"
                 "ResourceAlias=ref ResourceStructured\ndump=desc txt ResourceAlias\n"
                 "ResourceAlias=null\ndump=desc ResourceAlias\nendif\n"
                 "[CustomShaderWriteRaw]\ncs=write-raw.hlsl\ncs-u0=ResourceRaw\ndispatch=1,1,1\n"
                 "[ResourceAlias]\n[ResourceSeed]\ntype=Buffer\ndata=decafbad\n"
                 "[ResourceRaw]\ntype=RWBuffer\nformat=R32_UINT\narray=2\ncompute_scope=recording\n"
                 f"[ResourceTyped]\ntype=RWBuffer\nformat=R32G32B32A32_UINT\narray={elements}\ncompute_scope=recording\n"
                 f"[ResourceStructured]\ntype=RWStructuredBuffer\nstride=16\narray={elements}\ncompute_scope=recording\n")
        capture(rules, global_options="dds")
        root = Path(client.tool("capture_status", pid=pid)["path"])
        files = sorted(root.glob("cmd-*"))
        skipped = {row["occurrence"]: row for row in read_manifest(root) if row.get("func") == "CommandDumpSkipped"}
        descriptions = []
        seed_occurrences = set()
        expected_seed_occurrences = set()
        for path in files:
            _, number, name = path.stem.lower().split("-", 2)
            number = int(number)
            if path.suffix == ".buf" and not path.with_suffix(".dsc").exists() and name.endswith("-resourcealias"):
                require(path.read_bytes() == bytes.fromhex("de ca fb ad"), path.name)
                seed_occurrences.add(number)
                continue
            if path.suffix in (".txt", ".buf"):
                require(path.with_suffix(".dsc").is_file(), path.name)
                continue
            require(path.suffix == ".dsc", path.name)
            fields = dict(word.split("=", 1) for word in path.read_text(encoding="ascii").split())
            require(fields["type"] == "Buffer" and int(fields["flags"], 16) == 4, fields)
            target = name.split("-", 1)[1]
            descriptions.append((target, int(fields["byte_width"]), int(fields["stride"])))
            require(number not in skipped, (number, skipped))
            if fields["byte_width"] == "8":
                payload = path.with_suffix(".buf").read_bytes()
                require(len(payload) == 8 and struct.unpack_from("<I", payload)[0] == 0x12345678, payload.hex())
            if target == "resourcetyped":
                payload = path.with_suffix(".buf").read_bytes()
                require(payload == struct.pack("<4I", 1, 2, 3, 4) * elements, payload.hex())
                expected_seed_occurrences.add(number - 2)
                require(skipped[number - 1]["reason"] == "no_immutable_upload"
                        and skipped[number - 1]["target"].lower() == name, ("unwritten", skipped))
            elif fields["stride"] == "16":
                text = path.with_suffix(".txt").read_text()
                require(f"buf[{elements - 1}].w: 4" in text, text)
                require(skipped[number + 1]["reason"] == "no_immutable_upload"
                        and skipped[number + 1]["target"].lower() == name, ("unbound alias", skipped))
        require(set(descriptions) == {("resourcetyped", elements * 16, 0), ("resourcealias", 8, 0),
                                      ("resourcealias", elements * 16, 16)}, (descriptions, skipped))
        require(seed_occurrences == expected_seed_occurrences and seed_occurrences, (seed_occurrences, skipped))


def run_analysis_options(client, target, work):
    from importlib import import_module

    manifest = import_module("dx12-mcp")
    client.rpc("initialize", {"protocolVersion": "2025-11-25"})
    pid = target.pid
    until(lambda: client.tool("discover"), lambda reply: pid in reply["pids"] or target.poll() is not None, 55)
    require(target.poll() is None, "WARP workload exited during startup")
    probe = client.tool("skin_probe", pid=pid, frames=2)
    ready = until(lambda: client.tool("skin_probe_status", pid=pid), lambda value: value["state"] == "ready")
    require(ready["probe_id"] == probe["probe_id"] and ready["frames_captured"] == 2, ready)
    for section, count in (("draws", "draw_count"), ("preskins", "preskin_count"), ("shaders", "shader_layout_count")):
        page = client.tool("skin_probe_results", pid=pid, probe_id=probe["probe_id"], section=section, offset=0)
        require(page["section"] == section and page["total"] == ready[count] and
                page["next_offset"] == len(page["items"]), page)
    require(client.tool("skin_probe_clear", pid=pid)["state"] == "idle", ready)
    print("PASS skin probe capture, result sections and clear through the DX12 bridge")
    cfg = work / "d3dx.ini"
    base = cfg.read_text(encoding="utf-8")
    # Startup can load the INI on a later Present and reset Hunting. Wait for
    # the configured command to become visible before testing capture controls.
    until(lambda: client.tool("command_lists", pid=pid), lambda page: any(
        row["name"].lower() == "commandlistanalysisready" for row in page["items"]))

    def capture(rules, formats=None, dump_mips=None, verify_mips=False, global_options=None, before_capture=None):
        formats = formats or {}
        config = base if dump_mips is None else base.replace("[Hunting]", f"[Hunting]\ndump_mips={dump_mips}")
        if global_options is not None:
            config = config.replace("[Hunting]", f"[Hunting]\nanalyse_options={global_options}")
        cfg.write_text(config + rules, encoding="utf-8")
        client.tool("reload", pid=pid)
        # Wait for the reload to take effect. Capture directory names have one-second resolution.
        time.sleep(1.1)
        if client.tool("status", pid=pid)["hunting"]:
            require(not client.tool("hotkey", pid=pid, action="toggle_hunting")["hunting"], "reset Hunting")
        require(client.tool("hotkey", pid=pid, action="toggle_hunting")["hunting"], "enable Hunting")
        if before_capture:
            before_capture()
        previous = set(work.glob("FrameAnalysis-*"))
        client.tool("capture", pid=pid)

        def completed_directory():
            # F8 exports on the render thread. MCP status can time out while that
            # thread is writing files, so wait for the native completion record.
            for root in set(work.glob("FrameAnalysis-*")) - previous:
                if (root / "log.jsonl").is_file():
                    try:
                        if any(row.get("func") in ("FrameAnalysisComplete", "McpCaptureCancelled")
                               for row in manifest.read_manifest(root)):
                            return root
                    except PermissionError:
                        continue
            require(target.poll() is None, "WARP workload exited during capture")
            return None

        root = until(completed_directory, bool, 90)
        status = until(lambda: client.tool("capture_status", pid=pid), lambda reply: reply["state"] != "pending", 15)
        require(status["state"] == "ready" and Path(status["path"]) == root, status)
        rows = list(manifest.read_manifest(root))
        calls = {row["type"]: row for row in rows if row.get("type") in ("call.draw", "call.dispatch")}
        require(set(calls) == {"call.draw", "call.dispatch"}, list(calls))
        compute = {row["kind"] for row in rows if row.get("func") == "BindResource" and row.get("dispatch_id")}
        graphics = {row["kind"] for row in rows if row.get("func") == "BindResource" and row.get("draw_id")}
        ia = {row["role"]: row for row in rows if row.get("func") == "BindIA"}
        expected = {"VB": struct.pack("<12f", -0.6, -0.6, 0, 1, 0, 0.6, 0, 1, 0.6, -0.6, 0, 1),
                    "IB": struct.pack("<3H", 0, 1, 2)}
        bindings = [row for row in rows if row.get("func") in ("BindResource", "BindIA") and row.get("file")]
        emitted = [row for row in rows if row.get("func") == "FileDump"]
        description_notes = {"buffer_description", "texture_description"}
        outputs = {(row["file"], row["text"]) for row in emitted if row.get("note") not in description_notes}
        descriptions = {row["file"] for row in emitted if row.get("note") in description_notes}
        require(outputs == {(row["file"], row["text"]) for row in bindings}, outputs)
        require(descriptions == {row["description"] for row in rows if row.get("description")}, descriptions)
        artifacts = descriptions | {value for pair in outputs for value in pair if value}
        require(artifacts == {p.name for p in (root / "deduped").iterdir() if p.is_file()}, artifacts)
        for row in bindings:
            role = row.get("role") or row["kind"]
            if row["dim"] != "BUFFER":
                require(row["file"].endswith(".dds") and row["text"] is None, row)
                continue
            selected = formats.get((role, row.get("index_count")), formats.get(role, "both"))
            require(selected in ("buf", "txt", "both"), (selected, row))
            binary = selected != "txt"
            require(row["file"].endswith(".buf" if binary else ".txt"), row)
            require(bool(row["text"]) == (selected != "buf"), row)
            require(row["file_hash"] == row["file"][:8], row)
            if not binary:
                require(row["file"] == row["text"], row)
            if binary and role in expected:
                data = manifest.artifact_file(root, row["file"]).read_bytes()
                require(data == expected[role], (row, data[:48]))
            if row["text"]:
                document = manifest.artifact_file(root, row["text"]).read_text(encoding="ascii")
                if role == "IB":
                    start, count = row["start_index"], row["index_count"]
                    require("format: DXGI_FORMAT_R16_UINT" in document and
                            document.rstrip().endswith(" ".join(map(str, range(start, start + count)))),
                            (row, document))
                elif role == "VB":
                    vertices = [float(value) for line in document.splitlines() if line.startswith("vb0[")
                                for value in line.split("POSITION:")[1].split(",")]
                    require("stride: 16" in document and len(vertices) == 12 and
                            struct.pack("<12f", *vertices) == expected[role], (row, document))
                elif role == "CBV":
                    require("cb" in document and ".x:" in document, (row, document[:200]))
        if (work / "short-default-root").exists():
            short_rows = [row for row in bindings if row.get("kind") == "CBV" and row.get("dispatch_id") and row["reg"] == 6]
            require(short_rows, "missing six-byte root CBV")
            for row in short_rows:
                data = manifest.artifact_file(root, row["file"]).read_bytes()
                require((row["offset"], row["bytes"], data) == (256, 6, struct.pack("<IH", 7, 13)), (row, data))
                # Only x is complete. The two trailing bytes must stay in the binary alone.
                lines = manifest.artifact_file(root, row["text"]).read_text(encoding="ascii").splitlines()
                require(len(lines) == 2 and lines[0] == "offset: 256" and lines[1].startswith("cb6[16].x: ")
                        and struct.pack("<f", float(lines[1].split(": ", 1)[1])) == data[:4], (row, lines))
        if (work / "analysis-format-aliases").exists():
            index_rows = {row["index_count"]: row for row in bindings if row.get("role") == "IB"}
            require(set(index_rows) == {1, 2, 3} and index_rows[1]["file"] == index_rows[3]["file"] and
                    index_rows[1]["text"] != index_rows[2]["text"], index_rows)
            collected = next(row for row in rows if row.get("func") == "IaBindingsCollected")
            require(collected["queued"] == 1 and collected["duplicate_aliases"] == 2, collected)
            for count, row in sorted(index_rows.items()):
                print(f"IB start={row['start_index']} count={count} file={row['file']} text={row['text']}")
        for row in (row for row in rows if row.get("func") == "BindResource" and row.get("kind") == "DSV"):
            if row.get("note") == "gpu_copy_not_requested":
                require(row.get("description") and not row["file"], row)
                continue
            if (work / "analysis-mixed-depth").exists():
                require(not row["file"] and not row["state_known"] and row["note"] == "unknown_depth_resource_state", row)
                continue
            readonly = (work / "analysis-read-only-depth").exists()
            data = manifest.artifact_file(root, row["file"]).read_bytes()
            require(row["state_known"] and int(row["state"], 16) == (0x20 if readonly else 0x10), row)
            require(data[:4] == b"DDS " and struct.unpack_from("<2I", data, 12) == (64, 64), row)
            pixels = 148 if data[84:88] == b"DX10" else 128
            require(struct.unpack_from("<f", data, pixels)[0] == 1 and
                    struct.unpack_from("<f", data, pixels + (32 * 64 + 32) * 4)[0] == (1 if readonly else 0), row)
        if verify_mips:
            top = b"".join(bytes([255 - x * 16] * 3 + [255]) for y in range(8) for x in range(16))
            expected = top if dump_mips == 0 else top + bytes([0x51]) * 128 + bytes([0xa7]) * 32
            files = set()
            for row in rows:
                if row.get("func") != "BindResource" or row.get("kind") != "SRV" or not (row.get("file") or "").endswith(".dds"):
                    continue
                data = manifest.artifact_file(root, row["file"]).read_bytes()
                if struct.unpack_from("<II", data, 12) != (8, 16):
                    continue
                offset = 148 if data[84:88] == b"DX10" else 128
                levels = struct.unpack_from("<I", data, 28)[0]
                require(levels == (1 if dump_mips == 0 else 3) and data[offset:] == expected,
                        (row["file"], levels, len(data) - offset, len(expected)))
                files.add(row["file"])
            require(len(files) == 1, ("missing or duplicate captured mip chain", files))
        return calls, compute, graphics, set(ia)

    calls, default_compute, default_graphics, default_ia = capture("", verify_mips=True)
    require(default_compute == {"SRV", "UAV", "CBV"} and default_graphics == {"RTV", "DSV"}
            and default_ia == {"VB", "IB"}, (default_compute, default_graphics, default_ia))
    cs = int(calls["call.dispatch"]["cs"], 16)
    ps = int(calls["call.draw"]["ps"], 16)
    shader = f"\n[ShaderOverrideAnalysisCompute]\nhash={cs:016x}\n"
    graphics_shader = f"\n[ShaderOverrideAnalysisGraphics]\nhash={ps:016x}\n"
    check_named_texture_dumps(client, pid, work, shader, graphics_shader, capture, manifest.read_manifest)
    check_bound_buffer_descriptions(client, pid, shader, capture, manifest)
    check_bound_shader_buffer_descriptions(client, pid, work, shader, capture, manifest)
    check_bound_texture_descriptions(client, pid, work, graphics_shader, capture, manifest)
    check_gpu_dump_command_order(client, pid, shader, capture, manifest.read_manifest)
    check_written_buffer_dumps(client, pid, work, shader, capture, manifest.read_manifest)
    ia_properties = ("vb0->stride == 16 && ib->stride == 2 && ib->format == DXGI_FORMAT_R16_UINT"
                     " && vb31->stride == -2 && ib->size == 6 && vb0->offset == 0 && ib->offset == 0")
    _, compute, graphics, ia = capture(graphics_shader + f"if {ia_properties}\nanalyse_options=dump_depth\nendif\n")
    require(compute == default_compute and graphics == {"DSV"} and not ia, (compute, graphics, ia))
    (work / "ia-getter.ib").write_bytes(struct.pack("<6I", 0, 1, 2, 0, 1, 2))
    (work / "ia-getter.vb").write_bytes(struct.pack("<18f", -0.6, -0.6, 0, 1, 0, 0,
                                                   0, 0.6, 0, 1, 0, 0, 0.6, -0.6, 0, 1, 0, 0))
    ia_assignments = ("run=CommandListAssignIA\n[CommandListAssignIA]\nib=ResourceModIB\nvb0=ResourceModVB\n"
                      "if ib->format == DXGI_FORMAT_R32_UINT && ib->size == 24 && vb0->stride == 24 && vb0->size == 72\n"
                      "analyse_options=dump_depth\nendif\n"
                      "[ResourceModIB]\ntype=Buffer\nformat=R32_UINT\nfilename=ia-getter.ib\n"
                      "[ResourceModVB]\ntype=Buffer\nstride=24\nfilename=ia-getter.vb\n")
    _, compute, graphics, ia = capture(graphics_shader + ia_assignments)
    require(compute == default_compute and graphics == {"DSV"} and not ia, (compute, graphics, ia))
    cbv_marker = work / "graphics-cbv-properties"
    cbv_marker.touch()
    short_cbv = work / "short-default-root"
    short_cbv.touch()
    _, compute, graphics, ia = capture(shader +
        "if cs-cb0->size == 2304 && cs-cb0->offset == 256 && cs-cb1->size == 256 && cs-cb1->offset == 512"
        " && cs-cb3->size == -2 && cs-cb13->offset == -2 && cs-cb6->size == 6 && cs-cb6->offset == 256\nanalyse_options=dump_cb buf txt\nendif\n" +
        graphics_shader + "if ps-cb11->size == 768 && ps-cb11->offset == 1024 && vs-cb12->size == 512"
        " && vs-cb12->offset == 2048 && vs-cb11->size == -2\nanalyse_options=dump_depth\nendif\n",
        {"CBV": "both"}, global_options="dump_ib")
    require(compute == {"CBV"} and graphics == {"DSV"} and not ia, (compute, graphics, ia))
    short_cbv.unlink()
    null_cbv = work / "null-static-cbv"
    indirect_cbv = work / "indirect-root-cbv"
    null_cbv.touch()
    indirect_cbv.touch()
    _, compute, graphics, ia = capture(shader +
        "if cs-cb2->size == -2 && cs-cb6->offset == -2 && cs-cb0->size == 2304\nanalyse_options=dump_cb_txt\nendif\n" +
        graphics_shader + "if ps-cb11->offset == -2 && vs-cb12->offset == 2048\nanalyse_options=dump_depth\nendif\n",
        {"CBV": "txt"}, global_options="dump_ib")
    indirect_cbv.unlink()
    null_cbv.unlink()
    cbv_marker.unlink()
    require(compute == {"CBV"} and graphics == {"DSV"} and not ia, (compute, graphics, ia))
    compute_ia = work / "compute-ia-getters"
    compute_ia.touch()
    _, compute, graphics, ia = capture(shader +
        "if vb31->stride == 8 && vb31->offset == 16 && ib->format == DXGI_FORMAT_R32_UINT && ib->offset == 4 && "
        "scissor_left == 1 && scissor0_top == 2 && scissor_right == 8 && scissor0_bottom == 9 && scissor1_right == 0\n"
        "analyse_options=dump_cb_txt\nendif\n", {"CBV": "txt"}, global_options="dump_depth")
    compute_ia.unlink()
    require(compute == {"CBV"} and graphics == {"DSV"} and not ia, (compute, graphics, ia))
    _, compute, graphics, ia = capture("", global_options="dump_depth unknown_global_capture\nanalyse_options=dump_rt")
    require(not compute and graphics == {"DSV"} and not ia, (compute, graphics, ia))
    log = work / "d3d12_log.txt"
    if log.is_file():
        require("[Hunting] unsupported analyse_options token: unknown_global_capture" in log.read_text(encoding="utf-8", errors="replace"),
                "global capture option diagnostic")
    _, compute, graphics, ia = capture(shader + "analyse_options=dump_cb_txt\n", {"CBV": "txt"},
        global_options="dump_depth")
    require(compute == {"CBV"} and graphics == {"DSV"} and not ia, (compute, graphics, ia))
    _, compute, graphics, ia = capture(shader + "pre analyse_options=dump_tex_dds\npost analyse_options=persist dump_ib buf\n",
        {"SRV": "buf", "IB": "buf"}, global_options="dump_depth", verify_mips=True)
    require(compute == {"SRV"} and not graphics and ia == {"IB"}, (compute, graphics, ia))
    _, compute, graphics, ia = capture("", global_options="dds")
    require(not compute and not graphics and not ia, (compute, graphics, ia))
    # DX11's legacy DDS selectors include binary buffers for the chosen bindings.
    _, compute, graphics, ia = capture(shader + "analyse_options=DuMp_TeX_DdS\n" +
        graphics_shader + "analyse_options=dump_depth_dds\n", {"SRV": "buf"}, verify_mips=True)
    require(compute == {"SRV"} and graphics == {"DSV"} and not ia, (compute, graphics, ia))
    _, compute, graphics, ia = capture(shader + "analyse_options=dump_rt_dds\n" +
        graphics_shader + "analyse_options=dump_rt dDs\n", {"UAV": "buf"})
    require(compute == {"UAV"} and graphics == {"RTV"} and not ia, (compute, graphics, ia))
    # The ordinary command and explicit post select this dispatch. The next game draw uses its defaults.
    _, compute, graphics, ia = capture(shader + "run=CommandListSelect\n[CommandListSelect]\n"
        "if thread_group_count_y == 1\nanalyse_options=DuMp_TeX  mystery\npost analyse_options=dump_cb\nendif\n"
        "$analysis_ready=-1\nstore=$analysis_ready,cs-cb0,0\n"
        "if $analysis_ready == 0 && cs-t1->format == DXGI_FORMAT_R8G8B8A8_UNORM\n"
        "dump=buf ResourceFrameProbe\nelse\ndump=txt ResourceFrameProbe\nendif\n"
        "[ResourceFrameProbe]\ntype=Buffer\nstride=4\ndata=1a2b3c4d55667788\n",
        {"SRV": "txt", "CBV": "txt"})
    root = Path(client.tool("capture_status", pid=pid)["path"])
    dumps = sorted(root.glob("cmd-*"))
    require(dumps and all(path.suffix == ".buf" and path.read_bytes() == bytes.fromhex("1a2b3c4d55667788")
                          for path in dumps), dumps)
    require(compute == {"SRV", "CBV"} and graphics == default_graphics and ia == default_ia, (compute, graphics, ia))
    diagnostic_log = work / "d3d12_log.txt"
    if diagnostic_log.is_file():
        require("unsupported analyse_options token: mystery" in diagnostic_log.read_text(encoding="utf-8", errors="replace"),
                "missing warning for unsupported token next to a valid selector")
    # The post persists last even though it appears first in the INI. The one-shot still wins for this dispatch.
    _, compute, graphics, ia = capture(shader + "post analyse_options=persist dump_vb BuF\n"
        "pre analyse_options=persist dump_depth\npre analyse_options=dump_rt txt\n", {"UAV": "txt", "VB": "buf"})
    require(compute == {"UAV"} and not graphics and ia == {"VB"}, (compute, graphics, ia))
    # The capture starts with defaults again. Outside F8 the same dispatch cannot install a persistent mask.
    inactive = shader + "if !frame_analysis\nanalyse_options=persist dump_depth\nendif\n"
    _, compute, graphics, ia = capture(inactive + graphics_shader + "post=CommandListOutputOnly\n"
        "[CommandListOutputOnly]\nif index_count == 3\nanalyse_options=dump_rt\nendif\n", dump_mips=0, verify_mips=True)
    require(compute == default_compute and graphics == {"RTV"} and not ia, (compute, graphics, ia))
    _, compute, graphics, ia = capture(graphics_shader + "analyse_options=dump_ib\npost=CommandListDepth\n"
        "[CommandListDepth]\nanalyse_options=dump_depth\n", {"IB": "txt"}, verify_mips=True)
    require(compute == default_compute and graphics == {"DSV"} and ia == {"IB"}, (compute, graphics, ia))
    _, compute, graphics, ia = capture(shader + "analyse_options=invalid_only\n")
    require(not compute and graphics == default_graphics and ia == default_ia, (compute, graphics, ia))
    (work / "analysis-nonindexed").touch()
    _, compute, graphics, ia = capture(graphics_shader + "if vertex_count == 3\nanalyse_options=dump_vb_txt\nendif\n", {"VB": "txt"})
    require(compute == default_compute and not graphics and ia == {"VB"}, (compute, graphics, ia))
    (work / "analysis-nonindexed").unlink()
    # No CB/VB/IB selector means no implicit buffer format. Texture outputs still follow the selector.
    _, compute, graphics, ia = capture(shader + "analyse_options=dump_tex dump_rt\n" + graphics_shader +
        "analyse_options=dump_rt\n", {"SRV": "none", "UAV": "none"})
    require("UAV" not in compute and graphics == {"RTV"} and not ia, (compute, graphics, ia))
    _, compute, graphics, ia = capture(shader + "analyse_options=buf txt dds\n" + graphics_shader +
        "analyse_options=dump_vb buf txt\n")
    require(not compute and not graphics and ia == {"VB"}, (compute, graphics, ia))
    (work / "analysis-format-aliases").touch()
    _, compute, graphics, ia = capture(shader + "analyse_options=dump_cb_txt\n" + graphics_shader +
        "if index_count == 3 && ib->offset == 0\nanalyse_options=dump_ib buf\nelse if index_count == 2 && ib->offset == 2\n"
        "analyse_options=dump_ib_txt\nelse\nanalyse_options=dump_ib buf txt\nendif\n",
        {"CBV": "txt", ("IB", 3): "buf", ("IB", 2): "txt", ("IB", 1): "both"})
    require(compute == {"CBV"} and not graphics and ia == {"IB"}, (compute, graphics, ia))
    (work / "analysis-format-aliases").unlink()
    (work / "analysis-read-only-depth").touch()
    (work / "captured-graphics-buffer").touch()
    _, compute, graphics, ia = capture(graphics_shader + "checktextureoverride=ps-t3\n" +
        "[TextureOverrideAllocation]\nmatch_byte_width=256\nanalyse_options=dump_depth\n"
        "[TextureOverrideView]\nmatch_byte_width=16\nanalyse_options=dump_ib\n")
    require(compute == default_compute and graphics == {"DSV"} and not ia, (compute, graphics, ia))
    _, compute, graphics, ia = capture(graphics_shader + "checktextureoverride=ps-t3\n" +
        "[TextureOverrideBuffer]\nmatch_type=Buffer\nanalyse_options=dump_depth\n"
        "[TextureOverrideWrongTexture]\nmatch_type=Texture2D\nanalyse_options=dump_ib\n")
    require(compute == default_compute and graphics == {"DSV"} and not ia, (compute, graphics, ia))
    _, compute, graphics, ia = capture(graphics_shader + "checktextureoverride=ps-t3\n" +
        "[TextureOverrideDefault]\nmatch_usage=default\nanalyse_options=dump_depth\n")
    require(compute == default_compute and graphics == {"DSV"} and not ia, (compute, graphics, ia))
    _, compute, graphics, ia = capture(graphics_shader +
        "if ps-t3->size == 256 && ResourceMeasure->size == 4 && null->size == -2\n"
        "analyse_options=dump_depth\nendif\n[ResourceMeasure]\ntype=Buffer\nformat=R32_UINT\ndata=01000000\n")
    require(compute == default_compute and graphics == {"DSV"} and not ia, (compute, graphics, ia))
    _, compute, graphics, ia = capture(graphics_shader +
        "if ps-t3->stride == -1 && hs-cb13->stride == 16 && ResourceStride->stride == 4\n"
        "analyse_options=dump_depth\nendif\n[ResourceStride]\ntype=Buffer\nstride=4\nformat=R32G32_UINT\n")
    require(compute == default_compute and graphics == {"DSV"} and not ia, (compute, graphics, ia))
    (work / "captured-graphics-buffer").unlink()
    (work / "captured-root-buffer").touch()
    _, compute, graphics, ia = capture(graphics_shader + "checktextureoverride=ps-t4\n" +
        "[TextureOverrideRootAllocation]\nmatch_byte_width=256\nanalyse_options=dump_depth\n"
        "[TextureOverrideRootTail]\nmatch_byte_width=224\nanalyse_options=dump_ib\n")
    require(compute == default_compute and graphics == {"DSV"} and not ia, (compute, graphics, ia))
    (work / "captured-root-buffer").unlink()
    (work / "captured-graphics-texture").touch()
    # The same single-sample game SRV must satisfy only the matching TextureOverride.
    _, compute, graphics, ia = capture(graphics_shader + "checktextureoverride=ps-t3\n" +
        "[TextureOverrideSingleSample]\nmatch_width=16\nmatch_msaa=1\nmatch_msaa_quality=0\n"
        "match_bind_flags=-depth_stencil -unordered_access\nanalyse_options=dump_depth\n"
        "[TextureOverrideRequiresUav]\nmatch_width=16\nmatch_bind_flags=+unordered_access\nanalyse_options=dump_ib\n"
        "[TextureOverrideMultisampled]\nmatch_width=16\nmatch_msaa=> 1\nanalyse_options=dump_ib\n")
    require(compute == default_compute and graphics == {"DSV"} and not ia, (compute, graphics, ia))
    stage_formats = " && ".join(f"{stage}-t3->format == DXGI_FORMAT_R8G8B8A8_UNORM"
                                for stage in ("vs", "hs", "ds", "gs", "ps"))
    dimensions = "vs-t3->width == 16 && hs-t3->height == 8 && ds-t3->array == 1 && gs-t3->mips == 3"
    _, compute, graphics, ia = capture(graphics_shader + f"if {stage_formats} && {dimensions}\nanalyse_options=dump_depth\nendif\n")
    (work / "captured-graphics-texture").unlink()
    require(compute == default_compute and graphics == {"DSV"} and not ia, (compute, graphics, ia))
    (work / "analysis-read-only-depth").unlink()
    (work / "analysis-mixed-depth").touch()
    _, compute, graphics, ia = capture(graphics_shader + "analyse_options=dump_depth\n")
    require(compute == default_compute and graphics == {"DSV"} and not ia, (compute, graphics, ia))
    count = sum(1 for path in work.glob("FrameAnalysis-*") if path.is_dir())
    print(f"PASS {count} WARP captures, named DDS and resource descriptions, exact IA bytes and typed text, per-draw format aliases and depth states")
    check_present_only_ia(client, pid, work, cfg, base)
    check_empty_capture_presents(client, pid, work)


def check_empty_capture_presents(client, pid, work):
    from concurrent.futures import ThreadPoolExecutor
    from importlib import import_module
    manifest = import_module("dx12-mcp")
    paused = work / "present-only"
    stepped = work / "present-only-step"
    test_present = work / "present-only-test"
    sample = work / "present-only.sample"
    done = work / "present-only.done"

    def step():
        sample.touch()
        until(done.is_file, bool)
        done.unlink()

    def rows(root):
        return list(manifest.read_manifest(root)) if (root / "log.jsonl").is_file() else []

    # The preceding standalone Present fixture reloads the INI and switches Hunting off.
    client.tool("reload", pid=pid)
    if not client.tool("status", pid=pid)["hunting"]:
        require(client.tool("hotkey", pid=pid, action="toggle_hunting")["hunting"], "enable Hunting")

    for resume_draws in (True, False):
        time.sleep(1.05)  # The proxy names capture directories to the second.
        previous = set(work.glob("FrameAnalysis-*"))
        stepped.touch()
        paused.touch()
        try:
            step()
            with ThreadPoolExecutor(max_workers=1) as executor:
                request = executor.submit(client.tool, "capture", pid=pid)

                def begin():
                    if request.done():
                        request.result()
                    step()  # The proxy services its control pipe during Present.
                    for root in set(work.glob("FrameAnalysis-*")) - previous:
                        if any(row.get("func") == "FrameCaptureBegin" for row in rows(root)):
                            return root
                    return None

                root = until(begin, bool)
                request.result(timeout=10)
            test_present.touch()
            step()
            test_present.unlink()
            for _ in range(2 if resume_draws else 7):
                step()
            current = rows(root)
            require(not any(row.get("func") == "FrameCaptureEnd" for row in current), current[-8:])
            if resume_draws:
                paused.unlink()
            else:
                step()
            final = until(lambda: rows(root), lambda items: any(
                row.get("func") == "FrameAnalysisComplete" for row in items), 60)
            calls = {row.get("type") for row in final}
            idle = [row for row in final if row.get("func") == "FrameCaptureNoSubmittedWork"]
            if resume_draws:
                require({"call.draw", "call.dispatch"} <= calls and not idle, calls)
                require(any(row.get("func") == "BindResource" and row.get("file") for row in final), final[-12:])
            else:
                require(len(idle) == 1 and idle[0]["empty_presents"] == 8
                        and not {"call.draw", "call.dispatch"} & calls, idle)
        finally:
            for marker in (paused, stepped, test_present):
                marker.unlink(missing_ok=True)
    print("PASS F8 survives empty Present1 calls, captures the submitted frame, and bounds the idle wait")


def check_present_only_ia(client, pid, work, cfg, base):
    marker = work / "present-only"
    sample = work / "present-only.sample"
    done = work / "present-only.done"

    def wait_for_present():
        sample.touch()
        until(done.is_file, bool)
        done.unlink()

    (work / "present-ia-vs.hlsl").write_text(
        "float4 main(uint i:SV_VertexID):SV_Position{return float4(i==1?3:-1,i==2?3:-1,0,1);}", encoding="ascii")
    (work / "present-ia-ps.hlsl").write_text("float4 main():SV_Target{return 1;}", encoding="ascii")
    index = work / "present-index.ib"
    index.write_bytes(bytes(8))
    (work / "present-vertex.vb").write_bytes(bytes(48))
    rules = ("\n[Include]\nuser_config=present-ia.ini\n[Constants]\nglobal persist $index_bytes=0\n"
             "global persist $vertex_stride=0\nglobal persist $index_format=0\n"
             "[ResourcePresentIndex]\nformat=R16_UINT\nfilename=present-index.ib\n"
             "[ResourcePresentVertex]\nstride=12\nfilename=present-vertex.vb\n"
             "[Present]\nib=ResourcePresentIndex\nvb31=ResourcePresentVertex\npost run=CustomShaderPresentIa\n"
             "[CustomShaderPresentIa]\nvs=present-ia-vs.hlsl\nps=present-ia-ps.hlsl\n"
             "$index_bytes=ib->size\n$vertex_stride=vb31->stride\n$index_format=ib->format\ndraw=3,0\n")
    marker.touch()
    try:
        wait_for_present()
        cfg.write_text(base + rules, encoding="utf-8")
        client.tool("reload", pid=pid)
        for width in (8, 16):
            wait_for_present()
            index.write_bytes(bytes(16))
            client.tool("reload", pid=pid)
            values = (work / "present-ia.ini").read_text(encoding="utf-8-sig").splitlines()
            require(all(value in values for value in (
                f"$index_bytes = {width}", "$vertex_stride = 12", "$index_format = 57")), values)
    finally:
        cfg.write_text(base, encoding="utf-8")
        marker.unlink()
    print("PASS standalone Present reads IA buffers with no game draw and observes changed allocation size after F10")



def run(client, target, work):
    init = client.rpc("initialize", {"protocolVersion": "2025-11-25"})
    require(init["serverInfo"]["name"] == "projectbunny-dx12", init)
    names = {item["name"] for item in client.rpc("tools/list")["tools"]}
    require({"dx12_resource_trace_chain", "dx12_monitor_poll", "dx12_hotkey", "dx12_crash_dump_state"} <= names, names)
    pid = target.pid
    def call(tool, **kwargs):
        return client.tool(tool, pid=pid, **kwargs)

    early = until(lambda: call("monitor_poll"), lambda value: any(
        entry["kind"] == "module" for entry in value["events"]))
    require(any(entry["kind"] == "attach" for entry in early["events"]), early)
    until(lambda: client.tool("discover"), lambda value: pid in value["pids"] or target.poll() is not None)
    require(target.poll() is None, f"workload exited during startup: {target.returncode}")
    status = call("status")
    require(status["present"] > 0, status)
    startup = until(lambda: call("resource_trace_status"), lambda value: value["state"] == "complete")
    require(startup["events"] > 0, startup)
    ids = until(lambda: call("hotkeys"), lambda value: bool(value["mod"].get("items")))
    key = next(item["id"] for item in ids["mod"]["items"] if "probe" in item["id"].lower())
    require(call("hotkey", action=key, phase="press")["active"], key)
    require(not call("hotkey", action=key, phase="release")["active"], key)
    call("hotkey", action="wipe_user_config", expect_error="confirm_wipe")
    listed = call("command_lists")
    name = next(item["name"] for item in listed["items"] if "probe" in item["name"].lower())
    require(bool(call("command_list", name=name)["actions"]["items"]), name)
    cfg = work / "d3dx.ini"
    fixes = work / "补丁 A" / "Shaders"
    require(fixes.is_dir(), "startup must create the configured shader directory")
    require(Path(call("status")["shader_fixes_path"]) == fixes, fixes)
    cfg.write_text(cfg.read_text(encoding="utf-8").replace("$probe = 7", "$probe = 11"), encoding="utf-8")
    call("reload")
    entries = call("command_list", name=name)["actions"]["items"]
    require(any("11" in item["line"] or "11" in item["value"] for item in entries), entries)

    # The workload PS returns a constant color. Save the command-list results
    # through a real F10 so the proxy, draw hooks and persistence all participate.
    base_config = cfg.read_text(encoding="utf-8")
    literal = r"(?m)^\s*mov\s+o0\.xyzw,\s*l\("
    varying = r"(?m)^\s*mov\s+o0\.xyzw,\s*v\d"
    def regex_config(first, second, first_value):
        return (base_config + "\n[Include]\nuser_config=regex-results.ini\n[Constants]\n"
                "global persist $regex_first=0\nglobal persist $regex_second=0\n"
                f"[ShaderRegexFirst]\nshader_model=ps_5_0\nrun=CommandListFirst\n"
                f"[ShaderRegexFirst.Pattern]\n{first}\n[CommandListFirst]\n$regex_first={first_value}\n"
                f"[ShaderRegexSecond]\nshader_model=ps_5_0\nrun=CommandListSecond\n"
                f"[ShaderRegexSecond.Pattern]\n{second}\n[CommandListSecond]\n$regex_second=91\n")
    def wait_for_draws():
        frame = call("status")["present"]
        until(lambda: call("status")["present"], lambda v: v >= frame + 3)
    cfg.write_text(regex_config(literal, varying, 17), encoding="utf-8")
    call("reload")
    wait_for_draws()
    cfg.write_text(regex_config(varying, literal, 31), encoding="utf-8")
    call("reload")
    saved = work / "regex-results.ini"
    first_result = saved.read_text(encoding="utf-8-sig").splitlines()
    require("$regex_first = 17" in first_result and "$regex_second = 0" in first_result, first_result)
    wait_for_draws()
    cfg.write_text(base_config, encoding="utf-8")
    call("reload")
    second_result = saved.read_text(encoding="utf-8-sig").splitlines()
    require("$regex_first = 17" in second_result and "$regex_second = 91" in second_result, second_result)

    expected = struct.pack("<12f", -0.6, -0.6, 0, 1, 0, 0.6, 0, 1, 0.6, -0.6, 0, 1)

    def finish(job):
        result = until(lambda: call("live_capture_status", capture_id=job["capture_id"]),
                       lambda v: v["state"] in ("ready", "failed", "timeout"), timeout=35)
        require(result["state"] == "ready", result)
        return result

    def captured_bytes(job, phase):
        return base64.b64decode(call("live_capture_bytes", capture_id=job["capture_id"], phase=phase)["bytes_base64"])

    if call("status")["hunting"]:
        require(not call("hotkey", action="toggle_hunting")["hunting"], "Hunting off")
    idle_capture = finish(call("live_capture", call="dispatch", kind="uav", slot=0, length=48))
    require(captured_bytes(idle_capture, "before") == bytes(48), idle_capture)
    require(captured_bytes(idle_capture, "after") == expected, idle_capture)
    # Apply a CS instruction edit with no linked commands or shader file, then remove it via F10.
    store_rule = r"(?<args>^[ \t]*store_raw\s+[^,\r\n]+,\s*[^,\r\n]+),[^\r\n]*"
    cfg.write_text(base_config + "\n[ShaderRegexStore]\nshader_model=cs_5_0\n"
                   f"[ShaderRegexStore.Pattern]\n{store_rule}\n"
                   "[ShaderRegexStore.Pattern.Replace]\n${args}, l(9, 8, 7, 6)\n", encoding="utf-8")
    call("reload")
    patched = finish(call("live_capture", call="dispatch", kind="uav", slot=0, length=48))
    patch_bytes = captured_bytes(patched, "after")
    require(patch_bytes == struct.pack("<4I", 9, 8, 7, 6) * 3, (patched, patch_bytes.hex()))
    # Move both the edited store and its declaration to a UAV outside the game root signature.
    compute_regex_config = cfg.read_text(encoding="utf-8")
    invalid_slot = compute_regex_config
    for name, opcode in (("Declaration", "dcl_uav_raw"), ("Write", "store_raw")):
        invalid_slot += (f"\n[ShaderRegexZ{name}]\nshader_model=cs_5_0\n[ShaderRegexZ{name}.Pattern]\n"
                         rf"^(?<op>[ \t]*{opcode}[ \t]+)u0\b" + f"\n[ShaderRegexZ{name}.Pattern.Replace]\n"
                         "${op}u7\n")
    cfg.write_text(invalid_slot, encoding="utf-8")
    call("reload")
    regex_rejected = finish(call("live_capture", call="dispatch", kind="uav", slot=0, length=48))
    require(captured_bytes(regex_rejected, "after") == expected, regex_rejected)
    # The existing CS already has live r-registers. Allocate two more and use an
    # indexable temporary inserted by a separate matching group.
    temp_config = (base_config + "\n[ShaderRegexADeclare]\nshader_model=cs_5_0\n"
                   f"[ShaderRegexADeclare.Pattern]\n{store_rule}\n"
                   "[ShaderRegexADeclare.InsertDeclarations]\ndcl_indexableTemp x0[1], 4\n"
                   "[ShaderRegexBStore]\nshader_model=cs_5_0\ntemps=second first\n"
                   f"[ShaderRegexBStore.Pattern]\n{store_rule}\n[ShaderRegexBStore.Pattern.Replace]\n"
                   r"mov ${first}.xyzw, l(71, 72, 73, 74)\nmov $second.xyzw, ${first}.xyzw\n"
                   r"mov x0[0].xyzw, $second.xyzw\n${args}, x0[0].xyzw" + "\n")
    cfg.write_text(temp_config, encoding="utf-8")
    call("reload")
    allocated = finish(call("live_capture", call="dispatch", kind="uav", slot=0, length=48))
    temp_bytes = captured_bytes(allocated, "after")
    require(temp_bytes == struct.pack("<4I", 71, 72, 73, 74) * 3, (allocated, temp_bytes.hex()))
    cfg.write_text(base_config, encoding="utf-8")
    call("reload")
    game = finish(call("live_capture", call="dispatch", kind="uav", slot=0, length=48))
    require(captured_bytes(game, "after") == expected, game)
    require(call("hotkey", action="toggle_hunting")["hunting"], "Hunting on")
    call("hotkey", action="next_pixelshader")
    hunt = until(lambda: call("hunting"),
                 lambda value: "PS:1/" in value["text"])
    require("VS:0/0" in hunt["text"] and "IB:0/0  VB:0/0" in hunt["text"], hunt)
    call("hotkey", action="done_hunting")
    call("hotkey", action="F11")
    until(lambda: call("profiling"), lambda value: value["version"] > 0)

    surrounding = finish(call("live_capture", call="dispatch", kind="uav", slot=0, length=48))
    require(captured_bytes(surrounding, "before") == bytes(48), surrounding)
    require(captured_bytes(surrounding, "after") == expected, surrounding)
    draw_copy = finish(call("live_capture", call="draw", kind="vb", slot=0, length=48))
    require(captured_bytes(draw_copy, "before") == expected and captured_bytes(draw_copy, "after") == expected,
            draw_copy)
    standalone = finish(call("gpu_readback", gpu_address=draw_copy["gpu_address"], length=48))
    require(captured_bytes(standalone, "after") == expected, standalone)
    hash_job = finish(call("texture_dhash", call="dispatch", slot=1))
    require(hash_job["dhash"] == "ffffffffffffffff" and hash_job["mip"] == 0, hash_job)

    call("resource_trace", frames=120, stacks=True)
    workload_log = work / "workload.log"
    log_offset = workload_log.stat().st_size
    call("capture", kind="VB")
    done = until(lambda: call("capture_status"), lambda value: value["state"] != "pending")
    require(done["state"] == "ready" and done["items"], done)
    if (work / "debug-layer").exists():
        with workload_log.open("rb") as log:
            log.seek(log_offset)
            mismatches = [line for line in log if b"ResourceBarrier: Before state" in line]
        require(not mismatches, mismatches)
    row = next(item for item in done["items"] if item.get("file"))
    files = call("frame_analysis_files", limit=128)
    require(row["artifact"] in files["items"], (row, files))
    decoded = base64.b64decode(call("capture_bytes", name=row["file"])["bytes_base64"])
    require(decoded == expected, (row, decoded.hex()))
    call("resource_trace_cancel")
    trace = call("resource_trace_status")
    require(trace["events"] and not trace["dropped"], trace)
    events = []
    while len(events) < trace["events"]:
        events.extend(call("resource_trace_list", trace_id=trace["trace_id"], offset=len(events))["events"])
    require({"create", "map", "unmap", "copy_buffer", "dispatch", "draw", "submit"} <= {e["kind"] for e in events}, events[:20])
    submit = next(e for e in events if e["kind"] == "submit" and
                  any(r["submission"] == e["event"] and r["kind"] == "draw" for r in events))
    submitted = call("command_list_execution", trace_id=trace["trace_id"], submission=submit["event"])
    require({"draw", "dispatch", "render_targets", "transition"} <= {e["kind"] for e in submitted["items"]}, submitted)
    timeline = call("frame_timeline")
    require(timeline["items"] and timeline["shader_call_associations"] and
            any(item["bindings"] for item in timeline["items"]), timeline)
    draws = call("calls")["items"]
    dispatch = next(item for item in draws if item["type"] == "call.dispatch")
    draw = next(item for item in draws if item["type"] == "call.draw")
    require(draw["vertex_count"] == 3 and dispatch["groups_x"] == 1, (dispatch, draw))
    chain = call("resource_trace_chain", trace_id=trace["trace_id"], call_index=dispatch["call_index"])
    require("copy_buffer" in json.dumps(chain) and "unmap" in json.dumps(chain), chain)
    draw_chain = call("resource_trace_chain", trace_id=trace["trace_id"], call_index=draw["call_index"])
    require("dispatch" in json.dumps(draw_chain) and "unmap" in json.dumps(draw_chain), draw_chain)
    # The native F8 directory name has one-second resolution.
    time.sleep(1.1)
    call("capture", metadata_only=True)
    metadata = until(lambda: call("capture_status"), lambda v: v["state"] != "pending")
    require(metadata["state"] == "ready" and metadata["summary"]["resourceFilesWritten"] == 0, metadata)
    require(call("frame_timeline")["items"], metadata)
    outputs = call("bindings", kind="RTV")
    require(any(row.get("bind") == "output" and row.get("draw_id") and row.get("dim") == "TEXTURE2D"
                for row in outputs["items"]), outputs)
    # A real dispatch writes this UAV every frame. Check a skip at the GPU,
    # then read variables persisted by the same recording through F10.
    dispatch_rules = (base_config + "\n[Include]\nuser_config=dispatch-results.ini\n[Constants]\n"
                      "global persist $order=0\nglobal persist $kind=0\nglobal persist $groups=0\n"
                      "global persist $after=0\nglobal persist $cs_filter=0\n"
                      f"[ShaderOverrideOrdinary]\nhash={int(dispatch['cs'], 16):016x}\nfilter_index=6.25\n"
                      "$order=1\n$kind=draw_type\n$cs_filter=cs\n"
                      "local $xy=thread_group_count_x*10+thread_group_count_y\n"
                      "run=CommandListCompute\npost $after=$xy*10+thread_group_count_z\n"
                      "[CommandListCompute]\n$groups=thread_group_count_x+thread_group_count_y+thread_group_count_z\n"
                      "if thread_group_count_x == 1\nhandling=skip\nendif\npost $order=$order*10+3\n"
                      "[ShaderRegexCompute]\nshader_model=cs_5_0\n$order=$order*10+2\npost $order=$order*10+4\n"
                      f"[ShaderRegexCompute.Pattern]\n{store_rule}\n")
    dispatch_results = []
    def check_dispatch(rules, output, order, capture_previous_draw=False):
        cfg.write_text(rules, encoding="utf-8")
        call("reload")
        if capture_previous_draw:
            wait_for_draws()
        job = finish(call("live_capture", call="dispatch", kind="uav", slot=0, length=48))
        after = captured_bytes(job, "after")
        before = captured_bytes(job, "before")
        require(before == bytes(48) and after == output, (job, before.hex(), after.hex(), output.hex(), rules))
        cfg.write_text(base_config, encoding="utf-8")
        call("reload")
        values = (work / "dispatch-results.ini").read_text(encoding="utf-8-sig").splitlines()
        require(all(line in values for line in (f"$order = {order}", "$kind = 8", "$groups = 3",
                                                "$after = 111", "$cs_filter = 6.25")), values)
        dispatch_results.append({"uav_after": after.hex(), "variables": [line for line in values if line.startswith("$")]})
    check_dispatch(dispatch_rules, bytes(48), 1234)
    # The host remains skipped. Only the command issued by the named list can write these bytes.
    check_dispatch(dispatch_rules.replace("handling=skip", "handling=skip\nlocal $x=thread_group_count_x\n"
                                          "dispatch=$x+0.75, thread_group_count_y, 1"), expected, 1234)
    check_dispatch(dispatch_rules.replace("handling=skip", "handling=skip\npost draw=from_caller"), expected, 1234)
    check_dispatch(dispatch_rules.replace("== 1", "== 0"), expected, 1234)
    replacement_input = struct.pack("<12f", -0.25, -0.25, 0, 1, 0, 0.25, 0, 1, 0.25, -0.25, 0, 1)
    (work / "dispatch-input.buf").write_bytes(replacement_input)
    slot_resources = ("\n[ResourceCmdInput]\ntype=Buffer\nstride=4\nfilename=dispatch-input.buf\n"
                      "[ResourceCmdOutput]\ntype=RWStructuredBuffer\nstride=4\narray=12\n")
    # This game's t0/u0 are root GPU addresses, while t1 stays in its own table.
    # Check the real host call, an explicit replay and the redirection of writes.
    (work / "dispatch-large.buf").write_bytes(replacement_input * 2)
    root_sizes = ("\n[ResourceLargeRoot]\ntype=Buffer\nstride=4\nfilename=dispatch-large.buf\n"
                  "[ResourceSmallRoot]\ntype=Buffer\nstride=4\ndata=01000000\n")
    check_dispatch(dispatch_rules.replace("handling=skip",
                   "cs-t0=ResourceLargeRoot\nif cs-t0->size != 96\nhandling=skip\nendif") + root_sizes,
                   replacement_input, 1234)
    check_dispatch(dispatch_rules.replace("handling=skip",
                   "cs-t0=ResourceSmallRoot\nif cs-t0->size == 48\ncs-t0=ResourceCmdInput\nendif") +
                   root_sizes + slot_resources, replacement_input, 1234)
    check_dispatch(dispatch_rules.replace("handling=skip", "cs-t0=ResourceCmdInput") + slot_resources,
                   replacement_input, 1234)
    # The resource format supplies the component type when the data line omits it.
    numeric_input = slot_resources.replace("filename=dispatch-input.buf",
                                           "format=R32_FLOAT\ndata=-0.25 -0.25 0 1 0 0.25 0 1 0.25 -0.25 0 1")
    check_dispatch(dispatch_rules.replace("handling=skip", "cs-t0=ResourceCmdInput") + numeric_input,
                   replacement_input, 1234)
    check_dispatch(dispatch_rules.replace("handling=skip", "handling=skip\ncs-t0=ResourceCmdInput\npost draw=from_caller")
                   + slot_resources, replacement_input, 1234)
    check_dispatch(dispatch_rules.replace("handling=skip", "cs-u0=ResourceCmdOutput") + slot_resources, bytes(48), 1234)
    # The game consumes the clear through the original pipeline and root SRV.
    clear_input = "\n[ResourceClearInput]\ntype=RWBuffer\nformat=R32_UINT\narray=12\n"
    cfg.write_text(dispatch_rules.replace("if thread_group_count_x", "if thread_group_count_y")
                   .replace("handling=skip", "clear=ResourceClearInput 0xfedcba98\ncs-t0=ResourceClearInput")
                   + clear_input, encoding="utf-8")
    call("reload")
    (work / "dispatch-cbv-restore").touch()
    clear_pair = work / "dispatch-cbv-restore.bin"
    pair = read_published_bytes(clear_pair)
    require(pair == struct.pack("<12I", *([0xfedcba98] * 12)) + expected, pair.hex())
    clear_pair.unlink()
    masks = (3, 5, 7, 11)
    def masked_output(mask):
        return struct.pack("<12I", *(word ^ mask[i % 4] ^ 1 for i, word in enumerate(struct.unpack("<12I", expected))))
    (work / "dispatch-mask.buf").write_bytes(struct.pack("<4I", *masks))
    cb_resources = "\n[ResourceMask]\ntype=Buffer\nstride=4\nfilename=dispatch-mask.buf\n"
    cbv_replay = ("handling=skip\nif cs-cb0->size == 2304 && cs-cb1->offset == 512\n"
                  "cs-cb1=null\nif cs-cb1->size == -2 && cs-cb1->offset == -2\n"
                  "cs-cb1=ResourceMask\nif cs-cb1->size == 16 && cs-cb1->offset == 0\n"
                  "draw=from_caller\nendif\nendif\nendif")
    check_dispatch(dispatch_rules.replace("handling=skip", cbv_replay) + cb_resources, masked_output(masks), 1234)
    text_mask = "Case OK!xy:Z0123"
    text_resource = cb_resources.replace("filename=dispatch-mask.buf", f'data="{text_mask}"')
    check_dispatch(dispatch_rules.replace("handling=skip", cbv_replay) + text_resource,
                   masked_output(struct.unpack("<4I", text_mask.encode("ascii"))), 1234)
    def inline_output(mask):
        original = (2, 4, 8, 16)
        return struct.pack("<12I", *(word ^ original[i % 4] ^ mask[i % 4]
                                     for i, word in enumerate(struct.unpack("<12I", expected))))
    check_dispatch(dispatch_rules.replace("handling=skip", "cs-cb3=ref ResourceMask") + cb_resources,
                   inline_output(masks), 1234)
    check_dispatch(dispatch_rules.replace("handling=skip", "handling=skip\ncs-cb3=null\npost draw=from_caller"),
                   inline_output((0,) * 4), 1234)
    (work / "dispatch-mask.buf").write_bytes(bytes.fromhex("aa bb cc dd ee ff"))
    check_dispatch(dispatch_rules.replace("handling=skip", "cs-cb3=ResourceMask") + cb_resources,
                   inline_output((0xddccbbaa, 0xffee, 0, 0)), 1234)
    tail_mask = (17, 19, 23, 29)
    (work / "dispatch-mask.buf").write_bytes(struct.pack("<12I", *masks, 91, 92, 93, 94, *tail_mask) + bytes(256))
    check_dispatch(dispatch_rules.replace("handling=skip", "cs-cb3=ResourceMask") + cb_resources,
                   inline_output(tuple(a ^ b for a, b in zip(masks, tail_mask))), 1234)
    (work / "dispatch-mask.buf").write_bytes(struct.pack("<4I", *masks))
    # Replacing a game inline root requires enough state to restore the entire root.
    # A known indirect signature resets only word zero. An unwritten padding word stays unknown.
    for marker, filled, cleared in (("partial-inline-constants", expected, bytes(48)),
                                    ("indirect-inline-constants", inline_output(masks), inline_output((0,) * 4))):
        (work / marker).touch()
        check_dispatch(dispatch_rules.replace("handling=skip", "cs-cb3=ResourceMask") + cb_resources, filled, 1234)
        check_dispatch(dispatch_rules.replace("handling=skip", "handling=skip\ncs-cb3=null\npost draw=from_caller"),
                       cleared, 1234)
        (work / marker).unlink()
    gpu_inline = "ResourceCopy=copy ResourceMask\ncs-cb3=ResourceCopy"
    check_dispatch(dispatch_rules.replace("handling=skip", gpu_inline) + cb_resources, inline_output(masks), 1234)
    check_dispatch(dispatch_rules.replace("handling=skip", "handling=skip\n" + gpu_inline + "\npost draw=from_caller")
                   + cb_resources, inline_output(masks), 1234)
    for groups in ("0,1,1", "1,0,1", "1,1,0"):
        check_dispatch(dispatch_rules.replace("handling=skip", f"handling=skip\n{gpu_inline}\ndispatch={groups}")
                       + cb_resources, bytes(48), 1234)
    other = (13, 17, 19, 23)
    (work / "dispatch-other.buf").write_bytes(struct.pack("<4I", *other))
    other_resource = "\n[ResourceOther]\ntype=Buffer\nstride=4\nfilename=dispatch-other.buf\n"
    combined = inline_output(tuple(a ^ b for a, b in zip(masks, other)))
    for second in ("cs-cb4=ResourceOther", "ResourceSecond=copy ResourceOther\ncs-cb4=ResourceSecond"):
        check_dispatch(dispatch_rules.replace("handling=skip", gpu_inline + "\n" + second)
                       + cb_resources + other_resource, combined, 1234)
    # Copy one resource ending partway through a 32-bit word. The same recording must place
    # the following root's first word after the complete, zero-padded block.
    (work / "dispatch-mask.buf").write_bytes(bytes.fromhex("aa bb cc dd ee ff"))
    short_resources = cb_resources.replace("stride=4", "stride=1")
    short_rules = gpu_inline.replace("ResourceCopy", "ResourceBytes")
    check_dispatch(dispatch_rules.replace("handling=skip", short_rules + "\nResourceSecond=copy ResourceOther\ncs-cb4=ResourceSecond")
                   + short_resources + other_resource + "\n[ResourceBytes]\ntype=Buffer\nstride=1\n",
                   inline_output(tuple(a ^ b for a, b in zip((0xddccbbaa, 0xffee, 0, 0), other))), 1234)
    (work / "dispatch-mask.buf").write_bytes(struct.pack("<4I", *masks))
    for slot in ("cs-cb0", "cs-cb1"):
        check_dispatch(dispatch_rules.replace("handling=skip", f"{slot}=ref ResourceMask") + cb_resources,
                       masked_output(masks), 1234)
        check_dispatch(dispatch_rules.replace("handling=skip", f"handling=skip\n{slot}=null\npost draw=from_caller"),
                       masked_output((0,) * 4), 1234)
        check_dispatch(dispatch_rules.replace("handling=skip", f"ResourceCopy=copy ResourceMask\n{slot}=ResourceCopy")
                       + cb_resources, masked_output(masks), 1234)
    static_masks = struct.pack("<12I", *(word ^ masks[i % 4] for i, word in enumerate(struct.unpack("<12I", expected))))
    check_dispatch(dispatch_rules.replace("handling=skip", "cs-cb2=ResourceMask") + cb_resources, static_masks, 1234)
    check_dispatch(dispatch_rules.replace("handling=skip", "handling=skip\ncs-cb2=null\npost draw=from_caller"), expected, 1234)
    # The static-data range requires values initialized at recording time.
    check_dispatch(dispatch_rules.replace("handling=skip", "handling=skip\nResourceCopy=copy ResourceMask\n"
                                          "cs-cb2=ResourceCopy\npost draw=from_caller") + cb_resources, bytes(48), 1234)
    check_dispatch(dispatch_rules.replace("handling=skip", "cs-cb0=ResourceMissing\ndraw=from_caller"), expected, 1234)
    # The workload issues the second Dispatch without resetting the root signature,
    # root address or descriptor table. It consumes the original bindings.
    cfg.write_text(dispatch_rules.replace("if thread_group_count_x", "if thread_group_count_y")
                   .replace("handling=skip", "cs-cb0=ResourceMask\ncs-cb1=null") + cb_resources,
                   encoding="utf-8")
    call("reload")
    (work / "dispatch-cbv-restore").touch()
    restored = work / "dispatch-cbv-restore.bin"
    both = struct.pack("<12I", *(word ^ masks[i % 4] for i, word in enumerate(struct.unpack("<12I", expected))))
    pair = read_published_bytes(restored)
    require(pair == both + expected, pair.hex())
    restored.unlink()
    cfg.write_text(dispatch_rules.replace("if thread_group_count_x", "if thread_group_count_y")
                   .replace("handling=skip", "cs-cb1=null\ncs-cb3=ResourceMask") + cb_resources, encoding="utf-8")
    call("reload")
    (work / "dispatch-cbv-restore").touch()
    pair = read_published_bytes(restored)
    require(pair == inline_output(tuple(word ^ 1 for word in masks)) + expected, pair.hex())
    restored.unlink()
    cfg.write_text(dispatch_rules.replace("if thread_group_count_x", "if thread_group_count_y")
                   .replace("handling=skip", gpu_inline + "\nResourceSecond=copy ResourceOther\ncs-cb4=ResourceSecond\ncs-cb1=null")
                   + cb_resources + other_resource, encoding="utf-8")
    call("reload")
    (work / "dispatch-cbv-restore").touch()
    pair = read_published_bytes(restored)
    require(pair == inline_output(tuple(a ^ b ^ 1 for a, b in zip(masks, other))) + expected, pair.hex())
    # A 256-byte GPU snapshot is already aligned for a table. Read the same
    # allocation through both t0 and b1. c15 is the final vector of the view.
    tail = (17, 19, 23, 29)
    page = struct.pack("<4I", *masks) + bytes(224) + struct.pack("<4I", *tail)
    (work / "dispatch-mask.buf").write_bytes(page)
    visible_mask = tuple(a ^ b ^ 1 for a, b in zip(masks, tail))
    shared = struct.pack("<12I", *(word ^ visible_mask[i % 4] for i, word in enumerate(struct.unpack_from("<12I", page))))
    check_dispatch(dispatch_rules.replace("handling=skip", "ResourceCopy=copy ResourceMask\ncs-t0=ResourceCopy\ncs-cb1=ResourceCopy")
                   + cb_resources, shared, 1234)
    # A full root window can bind the original GPU allocation. F10 must
    # pick up the new contents of a resource with the same section name.
    (work / "dispatch-mask.buf").write_bytes(page + bytes(65536 - len(page)))
    check_dispatch(dispatch_rules.replace("handling=skip", "ResourceCopy=copy ResourceMask\ncs-t0=ResourceCopy\ncs-cb0=ResourceCopy")
                   + cb_resources, shared, 1234)
    check_dispatch(dispatch_rules.replace("handling=skip", "cs-t0=ResourceCmdInput") +
                   slot_resources.replace("filename=dispatch-input.buf", "data=01000000"), expected, 1234)
    # First write the mod UAV before a capture starts. Subsequent frames use
    # either its raw bytes or its first 16 bytes as constants, with c15 zero.
    gpu_words = struct.unpack("<12I", replacement_input)
    for target_slot, output in (("cs-t0", replacement_input),
                                ("cs-cb3", inline_output(tuple(a ^ b for a, b in zip(gpu_words[:4], gpu_words[8:])))),
                                ("cs-cb0", masked_output(struct.unpack_from("<4I", replacement_input)))):
        user_file = f"root-pair-{target_slot}.ini"
        cfg.write_text(base_config.replace("[Constants]", "[Constants]\nglobal persist $primed=0") +
                       f"\n[Include]\nuser_config={user_file}\n"
                       f"[ShaderOverrideRootPair]\nhash={int(dispatch['cs'], 16):016x}\n"
                       "if $primed == 0\ncs-t0=ResourceCmdInput\ncs-u0=ResourceCmdOutput\n$primed=1\n"
                       f"else\n{target_slot}=ResourceCmdOutput\nendif\n" + slot_resources, encoding="utf-8")
        call("reload")
        frame = call("status")["present"]
        until(lambda: call("status")["present"], lambda current: current >= frame + 3)
        root_pair = finish(call("live_capture", call="dispatch", kind="uav", slot=0, length=48))
        pair_before, pair_after = (captured_bytes(root_pair, phase) for phase in ("before", "after"))
        cfg.write_text(base_config, encoding="utf-8")
        call("reload")
        pair_values = (work / user_file).read_text(encoding="utf-8-sig").splitlines()
        require(pair_before == bytes(48) and pair_after == output and "$primed = 1" in pair_values,
                (target_slot, pair_before.hex(), pair_after.hex(), pair_values))
    # t1 is a default Texture2D SRV. White passes the game's branch and
    # black (or null) clears the output. A root t0 override remains active.
    def texture_fixture(name, shade):
        header = [124, 0x100F, 1, 1, 4, 0, 0] + [0] * 11
        pixel_format = [32, 0x41, 0, 32, 0xff, 0xff00, 0xff0000, 0xff000000]
        (work / name).write_bytes(b"DDS " + struct.pack("<31I", *(header + pixel_format + [0x1000, 0, 0, 0, 0]))
                                  + bytes((shade, shade, shade, 255)))
    for name, shade in (("white.dds", 255), ("black.dds", 0)):
        texture_fixture(name, shade)
        rules = dispatch_rules.replace("handling=skip", "cs-t0=ResourceCmdInput\ncs-t1=ResourceCmdTexture")
        check_dispatch(rules + slot_resources + f"[ResourceCmdTexture]\nfilename={name}\n",
                       replacement_input if shade else bytes(48), 1234)
    # A texture cannot replace the raw root buffer at t0. Read the retained host
    # binding, then select a compatible buffer and verify the GPU consumes it.
    texture_getters = slot_resources + "[ResourceCmdTexture]\nfilename=white.dds\n"
    check_dispatch(dispatch_rules.replace("handling=skip",
                   "cs-t0=ResourceCmdTexture\nif cs-t0->size == 48\ncs-t0=ResourceCmdInput\nendif") +
                   texture_getters, replacement_input, 1234)
    check_dispatch(dispatch_rules.replace("handling=skip",
                   "cs-t1=ResourceCmdTexture\nif cs-t1->width == 1\ncs-t0=ResourceCmdInput\nendif") +
                   texture_getters, replacement_input, 1234)
    check_dispatch(dispatch_rules.replace("handling=skip", "cs-t1=null"), bytes(48), 1234)
    # The independent shader writes its own UAV. Only a successful run enables
    # the host, which must still write the original 48 bytes to its own table.
    (work / "cmd-dispatch.hlsl").write_text(
        "RWStructuredBuffer<uint> outbuf : register(u0);"
        "[numthreads(1,1,1)] void main() { outbuf[0]=37; }", encoding="ascii")
    custom_section = ("[CustomShaderAux]\ncs=cmd-dispatch.hlsl\ncs-u0=ResourceAux\ndraw=from_caller\n"
                      "post $order=$order*10+5\n[ResourceAux]\ntype=RWStructuredBuffer\nstride=4\narray=1\n")
    custom_rules = dispatch_rules.replace("if thread_group_count_x == 1",
                                          "run=CustomShaderAux\nif compute_dispatch_succeeded == 0") + custom_section
    check_dispatch(custom_rules, expected, 15234)
    check_dispatch(custom_rules.replace("cs-u0=ResourceAux", "cs-u0=null"), expected, 15234)
    check_dispatch(custom_rules.replace("cs-u0=ResourceAux", "cs-u0=ResourceMissing"), bytes(48), 15234)
    def write_game_uav(shader, override, first, words, resources="", system_options="", dispatch_command="dispatch=1,1,1",
                       before_shader=""):
        (work / "game-output.hlsl").write_text(shader, encoding="ascii")
        rules = dispatch_rules.replace("handling=skip", before_shader + "run=CustomShaderGameOutput\nhandling=skip")
        if system_options:
            rules = rules.replace("[System]\n", "[System]\n" + system_options + "\n", 1)
        rules += f"[CustomShaderGameOutput]\ncs=game-output.hlsl\n{override}\n{dispatch_command}\n" + slot_resources + resources
        data = [0] * 12
        data[first:first + len(words)] = words
        check_dispatch(rules, struct.pack("<12I", *data), 1234)

    pool_shader = ("Texture2D<float4> a:register(t7);Texture2D<float4> b:register(t8);RWByteAddressBuffer dst:register(u0);"
                   "[numthreads(1,1,1)] void main(){float4 x=a.Load(int3(0,0,0)),y=b.Load(int3(0,0,0));"
                   "dst.Store4(0,(uint4)round(255*float4(x.ra,y.ra)));}")
    pool_resources = ("[PoolPaint]\npool_size=2\nfilename=black.dds\n[ResourceWhite]\nfilename=white.dds\n"
                      "[ResourceOdd]\n[ResourceEven]\n")
    # Keep the index in the host Dispatch VM while the independent CS reads the selected pixels.
    write_game_uav(pool_shader, "cs-t7=ResourceOdd\ncs-t8=ResourceEven", 0, [255, 255, 0, 255], pool_resources,
                   before_shader="local $i=-1.9\nPoolPaint[$i]=ref ResourceWhite\n$i=3\n"
                                 "ResourceOdd=ref PoolPaint[$i]\n$i=0\nResourceEven=ref PoolPaint[$i]\n")
    from dx12_test_texture_pool_keys import check_key_present_pool
    check_key_present_pool(call, work, cfg, base_config, dispatch["cs"], read_published_bytes, expected)

    # Both the uploaded text and an independent copy retain all three R8_UINT elements.
    text_shader = ("Buffer<uint> text:register(t7);RWByteAddressBuffer dst:register(u0);"
                   "[numthreads(1,1,1)] void main(){uint n;text.GetDimensions(n);"
                   "dst.Store4(0,uint4(n,text[0],text[1],text[2]));}")
    for binding in ("cs-t7=ResourceQuotedBytes", "ResourceTextCopy=copy ResourceQuotedBytes\ncs-t7=ResourceTextCopy"):
        write_game_uav(text_shader, binding, 0, [3, 65, 122, 33],
                       resources='[ResourceQuotedBytes]\ntype=Buffer\ndata="Az!"\n[ResourceTextCopy]\n')

    region_shader = ("Buffer<uint> src:register(t7);RWByteAddressBuffer dst:register(u0);"
                     "[numthreads(1,1,1)] void main(){uint n;src.GetDimensions(n);dst.Store3(0,uint3(n,src[0],src[1]));}")
    region_resources = ("[ResourceRegionWords]\ntype=Buffer\nformat=R32_UINT\ndata=R32_UINT 11 22 33 44\n"
                        "[ResourceRegionSlice]\n")
    write_game_uav(region_shader, "ResourceRegionSlice=copy ResourceRegionWords->Region(4,8)\ncs-t7=ResourceRegionSlice",
                   0, [2, 22, 33], resources=region_resources)
    write_game_uav(region_shader, "cs-t7=ResourceRegionSlice", 0, [2, 22, 33], resources=region_resources,
                   before_shader="local $offset=4\nlocal $length=8\n"
                                 "ResourceRegionSlice=copy ResourceRegionWords->Region($offset,$length)\n")
    # The host binds VB31 at allocation offset 16. Its first two floats are
    # 0 and +0.6 there; the absolute range at +4 contains -0.6 and 0.
    ia_marker = work / "compute-ia-getters"
    r16_marker = work / "compute-index-r16"
    ia_marker.touch()
    try:
        write_game_uav(region_shader, "ResourceRegionSlice=copy vb31->Region(4,8)\ncs-t7=ResourceRegionSlice",
                       0, [2, struct.unpack("<I", struct.pack("<f", -0.6))[0], 0],
                       resources="[ResourceRegionSlice]\ntype=Buffer\nformat=R32_UINT\n")
        # The IB covers bytes [4,12). Outside that view the same allocation holds +0.6f at byte 20.
        # An untyped destination inherits the index format from the current binding.
        index_copy = "ResourceRegionSlice=copy ib->Region(20,8)\ncs-t7=ResourceRegionSlice"
        write_game_uav(region_shader, index_copy, 0, [2, 0x3f19999a, 0], resources="[ResourceRegionSlice]\n")
        r16_marker.touch()
        write_game_uav(region_shader, index_copy, 0, [4, 0x999a, 0x3f19], resources="[ResourceRegionSlice]\n")
        write_game_uav(region_shader, "ResourceRegionSlice=copy ib->Region(1,5)\ncs-t7=ResourceRegionSlice",
                       0, [5, 0x99, 0x19], resources="[ResourceRegionSlice]\ntype=Buffer\nformat=R8_UINT\n")
    finally:
        r16_marker.unlink(missing_ok=True)
        ia_marker.unlink()
    # The host has unbound the IB. A failed overwrite must keep the earlier successful copy.
    write_game_uav(region_shader, "ResourceRegionSlice=copy ResourceRegionWords->Region(4,8)\n"
                   "ResourceRegionSlice=copy ib->Region(20,8)\ncs-t7=ResourceRegionSlice",
                   0, [2, 22, 33], resources=region_resources)
    # A byte offset can split an element of an ordinary or raw buffer. A physical
    # structured buffer rejects the same request and preserves the previous result.
    for source_type in ("Buffer\nstride=4", "ByteAddressBuffer"):
        untyped = (f"[ResourceBytes]\ntype={source_type}\ndata=aa11223344bbccdd\n"
                   "[ResourceStructured]\ntype=StructuredBuffer\nstride=4\ndata=deadbeef01020304\n"
                   "[ResourceRegionSlice]\ntype=Buffer\nformat=R32_UINT\n")
        write_game_uav(region_shader, "ResourceRegionSlice=copy ResourceBytes->Region(1,4)\n"
                       "ResourceRegionSlice=copy ResourceStructured->Region(1,4)\ncs-t7=ResourceRegionSlice",
                       0, [1, 0x44332211, 0], resources=untyped)
    # Array-only destinations inherit a physical structure stride; a typed source
    # has no physical structure stride, even though its R32 view has 4-byte elements.
    array_region = (region_resources.replace("[ResourceRegionSlice]\n", "[ResourceRegionSlice]\narray=2\n") +
                    "[ResourceStructWords]\ntype=StructuredBuffer\nstride=4\ndata=R32_UINT 7 13 17 23\n"
                    "[ResourceRegionTyped]\nformat=R32_UINT\n")
    write_game_uav(region_shader, "ResourceRegionSlice=copy ResourceStructWords->region(4,8)\n"
                   "ResourceRegionSlice=copy ResourceRegionWords->region(4,8)\n"
                   "ResourceRegionTyped=ref ResourceRegionSlice\ncs-t7=ResourceRegionTyped",
                   0, [2, 13, 17], resources=array_region)

    # Keep every ordinary slot explicitly null so only the configured IniParams
    # register can return the value written by this CustomShader after F10.
    param_shader = ("Texture1D<float4> old:register(t120);Texture1D<float4> pair[2]:register(t12);"
                    "RWByteAddressBuffer dst:register(u0);[numthreads(1,1,1)]void main(){"
                    "dst.Store4(0,uint4(11,old.Load(int2(7,0)).x,pair[0].Load(int2(7,0)).x,pair[1].Load(int2(7,0)).x));}")
    param_slots = "cs-t120=null\ncs-t12=null\ncs-t13=null\nx7=19"
    for setting, scope, values in (("6+7", "compute_ini_params=local\n", [11, 0, 0, 19]),
                                    ("12", "", [11, 0, 19, 0]), ("-1", "", [11, 0, 0, 0]),
                                    ("128", "", [11, 0, 0, 0]), ("$missing", "", [11, 19, 0, 0]),
                                    (None, "", [11, 19, 0, 0])):
        rendering = f"[Rendering]\nini_params={setting}\n" if setting is not None else ""
        write_game_uav(param_shader, scope + param_slots, 0, values, rendering)

    edge_shader = ("Texture1D<float4> first:register(t0);Texture1D<float4> last:register(t127);"
                   "RWByteAddressBuffer dst:register(u0);[numthreads(1,1,1)]void main(){"
                   "dst.Store3(0,uint3(17,first.Load(int2(0,0)).y,last.Load(int2(0,0)).y));}")
    for register, output in ((0, [17, 23, 0]), (127, [17, 0, 23])):
        write_game_uav(edge_shader, "cs-t0=null\ncs-t127=null\ny=23", 0, output, f"[Rendering]\nini_params={register}\n")

    # The host dispatches one group. The custom shader reads three from the final
    # twelve bytes, and writes exactly three elements into the inherited game UAV.
    write_game_uav("RWByteAddressBuffer dst:register(u0);[numthreads(1,1,1)]"
                   "void main(uint3 id:SV_GroupID){dst.Store(4*id.x,13+id.x);}", "", 0, (13, 14, 15),
                   resources="[ResourceCmdGroups]\ntype=Buffer\nformat=R32_UINT\ndata=00000000030000000100000001000000\n",
                   dispatch_command="dispatchindirect=ResourceCmdGroups, 2+2")

    def check_uncaptured_uav(custom_bytes, override="", resources="", capture_previous_draw=False, dispatch_command="dispatch=1,1,1"):
        # Read both the injected dispatch and the restored game dispatch without arming MCP capture.
        cfg.write_text(dispatch_rules.replace("if thread_group_count_x", "if thread_group_count_y")
                       .replace("handling=skip", "run=CustomShaderGameOutput\nhandling=skip")
                       + f"[CustomShaderGameOutput]\ncs=game-output.hlsl\n{override}\n{dispatch_command}\n" + resources, encoding="utf-8")
        call("reload")
        if capture_previous_draw:
            wait_for_draws()
        restored.unlink(missing_ok=True)
        (work / "dispatch-cbv-restore").touch()
        pair = read_published_bytes(restored)
        require(pair == custom_bytes + expected, pair.hex())
        restored.unlink()

    # Each indirect call reads the GPU buffer after the preceding clear through its alias.
    (work / "game-output.hlsl").write_text(
        "RWByteAddressBuffer dst:register(u0);[numthreads(1,1,1)]"
        "void main(){uint old;dst.InterlockedAdd(0,1,old);}", encoding="ascii")
    clear_groups = "[ResourceClearGroups]\ntype=RWBuffer\nformat=R32G32B32A32_UINT\narray=1\n"
    indirect_calls = ("clear=ResourceClearAlias 3 2 1 0\ndispatchindirect=ResourceClearGroups,0\n"
                      "clear=ResourceClearAlias 2 1 1 0\ndispatchindirect=ResourceClearGroups,0")
    for scope in ("", "compute_scope=recording\n"):
        check_uncaptured_uav(struct.pack("<I", 8) + bytes(44), "ResourceClearAlias=ref ResourceClearGroups",
                             clear_groups + scope + "[ResourceClearAlias]\n", dispatch_command=indirect_calls)

    # The store must affect the next dispatch in this invocation, including after F10.
    store_source = "[ResourceStoreFile]\ntype=Buffer\nformat=R32_UINT\nfilename=store-floats.buf\n"
    for value in (3.5, 7.25):
        (work / "store-floats.buf").write_bytes(struct.pack("<3f", 1.25, value, -17))
        check_uncaptured_uav(struct.pack("<I", int(value)) + bytes(44),
                             "local $groups=1\nstore=$groups, ResourceStoreFile, 1.75", store_source,
                             dispatch_command="dispatch=$groups,1,1")

    # Use the same name for multiple physical textures. A slot selects its
    # texture on assignment, even when the name changes before Dispatch.
    choices = ("[ResourceChoice]\n[ResourceWhite]\nfilename=white.dds\n"
               "[ResourceBlack]\nfilename=black.dds\n")
    select_white = "ResourceChoice=ref ResourceWhite\n"
    select_black = "ResourceChoice=ref ResourceBlack\n"
    (work / "game-output.hlsl").write_text(
        "Texture2D<float4> images[3]:register(t8);RWByteAddressBuffer dst:register(u0);"
        "[numthreads(1,1,1)]void main(){[unroll]for(uint i=0;i<3;i++)"
        "{uint4 c=(uint4)round(255*images[i].Load(int3(0,0,0)));dst.Store(4*i,c.r|(c.a<<8));}}", encoding="ascii")
    select = (select_white + "cs-t8=ResourceChoice\nResourceChoice=null\ncs-t9=ResourceChoice\n"
              + select_black + "cs-t10=ref ResourceChoice\nResourceChoice=null")
    check_uncaptured_uav(struct.pack("<3I", 65535, 0, 65280) + bytes(36), select, choices)
    for source, change, output in ((select_white, select_black, replacement_input), (select_black, select_white, bytes(48))):
        bind = source + "cs-t0=ResourceCmdInput\ncs-t1=ref ResourceChoice\n" + change
        check_dispatch(dispatch_rules.replace("handling=skip", bind) + slot_resources + choices, output, 1234)
    check_dispatch(dispatch_rules.replace("handling=skip", "cs-t0=ResourceCmdInput\ncs-t1=ResourceBrokenFile")
                   + slot_resources + "[ResourceBrokenFile]\nfilename=absent-choice.dds\n", expected, 1234)

    # Missing optional assignments preserve explicit and inherited SRVs.
    # A literal null still unbinds; a valid buffer or texture still replaces.
    (work / "game-output.hlsl").write_text(
        "Texture2D<float4> game:register(t1);Texture2D<float4> slots[3]:register(t8);RWByteAddressBuffer dst:register(u0);"
        "[numthreads(1,1,1)]void main(){dst.Store(0,(uint)round(255*game.Load(int3(3,0,0)).r));"
        "[unroll]for(uint i=0;i<3;i++){uint4 c=(uint4)round(255*slots[i].Load(int3(0,0,0)));dst.Store(4+4*i,c.r|(c.a<<8));}}",
        encoding="ascii")
    optional = ("cs-t1=ResourceMissing unless_null\ncs-t8=ResourceWhite\ncs-t8=ResourceBlack unless_null\n"
                "run=CommandListKeepSlots\ncs-t9=ResourceWhite\nResourceChoice=null\ncs-t9=ref ResourceChoice unless_null\n"
                "cs-t10=ResourceWhite\ncs-t10=null unless_null")
    keep_slots = "[CommandListKeepSlots]\ncs-t8=ResourceBrokenFile unless_null\n[ResourceBrokenFile]\nfilename=absent-choice.dds\n"
    check_uncaptured_uav(struct.pack("<4I", 207, 65280, 65535, 0) + bytes(32), optional, choices + keep_slots)
    for bind, output in (("cs-t1=ResourceMissing unless_null", replacement_input),
                         ("cs-t1=ResourceBlack\ncs-t1=ResourceMissing unless_null", bytes(48)),
                         ("cs-t1=ResourceBlack\ncs-t1=ref ResourceWhite unless_null", replacement_input),
                         ("cs-t1=ResourceWhite\ncs-t1=ref null unless_null", bytes(48))):
        bind = "cs-t0=ResourceCmdInput unless_null\ncs-t0=ResourceUnknownBuffer unless_null\n" + bind
        check_dispatch(dispatch_rules.replace("handling=skip", bind) + slot_resources + choices, output, 1234)

    copies = ("ResourceKept=copy ResourceCmdInput\ncs-t0=ResourceKept unless_null\n"
              "ResourceUnavailable=copy ResourceUnknownBuffer\ncs-t0=ResourceUnavailable unless_null")
    stale_file = "[ResourceKept]\n[ResourceUnavailable]\ntype=Buffer\nstride=16\nfilename=dispatch-input.buf\n"
    check_dispatch(dispatch_rules.replace("handling=skip", copies) + slot_resources + stale_file, replacement_input, 1234)

    samples = ("Texture2D<float4> tex:register(t1);SamplerState pair[2]:register(s0);"
               "SamplerState fallback:register(s3);SamplerState game:register(s5);"
               "RWByteAddressBuffer dst:register(u0);[numthreads(1,1,1)] void main(){"
               "float2 edge=float2(1.03125,0.5),mid=float2(0.0625,0.5);"
               "dst.Store4(0,(uint4)round(255*float4(tex.SampleLevel(pair[0],edge,0).r,"
               "tex.SampleLevel(pair[1],edge,0).r,tex.SampleLevel(fallback,mid,0).r,"
               "tex.SampleLevel(game,mid,0).r)));}")
    for marker, words in ((None, [255, 15, 247, 239]), ("late-game-sampler", [255, 64, 247, 239]),
                          ("wrong-game-sampler", [])):
        if marker:
            (work / marker).touch()
        write_game_uav(samples, "", 0, words)
        check_uncaptured_uav(struct.pack(f"<{len(words)}I", *words).ljust(48, b"\0"))
        if marker:
            (work / marker).unlink()
    # s2 is a comparison sampler between two ordinary slots. It is unreachable
    # in this unbounded tail and must not invalidate the ordinary sampler table.
    unbounded = (samples.replace("SamplerState pair[2]:register(s0);", "SamplerState first:register(s0);")
                 .replace("SamplerState fallback:register(s3);SamplerState game:register(s5);",
                          "SamplerState tail[]:register(s1);")
                 .replace("pair[0]", "first").replace("pair[1]", "tail[0]")
                 .replace("fallback,mid", "tail[2],mid").replace("game,mid", "tail[4],mid"))
    write_game_uav(unbounded, "", 0, [255, 15, 247, 239])
    (work / "late-game-sampler").touch()
    write_game_uav(unbounded, "", 0, [255, 64, 247, 239])
    (work / "late-game-sampler").unlink()
    dynamic_tail = unbounded.replace("void main()", "void main(uint3 id:SV_DispatchThreadID)")
    write_game_uav(dynamic_tail.replace("tail[4],mid", "tail[id.x],mid"), "", 0, [])
    write_game_uav(unbounded.replace("tail[4],mid", "tail[2047],mid"), "", 0, [])
    comparison = ("Texture2D<float> depth:register(t7);SamplerComparisonState cmp:register(s2);"
                  "RWByteAddressBuffer dst:register(u0);[numthreads(1,1,1)] void main(){"
                  "dst.Store3(0,uint3(70,depth.SampleCmpLevelZero(cmp,float2(0.5,0.5),-0.75),"
                  "depth.SampleCmpLevelZero(cmp,float2(0.5,0.5),-0.25)));}")
    write_game_uav(comparison, "", 0, [70, 1, 0])
    comparison_tail = comparison.replace("cmp:register(s2)", "cmp[]:register(s1)")
    write_game_uav(comparison_tail.replace("LevelZero(cmp,", "LevelZero(cmp[1],"), "", 0, [70, 1, 0])
    write_game_uav(comparison.replace("register(s2)", "register(s0)"), "", 0, [])
    write_game_uav(comparison.replace("register(s2)", "register(s3)"), "", 0, [])
    (work / "wrong-game-sampler").touch()
    write_game_uav(comparison.replace("register(s2)", "register(s1)"), "", 0, [70, 1, 0])
    (work / "wrong-game-sampler").unlink()

    def dds_file(name, dimension, width, height, depth, count, base, cube=False):
        # Distinct values for every array slice, cube face, mip, depth slice and texel.
        flags = 0x2100f | (0x800000 if dimension == 4 else 0)
        header = [124, flags, height, width, 4 * width, depth if dimension == 4 else 0, 2] + [0] * 11
        pf = [32, 4, int.from_bytes(b"DX10", "little"), 0, 0, 0, 0, 0]
        layout = [41 if cube else 42, dimension, 4 if cube else 0, count, 0]  # R32_FLOAT or R32_UINT
        caps2 = 0xfe00 if cube else 0x200000 if dimension == 4 else 0
        data = bytearray(b"DDS " + struct.pack("<36I", *(header + pf + [0x401008, caps2, 0, 0, 0] + layout)))
        for item in range(count * (6 if cube else 1)):
            for mip in range(2):
                for z in range(max(1, depth >> mip)):
                    for y in range(max(1, height >> mip)):
                        for x in range(max(1, width >> mip)):
                            value = base + 1000 * item + 100 * mip + 20 * z + 4 * y + x
                            data.extend(struct.pack("<f" if cube else "<I", value))
        (work / (name + ".dds")).write_bytes(data)

    fixtures = (("Line", 2, 4, 1, 1, 1, 10), ("Stripes", 2, 4, 1, 1, 2, 20),
                ("Flat", 3, 4, 2, 1, 1, 30), ("Layers", 3, 4, 2, 1, 3, 40),
                ("Volume", 4, 2, 2, 4, 1, 50), ("Cube", 3, 2, 2, 1, 1, 60),
                ("Cubes", 3, 2, 2, 1, 2, 70))
    for fixture in fixtures:
        dds_file(*fixture, cube=fixture[0] in ("Cube", "Cubes"))
    file_resources = "".join(f"[Resource{name}]\nfilename={name}.dds\n" for name, *_ in fixtures)
    file_slots = ("ResourceFileAlias=ref ResourceFlat\ncs-t8=ResourceLine\ncs-t9=ResourceStripes\n"
                  "cs-t10=ref ResourceFileAlias\ncs-t11=ResourceFlat\ncs-t12=ResourceLayers\n"
                  "cs-t13=ResourceVolume\ncs-t14=ResourceCube\ncs-t15=ResourceCubes")
    file_resources = file_resources.replace("filename=Flat.dds\n", "filename=Flat.dds\ncolor_space=sRGB\n")  # R32_UINT has no sRGB pair.
    file_resources += "[ResourceFileAlias]\n"
    write_game_uav("Texture1D<uint> ordinary:register(t13);RWByteAddressBuffer dst:register(u0);"
                   "[numthreads(1,1,1)]void main(){dst.Store(0,ordinary.Load(int2(3,0)));}",
                   "cs-t13=ResourceLine", 0, [13], file_resources + "[Rendering]\nini_params=13\n")
    # File metadata is read from whole resources, including 1D arrays and volumes.
    extents = ("ResourceLine->width == 4 && ResourceLine->height == 1 && ResourceStripes->height == 1"
               " && ResourceFlat->height == 2 && ResourceLayers->width == 4"
               " && ResourceVolume->width == 2 && ResourceVolume->height == 2")
    extent_slots = f"if {extents}\n{file_slots}\nendif"

    file_shader = ("Texture1D<uint> one:register(t8);Texture1DArray<uint> stripes:register(t9);"
                   "Texture2D<uint> flats[2]:register(t10);Texture2DArray<uint> layers:register(t12);"
                   "Texture3D<uint> vol:register(t13);TextureCube<float> sky:register(t14);"
                   "TextureCubeArray<float> skies:register(t15);SamplerState s:register(s0);"
                   "RWByteAddressBuffer dst:register(u0);[numthreads(1,1,1)] void main(){"
                   "dst.Store4(0,uint4(one.Load(int2(3,0)),stripes.Load(int3(1,1,1)),"
                   "flats[0].Load(int3(1,0,1)),flats[1].Load(int3(0,1,0))));"
                   "dst.Store4(16,uint4(layers.Load(int4(1,0,2,1)),vol.Load(int4(1,1,3,0)),"
                   "vol.Load(int4(0,0,1,1)),sky.SampleLevel(s,float3(0,0,-1),1)));"
                   "uint w,h,d,m;vol.GetDimensions(1,w,h,d,m);"
                   "dst.Store4(32,uint4(skies.SampleLevel(s,float4(0,-1,0,1),1),d,m,71));}")
    file_words = [13, 1121, 131, 34, 2141, 115, 170, 5160, 9170, 2, 2, 71]
    write_game_uav(file_shader, file_slots, 0, file_words, file_resources)
    check_uncaptured_uav(struct.pack("<12I", *file_words), extent_slots, file_resources)
    dds_file("Flat", 3, 4, 2, 1, 1, 80)
    file_words[2:4] = [181, 84]
    write_game_uav(file_shader, file_slots, 0, file_words, file_resources)
    write_game_uav(file_shader, file_slots.replace("cs-t8=ResourceLine", "cs-t8=ResourceFlat"), 0, [], file_resources)
    write_game_uav(file_shader.replace("Texture2D<uint>", "Texture2D<int>"), file_slots, 0, [], file_resources)
    # Legacy cubes carry the face mask in caps2 and have no DX10 extension.
    cube_file = work / "Cube.dds"
    legacy_cube = bytearray(cube_file.read_bytes())
    del legacy_cube[128:148]
    struct.pack_into("<I", legacy_cube, 84, 114)  # D3DFMT_R32F
    cube_file.write_bytes(legacy_cube)
    write_game_uav(file_shader, file_slots, 0, file_words, file_resources)
    struct.pack_into("<I", legacy_cube, 112, 0x7e00)  # Negative Z is missing.
    cube_file.write_bytes(legacy_cube)
    write_game_uav(file_shader, file_slots, 0, [], file_resources)
    dds_file(*fixtures[5], cube=True)
    volume_file = work / "Volume.dds"
    volume_file.write_bytes(volume_file.read_bytes()[:-1])
    write_game_uav(file_shader, file_slots, 0, [], file_resources)
    volume_file.unlink()
    write_game_uav(file_shader, file_slots, 0, [], file_resources)

    # Legacy BC1 has four blocks at mip 0 and one each at mips 1 and 2.
    header = [124, 0xa1007, 8, 8, 32, 0, 3] + [0] * 11
    pf = [32, 4, int.from_bytes(b"DXT1", "little"), 0, 0, 0, 0, 0]
    blocks = b"".join(struct.pack("<HHI", color, 0, 0) for color in (0xf800, 0x7e0, 31, 0xffff, 0x7e0, 31))
    (work / "blocks.dds").write_bytes(b"DDS " + struct.pack("<31I", *(header + pf + [0x401008, 0, 0, 0, 0])) + blocks)
    bmp = struct.pack("<2sIHHI", b"BM", 58, 0, 0, 54) + struct.pack("<IiiHHIIiiII", 40, 1, 1, 1, 24, 0, 4, 0, 0, 0, 0)
    (work / "pixel.bmp").write_bytes(bmp + bytes([11, 21, 31, 0]))
    encoded = ("Texture2D<float4> images[2]:register(t8);RWByteAddressBuffer dst:register(u0);"
               "[numthreads(1,1,1)] void main(){dst.Store4(0,(uint4)round(255*float4("
               "images[0].Load(int3(0,0,0)).r,images[0].Load(int3(0,0,1)).g,"
               "images[0].Load(int3(1,1,2)).b,images[1].Load(int3(0,0,0)).r)));}")
    write_game_uav(encoded, "cs-t8=ResourceBlocks\ncs-t9=ResourcePixel", 0, [255, 255, 255, 31],
                   "[ResourceBlocks]\nfilename=blocks.dds\n[ResourcePixel]\nfilename=pixel.bmp\n")

    # The same mid-gray pixel distinguishes a linear SRV (128) from an sRGB
    # SRV (55) when the GPU samples RGB. Alpha remains a linear channel.
    def png_chunk(kind, payload):
        return struct.pack(">I", len(payload)) + kind + payload + struct.pack(">I", zlib.crc32(kind + payload))

    def gray_png(name, metadata):
        ihdr = struct.pack(">IIBBBBB", 1, 1, 8, 6, 0, 0, 0)
        (work / name).write_bytes(b"\x89PNG\r\n\x1a\n" + png_chunk(b"IHDR", ihdr) + metadata +
                                  png_chunk(b"IDAT", zlib.compress(b"\0" + bytes([128]) * 4)) + png_chunk(b"IEND", b""))

    gray_png("plain.png", b"")
    gray_png("tagged.png", png_chunk(b"sRGB", b"\x01"))
    gray_png("gamma.png", png_chunk(b"gAMA", struct.pack(">I", 45455)))
    gray_png("linear.png", png_chunk(b"gAMA", struct.pack(">I", 100000)))
    texture_fixture("gray.dds", 128)
    header = bytearray((work / "gray.dds").read_bytes()[:128])
    struct.pack_into("<8I", header, 76, 32, 4, int.from_bytes(b"DX10", "little"), 0, 0, 0, 0, 0)
    (work / "tagged.dds").write_bytes(header + struct.pack("<5I", 29, 3, 0, 1, 0) + bytes([128]) * 4)
    (work / "gray.bmp").write_bytes(bmp + bytes([128, 128, 128, 0]))

    # One constant RGB JPEG block. Both files use the same scan and differ only
    # in the ColorSpace SHORT in the Exif sub-IFD (1=sRGB, 65535=uncalibrated).
    def jpeg_segment(marker, payload):
        return b"\xff" + bytes([marker]) + struct.pack(">H", len(payload) + 2) + payload

    for tag in (1, 65535):
        exif = (b"Exif\0\0II*\0\x08\0\0\0" + struct.pack("<HHHIII", 1, 34665, 4, 1, 26, 0) +
                struct.pack("<HHHIHHI", 1, 40961, 3, 1, tag, 0, 0))
        huffman = b"\x01" + bytes(16)
        (work / f"gray-{tag}.jpg").write_bytes(b"\xff\xd8" + jpeg_segment(225, exif) +
            jpeg_segment(219, b"\0" + b"\1" * 64) + jpeg_segment(192, bytes.fromhex("08 0001 0001 03 011100 021100 031100")) +
            jpeg_segment(196, b"\0" + huffman + b"\x10" + huffman) +
            jpeg_segment(218, bytes.fromhex("03 0100 0200 0300 003f00")) + b"\x03\xff\xd9")

    (work / "bgra.dds").write_bytes(header + struct.pack("<5I", 91, 3, 0, 1, 0) + bytes([0, 0, 128, 128]))
    (work / "rgba-line.dds").write_bytes(header + struct.pack("<5I", 28, 2, 0, 1, 0) + bytes([255]) * 4)
    for incompatible in ("bgra.dds", "rgba-line.dds"):
        repair_slot = ("cs-t1=ResourceIncompatible\nif cs-t1->width == 16\n"
                       "cs-t1=ResourceCmdTexture\ncs-t0=ResourceCmdInput\nendif")
        check_dispatch(dispatch_rules.replace("handling=skip", repair_slot) + texture_getters +
                       f"[ResourceIncompatible]\nfilename={incompatible}\n", replacement_input, 1234)
    srgb_slot = "cs-t1=ResourceCmdTexture\nif cs-t1->format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB\ncs-t0=ResourceCmdInput\nendif"
    check_dispatch(dispatch_rules.replace("handling=skip", srgb_slot) + texture_getters + "color_space=sRGB\n",
                   replacement_input, 1234)
    # RGB565 endpoint 0x8410 has R=16/31. The first block covers (0,0).
    gray_blocks = bytearray((work / "blocks.dds").read_bytes())
    struct.pack_into("<HHI", gray_blocks, 128, 0x8410, 0, 0)
    (work / "gray-bc1.dds").write_bytes(gray_blocks)

    def read_colors(cases, system_options=""):
        count = len(cases)
        shader = (f"Texture2D<float4> colors[{count}]:register(t8);RWByteAddressBuffer dst:register(u0);"
                  "[numthreads(1,1,1)]void main(){"
                  + "".join(f"dst.Store2({8*i},(uint2)round(255*colors[{i}].Load(int3(0,0,0)).ra));" for i in range(count)) + "}")
        slots = "\n".join(f"cs-t{8+i}=ResourceColor{i}" for i in range(count))
        resources = "".join(f"[ResourceColor{i}]\nfilename={name}\n" + (f"COLOR_SPACE={mode}\n" if mode else "")
                            for i, (name, mode, _, _) in enumerate(cases))
        words = [channel for _, _, red, alpha in cases for channel in (red, alpha)]
        write_game_uav(shader, slots, 0, words, resources, system_options)

    read_colors([("gray.dds", "", 128, 255), ("gray.dds", "sRgB", 55, 255), ("tagged.dds", "", 55, 128),
                 ("tagged.dds", "LINEAR", 128, 128), ("gray.bmp", "", 128, 255), ("gray.bmp", "sRGB", 55, 255)])
    read_colors([("gray-1.jpg", "", 55, 255), ("gray-65535.jpg", "", 128, 255),
                 ("bgra.dds", "", 55, 128), ("bgra.dds", "Linear", 128, 128),
                 ("gray-bc1.dds", "", 132, 255), ("gray-bc1.dds", "sRGB", 59, 255)])
    png_cases = [("plain.png", "", 128, 128), ("tagged.png", "", 55, 128), ("gamma.png", "", 55, 128),
                 ("linear.png", "", 128, 128), ("tagged.png", "Linear", 128, 128), ("tagged.png", "invalid", 55, 128)]
    for mode in ("off", "on"):
        read_colors(png_cases, f"force_detect_color_space={mode}")
    # The game dispatch has a linear t1, and zeros its UAV when sampled red < 0.5.
    rules = dispatch_rules.replace("handling=skip", "cs-t0=ResourceCmdInput\ncs-t1=ResourceCmdTexture")
    for mode, result in (("linear", replacement_input), ("sRGB", bytes(48))):
        check_dispatch(rules + slot_resources + f"[ResourceCmdTexture]\nfilename=gray.dds\ncolor_space={mode}\n", result, 1234)

    # Capture the game's default SRV at draw time, then read it from a
    # differently numbered register in the next frame's independent dispatch.
    capture_marker = work / "captured-graphics-texture"
    capture_marker.touch()
    (work / "game-output.hlsl").write_text(
        "Texture2D<float4> gameImage:register(t8); RWByteAddressBuffer dst:register(u0);"
        "[numthreads(1,1,1)]void main(){dst.Store(0,(uint)round(255*gameImage.Load(int3(3,0,0)).r));}", encoding="ascii")
    captured_image = (f"[ShaderOverrideCaptureImage]\nhash={int(draw['ps'], 16):016x}\nrun=CommandListCaptureImage\n"
                      "[CommandListCaptureImage]\nResourceGameImage=ref ps-t3\n[ResourceGameImage]\n")
    check_uncaptured_uav(struct.pack("<I", 207) + bytes(44), "cs-t8=ResourceGameImage", captured_image, capture_previous_draw=True)
    # The ordinary game CS consumes a captured SRV without an independent CS.
    # Its root input distinguishes a successful replacement from fallback.
    game_bind = "ResourceBound=ref ResourceGameImage\ncs-t0=ResourceCmdInput\ncs-t1=ResourceBound\nResourceBound=null"
    check_dispatch(dispatch_rules.replace("handling=skip", game_bind) + slot_resources + captured_image,
                   replacement_input, 1234, capture_previous_draw=True)
    copied_image = captured_image.replace("=ref ps-t3", "=copy ps-t3")
    check_uncaptured_uav(struct.pack("<I", 207) + bytes(44), "cs-t8=ResourceGameImage", copied_image, capture_previous_draw=True)
    (work / "game-output.hlsl").write_text(
        "Texture2D<float4> images[2]:register(t8);RWByteAddressBuffer dst:register(u0);"
        "[numthreads(1,1,1)]void main(){dst.Store2(0,(uint2)round(255*float2("
        "images[0].Load(int3(3,0,0)).r,images[1].Load(int3(3,0,0)).r)));}", encoding="ascii")
    mutate = work / "write-after-texture-copy"
    mutate.touch()
    both = copied_image.replace("[ResourceGameImage]", "ResourceLive=ref ps-t3\n[ResourceGameImage]\n[ResourceLive]")
    check_uncaptured_uav(struct.pack("<2I", 207, 239) + bytes(40), "cs-t8=ResourceGameImage\ncs-t9=ResourceLive",
                         both, capture_previous_draw=True)
    # Both implicit assignments take independent copies. The explicit named
    # reference sees the new pixels even after its source name is cleared.
    named = captured_image.replace("ResourceGameImage=ref ps-t3",
        "ResourceSlot=ps-t3\nResourceLive=ref ps-t3\nResourceChoice=ref ResourceLive\n"
        "ResourceSaved=copy ResourceChoice\nResourceGameImage=ResourceSaved\n"
        "ResourceHeld=ref ResourceChoice\nResourceChoice=null\nResourceSaved=null\n"
        "ResourceGameImage=copy ResourceSaved unless_null\nResourceSlot=ResourceChoice unless_null\n"
        "ResourceCleared=ref ResourceSlot\nResourceCleared=ResourceChoice\n")
    named += "[ResourceSlot]\n[ResourceSaved]\n[ResourceLive]\n[ResourceChoice]\n[ResourceHeld]\n[ResourceCleared]\n"
    (work / "game-output.hlsl").write_text(
        "Texture2D<float4> images[5]:register(t8);RWByteAddressBuffer dst:register(u0);"
        "[numthreads(1,1,1)]void main(){[unroll]for(uint i=0;i<5;i++)"
        "dst.Store(4*i,(uint)round(255*images[i].Load(int3(3,0,0)).r));}", encoding="ascii")
    check_uncaptured_uav(struct.pack("<5I", 207, 207, 239, 0, 0) + bytes(28),
                         "cs-t8=ResourceSlot\ncs-t9=ResourceGameImage\ncs-t10=ResourceHeld\n"
                         "cs-t11=ResourceSaved\ncs-t12=ResourceCleared", named, capture_previous_draw=True)
    mutate.unlink()
    files = "[Constants]\nglobal $file_init=0\n" + captured_image.replace("ResourceGameImage=ref ps-t3",
        "if $file_init == 0\n$file_init=1\nResourceWork=ref ResourceLinear\nResourceHeld=ref ResourceWork\nResourceWork=ref ResourceGamma\n"
        "ResourceGameImage=copy ResourceWork\nResourceWork=null\nResourceHeld=ref ResourceEmpty unless_null\nResourceBefore=ref ResourceEmpty\n"
        "ResourceEmpty=ref ResourceGamma\n"
        "ResourceHeld=ref ResourceMissing unless_null\nResourceCleared=ref ResourceGamma\nResourceCleared=null unless_null\nendif")
    files += ("[ResourceLinear]\nfilename=gray.dds\ncolor_space=Linear\n[ResourceGamma]\nfilename=gray.dds\n"
              "color_space=sRGB\n[ResourceWork]\n[ResourceHeld]\n[ResourceBefore]\n[ResourceEmpty]\ntype=Texture2D\n[ResourceCleared]\n")
    (work / "game-output.hlsl").write_text(
        "Texture2D<float4> images[4]:register(t8);RWByteAddressBuffer dst:register(u0);"
        "[numthreads(1,1,1)]void main(){[unroll]for(uint i=0;i<4;i++)"
        "dst.Store(4*i,(uint)round(255*images[i].Load(int3(0,0,0)).r));}", encoding="ascii")
    check_uncaptured_uav(struct.pack("<4I", 128, 55, 0, 0) + bytes(32),
                         "cs-t8=ResourceHeld\ncs-t9=ResourceGameImage\ncs-t10=ResourceCleared\ncs-t11=ResourceBefore", files, capture_previous_draw=True)
    # Write an independent graphics descriptor on each frame. The proxy matches
    # the real game texture hash at CreateShaderResourceView, then the workload
    # copies the physical SRV twice. The original compute t1 stays untouched.
    copied_marker = work / "capture-copied-texture"
    copied_marker.touch()
    (work / "game-output.hlsl").write_text(
        "Texture2D<float4> image:register(t8); RWByteAddressBuffer dst:register(u0);"
        "[numthreads(1,1,1)]void main(){dst.Store(0,(uint)round(255*image.Load(int3(0,0,0)).r));}", encoding="ascii")
    for mode, red in (("Linear", 128), ("sRGB", 55), (None, 255)):
        replace = (f"[TextureOverrideGamePhysical]\nhash=c1d31cff\nthis=ResourceFile\n"
                   f"[ResourceFile]\nfilename=gray.dds\ncolor_space={mode}\n") if mode else ""
        check_uncaptured_uav(struct.pack("<I", red) + bytes(44), "cs-t8=ResourceGameImage", captured_image + replace,
                             capture_previous_draw=True)
        check_uncaptured_uav(struct.pack("<I", red) + bytes(44), "cs-t8=ResourceGameImage", copied_image + replace,
                             capture_previous_draw=True)
    copied_marker.unlink()

    # Assignment, capture and consumption span two frames. The helper changes
    # its alias AFTER binding it, then restores the game slot after capture.
    ordered = (f"[ShaderOverrideOrderedImage]\nhash={int(draw['ps'], 16):016x}\nrun=CommandListBindImage\n"
               "[CommandListBindImage]\nResourceOriginal=ref ps-t3\nResourceChoice=ref ResourceLinear\nps-t3=ref ResourceChoice\n"
               "ResourceChoice=ref ResourceGamma\nrun=CommandListSaveImage\nps-t3=ResourceOriginal\n"
               "ResourceOriginal=ref ps-t3\n[CommandListSaveImage]\nResourceGameImage=ref ResourceGamma\n"
               "ResourceGameImage=ref ps-t3\n[ResourceChoice]\n[ResourceGameImage]\n[ResourceOriginal]\n"
               "[ResourceLinear]\nfilename=gray.dds\ncolor_space=Linear\n[ResourceGamma]\nfilename=gray.dds\ncolor_space=sRGB\n")
    (work / "game-output.hlsl").write_text(
        "Texture2D<float4> image[2]:register(t8); RWByteAddressBuffer dst:register(u0);"
        "[numthreads(1,1,1)]void main(){dst.Store2(0,(uint2)round(255*float2("
        "image[0].Load(int3(0,0,0)).r,image[1].Load(int3(0,0,0)).r)));}", encoding="ascii")
    check_uncaptured_uav(struct.pack("<2I", 128, 255) + bytes(40), "cs-t8=ResourceGameImage\ncs-t9=ResourceOriginal",
                         ordered, capture_previous_draw=True)

    # Enter through checktextureoverride. Each capture observes its source line,
    # including nested run, an optional miss, and clearing a previous binding.
    top_level = (f"[ShaderOverrideOrderedSlots]\nhash={int(draw['ps'], 16):016x}\nchecktextureoverride=ps-t3\n"
                 "[TextureOverrideOrderedSlots]\nhash=c1d31cff\nResourceBefore=ref ps-t3\nps-t3=ResourceLinear\n"
                 "run=CommandListSaveFirst\nps-t3=ResourceGamma\nps-t3=ResourceMissing unless_null\n"
                 "ResourceSecond=ref ps-t3\nResourceAfter=ref ResourceLinear\nResourceKeep=ref ps-t3\nps-t3=null\n"
                 "ResourceAfter=ref ps-t3\nResourceKeep=ref ps-t3 unless_null\nps-t3=ResourceBefore\n"
                 "ps-t3=ResourceAfter unless_null\nResourceOptional=ref ps-t3\nps-t3=ResourceAfter\nResourceRebound=ref ps-t3\n"
                 "[CommandListSaveFirst]\nResourceFirst=ref ps-t3\n"
                 "[ResourceBefore]\n[ResourceFirst]\n[ResourceSecond]\n[ResourceAfter]\n[ResourceKeep]\n[ResourceOptional]\n[ResourceRebound]\n"
                 "[ResourceLinear]\nfilename=gray.dds\ncolor_space=Linear\n[ResourceGamma]\nfilename=gray.dds\ncolor_space=sRGB\n")
    (work / "game-output.hlsl").write_text(
        "Texture2D<float4> image[7]:register(t8);RWByteAddressBuffer dst:register(u0);"
        "[numthreads(1,1,1)]void main(){[unroll]for(uint i=0;i<7;i++)"
        "dst.Store(4*i,(uint)round(255*image[i].Load(int3(0,0,0)).r));}", encoding="ascii")
    captured_inputs = ("cs-t8=ResourceBefore\ncs-t9=ResourceFirst\ncs-t10=ResourceSecond\ncs-t11=ResourceAfter\n"
                       "cs-t12=ResourceKeep\ncs-t13=ResourceOptional\ncs-t14=ResourceRebound")
    for restore, last, kept in (("null", 0, 55), ("null unless_null", 0, 55), ("ResourceBefore", 255, 255)):
        check_uncaptured_uav(struct.pack("<7I", 255, 128, 55, last, kept, 255, last) + bytes(20),
                             captured_inputs, top_level.replace("ps-t3=null", f"ps-t3={restore}"), capture_previous_draw=True)
    copy_empty = top_level.replace("ResourceAfter=ref ps-t3", "ResourceAfter=copy ps-t3").replace(
        "ResourceKeep=ref ps-t3 unless_null", "ResourceKeep=copy ps-t3 unless_null")
    check_uncaptured_uav(struct.pack("<7I", 255, 128, 55, 0, 55, 255, 0) + bytes(20),
                         captured_inputs, copy_empty, capture_previous_draw=True)
    capture_marker.unlink()

    typed_output = ("RWBuffer<uint> dst:register(u1);[numthreads(3,1,1)] void main(uint3 id:SV_DispatchThreadID)"
                    "{uint n;dst.GetDimensions(n);dst[id.x]=40+n+id.x;}")
    write_game_uav(typed_output, "", 1, [43, 44, 45])
    (work / "late-game-uav").touch()
    write_game_uav(typed_output, "", 7, [43, 44, 45])
    check_uncaptured_uav(bytes(28) + struct.pack("<3I", 43, 44, 45) + bytes(8))
    (work / "late-game-uav").unlink()
    (work / "null-game-uav").touch()
    write_game_uav(typed_output, "", 0, [])
    (work / "null-game-uav").unlink()
    write_game_uav(typed_output, "cs-u1=null", 0, [])
    raw_output = ("RWByteAddressBuffer dst:register(u2);[numthreads(1,1,1)] void main()"
                  "{uint n;dst.GetDimensions(n);dst.Store2(4,uint2(n,67));}")
    write_game_uav(raw_output, "", 5, [16, 67])
    write_game_uav(raw_output, "cs-u2=ResourceCmdOutput", 0, [])
    structured_output = ("RWStructuredBuffer<uint2> dst:register(u3);[numthreads(1,1,1)] void main()"
                         "{uint n,s;dst.GetDimensions(n,s);dst[1]=uint2(n,s);}")
    write_game_uav(structured_output, "", 6, [2, 8])
    append = ("AppendStructuredBuffer<uint2> dst:register(u3);[numthreads(1,1,1)] void main()"
              "{dst.Append(uint2(69,70));}")
    write_game_uav(append, "", 6, [69, 70])
    decrement = ("RWStructuredBuffer<uint2> dst:register(u3);[numthreads(1,1,1)] void main()"
                 "{uint i=dst.DecrementCounter();dst[i]=uint2(71,72);}")
    write_game_uav(decrement, "", 4, [71, 72])
    write_game_uav(append, "cs-u3=null", 0, [])
    write_game_uav(append.replace("register(u3)", "register(u4)"), "", 0, [])
    (work / "counter-game-uav").touch()
    live_append = append.replace("register(u3)", "register(u1)")
    write_game_uav(live_append, "", 6, [69, 70])
    (work / "late-game-uav").touch()
    write_game_uav(live_append, "", 4, [69, 70])
    check_uncaptured_uav(bytes(16) + struct.pack("<2I", 69, 70) + bytes(24))
    (work / "late-game-uav").unlink()
    (work / "null-game-uav").touch()
    write_game_uav(live_append, "", 0, [])
    check_uncaptured_uav(bytes(48))
    (work / "null-game-uav").unlink()
    (work / "counter-game-uav").unlink()
    root_raw = ("RWByteAddressBuffer dst:register(u4);[numthreads(1,1,1)] void main()"
                "{uint n;dst.GetDimensions(n);dst.Store2(4,uint2(n,68));}")
    write_game_uav(root_raw, "", 5, [32, 68])
    write_game_uav(root_raw, "cs-u4=null", 0, [])
    (work / "omit-root-uav").touch()
    write_game_uav(root_raw, "", 0, [])
    (work / "omit-root-uav").unlink()
    write_game_uav(typed_output.replace("register(u1)", "register(u4)"), "", 0, [])
    aliasing_outputs = ("RWByteAddressBuffer root:register(u4);RWBuffer<uint> table:register(u1);"
                        "[numthreads(1,1,1)] void main(){root.Store(0,77);table[0]=88;}")
    write_game_uav(aliasing_outputs, "", 0, [])
    write_game_uav(aliasing_outputs, "cs-u4=null", 1, [88])
    root_triples = ("RWStructuredBuffer<uint3> dst:register(u4);[numthreads(1,1,1)] void main()"
                    "{uint n,s;dst.GetDimensions(n,s);dst[1]=uint3(n,s,69);}")
    write_game_uav(root_triples, "", 7, [2, 12, 69])
    check_uncaptured_uav(bytes(28) + struct.pack("<3I", 2, 12, 69) + bytes(8))
    two_outputs = ("RWBuffer<uint> a:register(u1);RWByteAddressBuffer b:register(u2);"
                   "[numthreads(1,1,1)] void main(){a[0]=99;b.Store(4,55);}")
    write_game_uav(two_outputs, "", 0, [])
    write_game_uav(two_outputs, "cs-u1=null", 5, [55])
    redirected = dispatch_rules.replace("handling=skip",
        "run=CustomShaderGameOutput\nif compute_dispatch_succeeded\ncs-t0=ResourceCmdOutput\nelse\nhandling=skip\nendif")
    for slot in ("u2", "u4"):
        (work / "game-output.hlsl").write_text(
            f"RWByteAddressBuffer dst:register({slot});[numthreads(3,1,1)] void main(uint3 id:SV_DispatchThreadID)"
            "{dst.Store4(id.x*16,uint4(3,5,7,11));}", encoding="ascii")
        check_dispatch(redirected + f"[CustomShaderGameOutput]\ncs=game-output.hlsl\ncs-{slot}=ResourceCmdOutput\ndispatch=1,1,1\n"
                       + slot_resources, struct.pack("<4I", 3, 5, 7, 11) * 3, 1234)
    # Feed the result of the independent shader into the game's t0. The captured game UAV
    # now exposes the actual bytes read through both custom CBVs and the restored game constants.
    (work / "custom-constants.hlsl").write_text(
        "cbuffer First:register(b2){uint4 head:packoffset(c0);uint4 tail:packoffset(c15);};"
        "cbuffer Second:register(b5){uint4 other;};RWStructuredBuffer<uint> dst:register(u0);"
        "[numthreads(3,1,1)] void main(uint3 id:SV_DispatchThreadID){"
        "uint4 v=head^tail^other^uint4(1,2,3,4);"
        "for(uint k=0;k<4;++k) dst[id.x*4+k]=v[k];}", encoding="ascii")
    constants_rule = dispatch_rules.replace("handling=skip",
        "run=CustomShaderCB\nif compute_dispatch_succeeded\ncs-t0=ResourceCBOutput\nelse\nhandling=skip\nendif")
    constant_sections = (cb_resources + other_resource +
        "[ResourceCBOutput]\ntype=RWStructuredBuffer\nstride=4\narray=12\n"
        "[CustomShaderCB]\ncs=custom-constants.hlsl\ncs-u0=ResourceCBOutput\n")
    def custom_constants(bindings, words, extra=""):
        check_dispatch(constants_rule + constant_sections + bindings + "\ndispatch=1,1,1\n" + extra,
                       bytes(48) if words is None else struct.pack("<4I", *(v ^ (k + 1) for k, v in enumerate(words))) * 3,
                       1234)
    zero_words = (0, 0, 0, 0)
    (work / "dispatch-mask.buf").write_bytes(page)
    custom_constants("ResourceAlias=ref ResourceMask\ncs-cb2=ref ResourceAlias\nResourceAlias=ref ResourceOther\n"
                     "cs-cb5=ResourceOther", tuple(a ^ b ^ c for a, b, c in zip(masks, tail, other)))
    custom_constants("ResourceCopy=copy ResourceMask\ncs-cb2=ResourceCopy\ncs-cb5=null",
                     tuple(a ^ b for a, b in zip(masks, tail)))
    (work / "dispatch-mask.buf").write_bytes(bytes.fromhex("aa bb cc dd ee ff"))
    custom_constants("cs-cb2=ResourceMask\ncs-cb5=null", (0xddccbbaa, 0xffee, 0, 0))
    custom_constants("cs-cb2=null\ncs-cb5=null", zero_words)
    custom_constants("cs-cb2=ResourceMissing\ncs-cb5=null", None)
    custom_constants("cs-cb2=ResourceMask", None)
    # The nested shader first writes a short UAV, then the outer shader reads it as a CBV.
    # A dispatch that binds that same UAV for writing as well must fail.
    nested = ("[CustomShaderProduce]\ncs=cmd-dispatch.hlsl\ncs-u0=ResourceProduced\ndispatch=1,1,1\n"
              "[ResourceProduced]\ntype=RWStructuredBuffer\nstride=4\narray=1\n")
    producer = "cs-cb5=null\nrun=CustomShaderProduce\ncs-cb2=ResourceProduced\n"
    custom_constants(producer + "cs-u0=ResourceCBOutput", (37, 0, 0, 0), nested)
    custom_constants(producer + "cs-u0=ResourceProduced", None, nested)
    # The shader sees two native descriptor ranges via an offset table. Only b1 permits
    # writes after Close. The host forwards the custom output with neutral constants.
    (work / "inherited.hlsl").write_text(
        "cbuffer V:register(b1){uint4 head:packoffset(c0);uint4 tail:packoffset(c15);uint4 beyond:packoffset(c16);};"
        "cbuffer S:register(b2){uint4 stable:packoffset(c15);};RWStructuredBuffer<uint> dst:register(u0);"
        "[numthreads(3,1,1)] void main(uint3 id:SV_DispatchThreadID){"
        "uint4 v=head+tail+beyond+stable+100;for(uint k=0;k<4;++k) dst[id.x*4+k]=v[k];}", encoding="ascii")
    inherited = constants_rule.replace("cs-t0=ResourceCBOutput",
        "cs-t0=ResourceCBOutput\ncs-cb0=null\ncs-cb1=null\ncs-cb2=null")
    inherited += constant_sections.replace("custom-constants.hlsl", "inherited.hlsl")
    def check_inherited(extra, words):
        check_dispatch(inherited + extra + "\ndispatch=1,1,1\n", struct.pack("<4I", *words) * 3, 1234)
    check_inherited("", (111, 112, 113, 114))
    (work / "late-game-cbv").touch()
    check_inherited("", (160, 163, 166, 169))
    check_inherited("cs-cb1=null", (110, 111, 112, 113))
    check_inherited("cs-cb1=ResourceOther", tuple(110 + i + word for i, word in enumerate(other)))
    (work / "late-game-cbv").unlink()
    (work / "null-game-cbv").touch()
    check_inherited("", (110, 111, 112, 113))
    (work / "null-game-cbv").unlink()
    (work / "null-static-cbv").touch()
    check_inherited("", (101, 101, 101, 101))
    (work / "null-static-cbv").unlink()
    (work / "inherited-root.hlsl").write_text(
        "cbuffer Base:register(b0){uint4 base;};cbuffer Other:register(b1){uint4 table;};"
        "cbuffer Root:register(b6){uint4 head:packoffset(c0);uint4 tail:packoffset(c15);"
        "uint4 next:packoffset(c16);uint4 beyond:packoffset(c32);};RWStructuredBuffer<uint> dst:register(u0);"
        "[numthreads(3,1,1)] void main(uint3 id:SV_DispatchThreadID){"
        "uint4 v=100+base+table+head+tail+next+beyond;for(uint k=0;k<4;++k) dst[id.x*4+k]=v[k];}", encoding="ascii")
    root_rules = inherited.replace("inherited.hlsl", "inherited-root.hlsl")
    def check_root(extra, words):
        check_dispatch(root_rules + extra + "\ndispatch=1,1,1\n",
                       bytes(48) if words is None else struct.pack("<4I", *words) * 3, 1234)
    root_result = (192, 195, 198, 201)
    check_root("", root_result)
    check_root("cs-cb6=null", (102,) * 4)
    check_root("cs-cb6=ResourceOther", tuple(102 + w for w in other))
    for marker in ("short-upload-root", "short-default-root"):
        (work / marker).touch()
        check_root("", (109, 115, 102, 102))
        (work / marker).unlink()
    for marker in ("omit-root-cbv", "indirect-root-cbv"):
        (work / marker).touch()
        check_root("", None)
        if marker == "indirect-root-cbv":
            (work / "rebind-root-cbv").touch()
            check_root("", root_result)
            (work / "rebind-root-cbv").unlink()
        (work / marker).unlink()
    inline_shader = (
        "cbuffer A:register(b3){uint4 head:packoffset(c0);uint4 mid:packoffset(c1);"
        "uint4 tail:packoffset(c2);uint4 beyond:packoffset(c16);};"
        "cbuffer B:register(b4){uint4 extra;};RWStructuredBuffer<uint> dst:register(u0);"
        "[numthreads(3,1,1)] void main(uint3 id:SV_DispatchThreadID){"
        "uint4 v=100+head+tail+beyond+extra;for(uint k=0;k<4;++k) dst[id.x*4+k]=v[k];}")
    (work / "inline.hlsl").write_text(inline_shader, encoding="ascii")
    (work / "inline-mid.hlsl").write_text(inline_shader.replace("100+head", "100+mid+head"), encoding="ascii")
    def check_inline(words, override="", middle=False):
        filename = "inline-mid.hlsl" if middle else "inline.hlsl"
        rules = inherited.replace("inherited.hlsl", filename) + override + "\ndispatch=1,1,1\n"
        check_dispatch(rules, bytes(48) if words is None else struct.pack("<4I", *words) * 3, 1234)
    original_inline = (104, 108, 116, 132)
    check_inline(original_inline)
    check_inline((107, 114, 128, 231), middle=True)
    check_inline((100,) * 4, "cs-cb3=null")
    check_inline(tuple(100 + n for n in other), "cs-cb3=ResourceOther")
    (work / "partial-inline-constants").touch()
    check_inline(original_inline)
    check_inline(None, middle=True)
    (work / "partial-inline-constants").unlink()
    (work / "indirect-inline-constants").touch()
    # The indirect signature clears only head.x. The restored host XORs that change into lane zero.
    check_inline((101 ^ 3, 108, 116, 132))
    (work / "indirect-inline-constants").unlink()
    (work / "inherited-srv.hlsl").write_text(
        "Texture2D<float4> tex:register(t1);Buffer<uint> typed:register(t3);"
        "StructuredBuffer<uint4> blocks:register(t4);ByteAddressBuffer raw:register(t5);"
        "RWStructuredBuffer<uint> dst:register(u0);[numthreads(3,1,1)] void main(uint3 id:SV_DispatchThreadID){"
        "uint4 v=uint(255*tex.Load(int3(0,0,0)).r)+blocks[0]+blocks[1]+raw.Load4(0)+raw.Load4(16);"
        "for(uint k=0;k<4;++k) dst[id.x*4+k]=v[k]+typed[k]+typed[4];}", encoding="ascii")
    srv_rules = inherited.replace("inherited.hlsl", "inherited-srv.hlsl")
    def check_srv(start, step, override="", sections=""):
        words = tuple(start + i * step for i in range(4))
        check_dispatch(srv_rules + override + "\ndispatch=1,1,1\n" + sections, struct.pack("<4I", *words) * 3, 1234)
    check_srv(335, 3)
    # The 16x8 game gradient plus its DX11-style texture description hashes to c1d31cff.
    (work / "rewrite-game-texture").touch()
    for shade in (153, 204):
        filename = f"replacement-{shade}.dds"
        texture_fixture(filename, shade)
        check_srv(80 + shade, 3, sections="[TextureOverrideGameImage]\nhash=c1d31cff\nthis=ResourceGameImage\n"
                                          f"[ResourceGameImage]\nfilename={filename}\n")
    (work / "rewrite-game-texture").unlink()
    check_srv(315, 2, "cs-t3=null")
    (work / "srv-input.buf").write_bytes(struct.pack("<4I", 90, 91, 92, 93))
    check_srv(405, 3, "cs-t3=ResourceSrvInput",
              "[ResourceSrvInput]\ntype=Buffer\nformat=R32_UINT\nfilename=srv-input.buf\n")
    (work / "late-game-srv").touch()
    check_srv(325, 3)
    (work / "late-game-srv").unlink()
    (work / "null-static-srv").touch()
    check_srv(315, 2)
    (work / "null-static-srv").unlink()
    (work / "wrong-game-srv").touch()
    check_srv(295, 2)
    (work / "wrong-game-srv").unlink()
    # The same native t0 address can back either untyped HLSL declaration.
    for declaration, load in (("ByteAddressBuffer", "src.Load(i*4)"), ("StructuredBuffer<uint>", "src[i]")):
        (work / "root-srv.hlsl").write_text(
            f"{declaration} src:register(t0);RWStructuredBuffer<uint> dst:register(u0);"
            "[numthreads(3,1,1)] void main(uint3 id:SV_DispatchThreadID){"
            f"for(uint k=0;k<4;++k){{uint i=id.x*4+k;dst[i]=1+{load};}}}}", encoding="ascii")
        root_srv_rules = inherited.replace("inherited.hlsl", "root-srv.hlsl")
        for override, data in (("", expected), ("cs-t0=null", bytes(48)), ("cs-t0=ResourceCmdInput", replacement_input)):
            result = struct.pack("<12I", *(word + 1 for word in struct.unpack("<12I", data)))
            check_dispatch(root_srv_rules + override + "\ndispatch=1,1,1\n" + slot_resources, result, 1234)
    (work / "root-typed.hlsl").write_text(
        "Buffer<uint> src:register(t0);RWStructuredBuffer<uint> dst:register(u0);"
        "[numthreads(3,1,1)] void main(uint3 id:SV_DispatchThreadID){dst[4*id.x]=src[id.x]+1;}", encoding="ascii")
    check_dispatch(inherited.replace("inherited.hlsl", "root-typed.hlsl") + "dispatch=1,1,1\n", bytes(48), 1234)
    (work / "root-offset.hlsl").write_text(
        "StructuredBuffer<uint3> src:register(t6);RWStructuredBuffer<uint> dst:register(u0);"
        "[numthreads(3,1,1)] void main(uint3 id:SV_DispatchThreadID){uint count,stride;src.GetDimensions(count,stride);"
        "uint3 xyz=src[1];dst[4*id.x]=count;dst[4*id.x+1]=stride;dst[4*id.x+2]=xyz.y;dst[4*id.x+3]=xyz.z;}",
        encoding="ascii")
    offset_rules = inherited.replace("inherited.hlsl", "root-offset.hlsl") + "dispatch=1,1,1\n"
    check_dispatch(offset_rules, (struct.pack("<2I", 2, 12) + expected[32:40]) * 3, 1234)
    (work / "omit-root-srv").touch()
    check_dispatch(offset_rules, bytes(48), 1234)
    (work / "omit-root-srv").unlink()
    cfg.write_text(base_config.replace("[Constants]", "[Constants]\nglobal persist $root_read=0") +
                   f"\n[Include]\nuser_config=root-read.ini\n[ShaderOverrideNormalRoot]\nhash={int(dispatch['cs'], 16):016x}\n"
                   "run=CustomShaderCB\nif compute_dispatch_succeeded\n$root_read=1\nendif\n" +
                   constant_sections.replace("custom-constants.hlsl", "root-offset.hlsl") + "dispatch=1,1,1\n", encoding="utf-8")
    call("reload")
    frame = call("status")["present"]
    until(lambda: call("status")["present"], lambda current: current >= frame + 3)
    cfg.write_text(base_config, encoding="utf-8")
    call("reload")
    require("$root_read = 1" in (work / "root-read.ini").read_text(encoding="utf-8-sig").splitlines(),
            "inherit the offset default-heap root with live capture disabled")
    # A matching regex alone must be able to issue the same independent CS.
    for binding, output in (("ResourceAux", expected), ("null", expected), ("ResourceMissing", bytes(48))):
        cfg.write_text(base_config + "\n[ShaderRegexAux]\nshader_model=cs_5_0\nrun=CustomShaderAux\n"
                       "if compute_dispatch_succeeded == 0\nhandling=skip\nendif\n"
                       + custom_section.replace("cs-u0=ResourceAux", f"cs-u0={binding}"), encoding="utf-8")
        call("reload")
        aux = finish(call("live_capture", call="dispatch", kind="uav", slot=0, length=48))
        require(captured_bytes(aux, "after") == output, (binding, aux))
    # A phase-qualified regex command alone must enable the dispatch hook.
    cfg.write_text(base_config + "\n[ShaderRegexOnly]\nshader_model=cs_5_0\npre handling=skip\n", encoding="utf-8")
    call("reload")
    regex_only = finish(call("live_capture", call="dispatch", kind="uav", slot=0, length=48))
    require(captured_bytes(regex_only, "after") == bytes(48), regex_only)
    with cfg.open("a", encoding="utf-8") as config:
        config.write("post dispatch=thread_group_count_x,1,1\n")
    call("reload")
    replayed = finish(call("live_capture", call="dispatch", kind="uav", slot=0, length=48))
    require(captured_bytes(replayed, "after") == expected, replayed)
    cfg.write_text(base_config, encoding="utf-8")
    call("reload")
    removed = finish(call("live_capture", call="dispatch", kind="uav", slot=0, length=48))
    require(captured_bytes(removed, "after") == expected, removed)
    call("hotkey", action="F9")
    until(lambda: call("status"), lambda v: not v["shader_dump_busy"])
    shaders = call("shaders")["items"]
    require(shaders, "F9 produced no shader bytecode")
    require(base64.b64decode(call("shader", name=shaders[0])["bytes_base64"]).startswith(b"DXBC"), shaders)

    # Exercise ShaderFixes through the published proxy. F9's original binary
    # would take precedence over source, so remove only this fixture's CS dump.
    cs_dump = f"{int(dispatch['cs'], 16):016x}-cs.bin"
    require(cs_dump in shaders, (dispatch, shaders))
    require(all((fixes / name).is_file() for name in (cs_dump, "ShaderUsage.txt", "ShaderAnalysis.txt",
                                                       "pso_log.txt", "PsoResourceSummaryDX12.txt")), fixes)
    require(not (work / "ShaderFixes").exists(), "F9 wrote to the default directory despite override_directory")
    check_dispatch(dispatch_rules, bytes(48), 13)  # An explicit CS masks its regex commands only.
    (fixes / cs_dump).unlink()
    # F9 exported original bytecode. Remove just the PS file and observe
    # stage-specific command linkage through real draws and F10 persistence.
    ps_file = fixes / f"{int(draw['ps'], 16):016x}-ps.bin"
    require(ps_file.is_file() and any(fixes.glob("*-vs.bin")), shaders)
    command_rules = (base_config + "\n[Include]\nuser_config=stage-results.ini\n[Constants]\n"
                     "global persist $by_hash=0\nglobal persist $by_ps=0\nglobal persist $by_vs=0\nglobal $pair=2\nglobal persist $gpu_pair_seen=0\n"
                     "global $bias=-4\n$bias=20\nglobal persist $runtime_bias=0\nglobal persist $ps_index=0\nglobal persist $vs_index=0\nglobal persist $cs_unbound=0\n"
                     f"[ShaderOverrideExact]\nhash={int(draw['ps'], 16):016x}\nfilter_index=$bias-2.25\nrun=CommandListHash\n"
                     "[CommandListHash]\npreset=FromDrawAndDispatch\n$by_hash=37\n$runtime_bias=$bias\n$ps_index=ps\n$vs_index=vs\n$cs_unbound=cs === -0.0\n"
                     f"[ShaderOverridePresetCompute]\nhash={int(dispatch['cs'], 16):016x}\npreset=PresetFromDrawAndDispatch\n"
                     "[PresetFromDrawAndDispatch]\nunique_triggers_required=2\n$pair=13\n[Present]\n$gpu_pair_seen=$pair\n"
                     "[ShaderRegexPixel]\nshader_model=ps_5_0\nrun=CommandListPixel\n"
                     f"[ShaderRegexPixel.Pattern]\n{literal}\n[CommandListPixel]\n$by_ps=41\n"
                     "[ShaderRegexVertex]\nshader_model=vs_5_0\nfilter_index=8.5\nrun=CommandListVertex\n"
                     "[CommandListVertex]\n$by_vs=43\n")
    cfg.write_text(command_rules, encoding="utf-8")
    call("reload")
    wait_for_draws()
    original_ps = ps_file.read_bytes()
    ps_file.unlink()
    call("reload")
    stage_results = work / "stage-results.ini"
    masked = stage_results.read_text(encoding="utf-8-sig").splitlines()
    require("$gpu_pair_seen = 13" in masked, f"draw and compute commands must both signal the preset: {masked}")
    require(all(line in masked for line in ("$by_hash = 37", "$by_ps = 0", "$by_vs = 0")), masked)
    require(all(line in masked for line in ("$ps_index = -6.25", "$runtime_bias = 20", "$vs_index = 0", "$cs_unbound = 1")), masked)
    # With the PS dump removed and its direct index omitted, the first
    # matching regex supplies the index even if that group has no commands.
    cfg.write_text(command_rules.replace("filter_index=$bias-2.25", "") +
                   "\n[ShaderRegexAIndex]\nshader_model=ps_5_0\nfilter_index=$bias+11.5\n"
                   f"[ShaderRegexAIndex.Pattern]\n{literal}\n"
                   "[ShaderRegexBIndex]\nshader_model=ps_5_0\nfilter_index=13\n", encoding="utf-8")
    call("reload")
    wait_for_draws()
    cfg.write_text(base_config, encoding="utf-8")
    call("reload")
    unmasked = stage_results.read_text(encoding="utf-8-sig").splitlines()
    require(all(line in unmasked for line in ("$by_hash = 37", "$by_ps = 41", "$by_vs = 0")), unmasked)
    require(all(line in unmasked for line in ("$ps_index = 7.5", "$vs_index = 0", "$cs_unbound = 1")), unmasked)
    ps_file.write_bytes(original_ps)
    fix = fixes / (Path(cs_dump).stem + "_replace.txt")
    fix.write_text("RWByteAddressBuffer dst:register(u7); [numthreads(3,1,1)] "
                   "void main(uint3 id:SV_DispatchThreadID){dst.Store4(id.x*16,uint4(1,2,3,4));}", encoding="ascii")
    cfg.write_text(compute_regex_config, encoding="utf-8")
    call("reload")
    file_rejected = finish(call("live_capture", call="dispatch", kind="uav", slot=0, length=48))
    require(captured_bytes(file_rejected, "after") == patch_bytes,
            "a rejected first explicit CS should use the matching ShaderRegex")
    cfg.write_text(invalid_slot, encoding="utf-8")
    call("reload")
    both_rejected = finish(call("live_capture", call="dispatch", kind="uav", slot=0, length=48))
    require(captured_bytes(both_rejected, "after") == expected,
            "two incompatible compute shaders should fall back to the game")
    fix.with_suffix(".bin").unlink()
    cfg.write_text(base_config, encoding="utf-8")
    fix.write_text("RWByteAddressBuffer dst:register(u0); [numthreads(3,1,1)] "
                   "void main(uint3 id:SV_DispatchThreadID){dst.Store4(id.x*16,uint4(11,22,33,44));}", encoding="ascii")
    call("reload")
    compiled = finish(call("live_capture", call="dispatch", kind="uav", slot=0, length=48))
    require(captured_bytes(compiled, "after") == struct.pack("<4I", 11, 22, 33, 44) * 3, compiled)
    check_dispatch(custom_rules, struct.pack("<4I", 11, 22, 33, 44) * 3, 153)
    cached = fix.with_suffix(".bin")
    require(fix.stat().st_mtime_ns == cached.stat().st_mtime_ns, cached)
    require(cached.name in call("shaders")["items"] and
            base64.b64decode(call("shader", name=cached.name)["bytes_base64"]) == cached.read_bytes(), cached)
    existing_binary = fixes / cs_dump
    existing_binary.write_bytes(cached.read_bytes())
    before_dump = existing_binary.stat().st_mtime_ns
    call("hotkey", action="F9")
    until(lambda: call("status"), lambda v: not v["shader_dump_busy"])
    require(existing_binary.read_bytes() == cached.read_bytes() and existing_binary.stat().st_mtime_ns == before_dump,
            "F9 must preserve an installed replacement")
    # The source compiles, but the game's compute root signature has no u7.
    existing_binary.unlink()
    working_source = fix.read_text(encoding="ascii")
    fix.write_text(working_source.replace("register(u0)", "register(u7)"), encoding="ascii")
    cached.unlink()
    call("reload")
    driver_fallback = finish(call("live_capture", call="dispatch", kind="uav", slot=0, length=48))
    require(captured_bytes(driver_fallback, "after") == struct.pack("<4I", 11, 22, 33, 44) * 3,
            "the running game lost its previous dispatch shader after native PSO rejection")
    require(cached.is_file(), "compilation succeeded before pipeline validation")
    fix.write_text(working_source.replace("11,22,33,44", "12,23,34,45"), encoding="ascii")
    cached.unlink()
    call("reload")
    repaired = finish(call("live_capture", call="dispatch", kind="uav", slot=0, length=48))
    require(captured_bytes(repaired, "after") == struct.pack("<4I", 12, 23, 34, 45) * 3, repaired)
    # Switch to an absolute path while the old good fix is still installed.
    config_text = cfg.read_text(encoding="utf-8")
    long_directory = work / "Set B"
    while len(str(long_directory)) <= 520:
        long_directory /= "shader-patches"
    alternate = Path("\\\\?\\" + str(long_directory))
    alternate.mkdir(parents=True)
    rejected = alternate / fix.name
    rejected.write_text("#error first fix in a different directory", encoding="ascii")
    included = work / "shader-path.ini"
    included.write_text("[Rendering]\noverride_directory=" + str(alternate) + "\n", encoding="utf-8")
    cfg.write_text(config_text.replace("override_directory=补丁 A/Shaders\n", "") +
                   "\n[Include]\ninclude=shader-path.ini\n", encoding="utf-8")
    call("reload")
    require(Path(call("status")["shader_fixes_path"]) == alternate, alternate)
    require(not call("shaders")["items"], "old directory leaked into shader listing")
    call("shader", name=cached.name, expect_error="unavailable")
    switched = finish(call("live_capture", call="dispatch", kind="uav", slot=0, length=48))
    require(captured_bytes(switched, "after") == expected, "a broken first fix inherited the old directory's shader")
    rejected.unlink()
    call("hotkey", action="F9")
    until(lambda: call("status"), lambda v: not v["shader_dump_busy"])
    require(cs_dump in call("shaders")["items"] and (alternate / cs_dump).is_file(), alternate)
    require(all((alternate / item).is_file() for item in ("ShaderUsage.txt", "ShaderAnalysis.txt",
                                                          "pso_log.txt", "PsoResourceSummaryDX12.txt")), alternate)
    require(cached.is_file() and fix.is_file(), "switching directories changed the old files")
    fixes = alternate
    (fixes / cs_dump).unlink()

    # Edit the actual F9 disassembly and exercise the DXBC assembler through the proxy.
    asm = (fixes / cs_dump).with_suffix(".txt")
    listing = asm.with_suffix(".asm.txt").read_text(encoding="ascii").rstrip("\0").splitlines()
    stores = [i for i, line in enumerate(listing) if line.lstrip().startswith("store_raw ")]
    require(len(stores) == 1, listing)
    store = listing[stores[0]].split(",", 2)
    require(len(store) == 3, store)
    listing[stores[0]] = ",".join(store[:2]) + ", l(9, 8, 7, 6)"
    asm.write_text("\n".join(listing) + "\n", encoding="ascii")
    call("reload")
    assembled = finish(call("live_capture", call="dispatch", kind="uav", slot=0, length=48))
    require(captured_bytes(assembled, "after") == struct.pack("<4I", 9, 8, 7, 6) * 3, assembled)
    asm_cache = asm.with_suffix(".bin")
    require(asm.stat().st_mtime_ns == asm_cache.stat().st_mtime_ns, asm_cache)
    asm.unlink()
    asm_cache.unlink()
    call("reload")
    restored = finish(call("live_capture", call="dispatch", kind="uav", slot=0, length=48))
    require(captured_bytes(restored, "after") == expected, restored)

    cfg.write_text(config_text.replace("override_directory=补丁 A/Shaders", "override_directory="), encoding="utf-8")
    call("reload")
    require(call("status")["shader_fixes_path"] == "" and not call("shaders")["items"], "empty directory disables file fixes")
    call("shader", name=cs_dump, expect_error="disabled")
    call("hotkey", action="F9")
    until(lambda: call("status"), lambda v: not v["shader_dump_busy"])
    require(not (work / "ShaderFixes").exists(), "disabled F9 created the default directory")
    cfg.write_text(config_text.replace("override_directory=补丁 A/Shaders\n", ""), encoding="utf-8")
    call("reload")
    default = work / "ShaderFixes"
    require(Path(call("status")["shader_fixes_path"]) == default, "omitting the option restores the DX12 default")
    call("hotkey", action="F9")
    until(lambda: call("status"), lambda v: not v["shader_dump_busy"])
    require(cs_dump in call("shaders")["items"] and (default / cs_dump).is_file(), default)

    (work / "recreate").touch()
    until(lambda: (work / "recreated").exists(), bool)
    require(call("status")["present"] > 0, "Present stopped after rebuilding the swap chain")

    (work / "stall").touch()
    stalled = until(lambda: call("monitor_poll", limit=128),
                    lambda v: any(s["state"] == "no_progress" for s in v["sessions"]), timeout=8)
    require(any(event["kind"] == "debug" for event in stalled["events"]), stalled)
    require("DX12" in call("log_tail")["text"], "log unavailable during stall")
    (work / "crash").touch()
    exited = until(lambda: call("monitor_poll", after_seq=stalled["next_seq"], limit=128),
                   lambda v: any(s["state"] == "exited" for s in v["sessions"]), timeout=30)
    require(exited["sessions"][0]["exit_code"] == 0xe0421234, exited["sessions"])
    seq = stalled["next_seq"]
    while not any(event["kind"] == "failure" and event.get("detail") == 0xe0421234 for event in exited["events"]):
        require(exited["next_seq"] > seq, exited)
        seq = exited["next_seq"]
        exited = call("monitor_poll", after_seq=seq, limit=128)
    with (work / "d3d12_log.txt").open(encoding="utf-8", errors="replace") as log:
        require(any("DX12ShaderFixFallback" in line and f"ShaderRegex {Path(cs_dump).stem} (game)" in line for line in log),
                "expected native validation and fallback for the incompatible regex shader")
        require(any("DX12ShaderFixFallback" in line and f"{Path(cs_dump).stem} (ShaderRegex)" in line for line in log),
                "missing native pipeline fallback to the regex compute shader")
        require(any("DX12ShaderFixFallback" in line and f"{Path(cs_dump).stem} (previous)" in line for line in log),
                "missing native pipeline rejection warning for the previous compute shader")
    crash_log = call("log_tail")["text"]
    require("DX12Crash" in crash_log, "missing crash report")
    dumps = call("crash_dumps")
    require(dumps["items"], "missing minidump after WARP workload crash")
    dump = dumps["items"][0]["name"]
    state = client.tool("crash_dump_state", directory=str(work), name=dump)
    require(state["pid"] == pid and state["exception"]["code"] == "0xe0421234", state)
    require(state["thread_id"] == state["exception"]["thread_id"] and "rsp" in state["registers"], state)
    ranges = call("crash_dump_regions", name=dump)
    require(ranges["total"] > 0, ranges)
    virtual = call("crash_dump_regions", name=dump, view="virtual")
    require(virtual["total"] > 0 and any(region["state"] for region in virtual["items"]), virtual)
    stack = call("crash_dump_read", name=dump, address=state["registers"]["rsp"], length=16)
    require(stack["complete"] and len(base64.b64decode(stack["bytes_base64"])) == 16, stack)
    absent = call("crash_dump_read", name=dump, address="0x0", length=16)
    require(not absent["complete"] and absent["bytes"] == 0, absent)
    call("crash_dump_state", name="../" + dump, expect_error="timestamped DX12 crash dump")
    report = {"status": "passed", "trace_events": trace["events"], "captured_resource_bytes": len(decoded),
              "shader_files": len(shaders), "dhash": hash_job["dhash"],
              "regex_first_reload": [line for line in first_result if line.startswith("$regex_")],
              "regex_second_reload": [line for line in second_result if line.startswith("$regex_")],
              "dispatch_before_bytes": surrounding["before_bytes"], "dispatch_after_bytes": surrounding["after_bytes"],
              "regex_store_u32": struct.unpack("<12I", patch_bytes), "regex_rejected_bytes": regex_rejected["after_bytes"],
              "file_to_regex_bytes": file_rejected["after_bytes"], "both_rejected_bytes": both_rejected["after_bytes"],
              "regex_temp_u32": struct.unpack("<12I", temp_bytes),
              "asm_fix_readback_bytes": assembled["after_bytes"],
              "shader_fix_readback_bytes": compiled["after_bytes"], "restored_shader_bytes": restored["after_bytes"],
              "driver_fallback_bytes": driver_fallback["after_bytes"], "repaired_shader_bytes": repaired["after_bytes"],
              "directory_switch_bytes": switched["after_bytes"], "standalone_bytes": standalone["after_bytes"], "exit_code": exited["sessions"][0]["exit_code"],
              "ordinary_dispatch": dispatch_results,
              "dump_captured_ranges": ranges["total"], "dump_stack_bytes": stack["bytes"]}
    print(json.dumps(report, indent=2))


def test_regex_cache(client, workload, work, debug):
    cfg = work / "d3dx.ini"
    cache = work / "正则缓存" / "records"
    saved = work / "cache-results.ini"
    store = r"(?<args>^[ \t]*store_raw\s+[^,\r\n]+,\s*[^,\r\n]+),[^\r\n]*"

    def config(number, writing):
        return ("[System]\nmcp_enabled=1\n[Rendering]\ncache_directory=正则缓存/records\n"
                f"cache_shaders={int(writing)}\n[Include]\nuser_config=cache-results.ini\n"
                "[Constants]\nglobal persist $observed=0\n[ShaderRegexPixel]\nshader_model=ps_5_0\n"
                "filter_index=42\nrun=CommandListCacheProbe\n[CommandListCacheProbe]\n$observed=ps\n[ShaderRegexPixel.Pattern]\n^\\s*mov\\s+o0\\.xyzw,\\s*l\\(\n"
                "[ShaderRegexVertex]\nshader_model=vs_5_0\n[ShaderRegexVertex.Pattern]\nnever_matches_here\n"
                f"[ShaderRegexStore]\nshader_model=cs_5_0\n[ShaderRegexStore.Pattern]\n{store}\n"
                f"[ShaderRegexStore.Pattern.Replace]\n${{args}}, l({number}, 8, 7, 6)\n")

    def launch(number, writing, reload_number=None, directory=None):
        text = config(number, writing)
        if directory is not None:
            text = text.replace("cache_directory=正则缓存/records", "cache_directory=" + str(directory))
        cfg.write_text(text, encoding="utf-8")
        saved.unlink(missing_ok=True)
        (work / "stop").unlink(missing_ok=True)
        proxy_log = work / "d3d12_log.txt"
        proxy_log.unlink(missing_ok=True)
        with (work / "workload.log").open("w+", encoding="utf-8") as log:
            target = subprocess.Popen([str(workload)], cwd=work, stdout=log, stderr=log,
                                      creationflags=subprocess.CREATE_NO_WINDOW)
            try:
                until(lambda: client.tool("discover"), lambda v: target.pid in v["pids"] or target.poll() is not None)
                require(target.poll() is None, "WARP workload exited during startup")

                def call(name, **kwargs):
                    return client.tool(name, pid=target.pid, **kwargs)

                def capture(value):
                    job = call("live_capture", call="dispatch", kind="uav", slot=0, length=48)
                    identifier = job["capture_id"]
                    result = until(lambda: call("live_capture_status", capture_id=identifier),
                                   lambda v: v["state"] in ("ready", "failed", "timeout"), timeout=35)
                    require(result["state"] == "ready", result)
                    data = call("live_capture_bytes", capture_id=identifier, phase="after")["bytes_base64"]
                    require(base64.b64decode(data) == struct.pack("<4I", value, 8, 7, 6) * 3, data)

                until(lambda: call("command_lists"), lambda page: any(
                    "cacheprobe" in row["name"].lower() for row in page["items"]))
                capture(number)
                frame = call("status")["present"]
                until(lambda: call("status")["present"], lambda current: current >= frame + 3)
                next_ini = config(reload_number, writing) if reload_number is not None else "[System]\nmcp_enabled=1\n"
                cfg.write_text(next_ini, encoding="utf-8")
                call("reload")
                require("$observed = 42" in saved.read_text(encoding="utf-8-sig").splitlines(), saved)
                if reload_number is not None:
                    capture(reload_number)
                (work / "stop").touch()
                require(target.wait(timeout=10) == 0, target.returncode)
                if debug:
                    log.seek(0)
                    messages = log.read()
                    require("D3D12 debug layer enabled." in messages and "D3D12 error:" not in messages, messages[-2500:])
            except BaseException:
                if proxy_log.exists():
                    with proxy_log.open(encoding="utf-8", errors="replace") as stream:
                        details = [line.rstrip() for line in stream if any(tag in line for tag in
                                   ("DX12ShaderRegex", "DX12ModLoad", "shader_regex", "Config", "ShaderFixes"))]
                    print("\n".join(details[-40:]), file=sys.stderr)
                raise
            finally:
                if target.poll() is None:
                    target.kill()
                target.wait(timeout=10)
        hits = set()
        with proxy_log.open(encoding="utf-8", errors="replace") as stream:
            for line in stream:
                if "disk_hit=" in line:
                    fields = dict(field.split("=", 1) for field in line.strip().split(",") if "=" in field)
                    hits.add((fields.get("stage"), fields["disk_hit"]))
        return hits

    client.rpc("initialize", {"protocolVersion": "2025-11-25"})
    launch(9, True)
    records = {stage: list(cache.glob(f"*-{stage}_dx12_regex.dat")) for stage in ("cs", "ps", "vs")}
    require(all(records.values()), f"missing persisted shader match, miss or patch: {records}")
    stamps = {path: path.stat().st_mtime_ns for files in records.values() for path in files}
    hits = launch(9, False)
    require({("cs", "patch"), ("ps", "match"), ("vs", "miss")} <= hits, hits)
    require(all(path.stat().st_mtime_ns == old for path, old in stamps.items()), "read-only cache was rewritten")
    cs, ps, vs = (records[stage][0] for stage in ("cs", "ps", "vs"))
    pristine = {path: path.read_bytes() for path in (cs, ps, vs)}
    cs.write_bytes(pristine[cs][:-1] + bytes([pristine[cs][-1] ^ 0xff]))
    ps.write_bytes(pristine[ps][:12] + bytes([0xff]) * 4 + pristine[ps][16:])
    vs.write_bytes(pristine[vs][:4])
    launch(9, True)
    require(all(path.read_bytes() == data for path, data in pristine.items()),
            "bad checksum, match count or truncated record was not repaired")
    launch(9, True, reload_number=23)
    require(cs.read_bytes() != pristine[cs], "F10 kept the previous compute rule")
    hits = launch(23, False)
    require(("cs", "patch") in hits, "restarted workload did not reuse reloaded patch")
    previous = cs.read_bytes()
    with cs.open("rb") as locked:
        launch(57, True)
        require(locked.read() == previous, "failed publication replaced the old compute record")
    hits = launch(23, False)
    require(("cs", "patch") in hits, "previous cache lost after a failed write")
    blocked = work / "blocked-cache"
    blocked.write_bytes(b"unrelated file")
    require(not launch(9, True, directory=blocked) and blocked.read_bytes() == b"unrelated file",
            "unavailable cache directory interrupted the Mod or changed its contents")
    for path in cache.glob("*_dx12_regex.dat"):
        path.unlink()
    launch(23, False)
    require(not list(cache.glob("*_dx12_regex.dat")), "cache_shaders=0 wrote cold records")
    print("ShaderRegex disk cache: fresh processes, match/miss/patch, F10, corruption and read-only mode passed.")


def run_enhanced_frame_rtv(client, target, work):
    def call(tool, **args):
        return client.tool(tool, pid=target.pid, **args)

    until(lambda: client.tool("discover"), lambda r: target.pid in r["pids"] or target.poll() is not None, 45)
    if target.poll() == 77:
        raise SystemExit(77)
    require(target.poll() is None, "enhanced frame workload exited before startup")
    until(lambda: call("command_lists"), lambda page: any(
        row["name"].lower() == "commandlistenhancedframeready" for row in page["items"]))
    if call("hunting")["enabled"]:
        require(not call("hotkey", action="toggle_hunting")["hunting"], "reset Hunting")
    require(call("hotkey", action="toggle_hunting")["hunting"], "enable Hunting")
    for capture_index in range(2):
        if capture_index:
            # F8 directory names have one-second resolution.
            time.sleep(1.05)
        call("capture", kind="RTV")
        done = until(lambda: call("capture_status"), lambda r: r["state"] != "pending", 40)
        require(done["state"] == "ready", done)
        row = next(row for row in done["items"] if row["kind"] == "RTV" and row.get("file"))
        data = base64.b64decode(call("capture_bytes", name=row["file"])["bytes_base64"])
        require(data[:4] == b"DDS " and struct.unpack_from("<II", data, 12) == (64, 64), row)
        require(row.get("enhanced_layout") == 2 and not row["state_known"], row)
        pixels = 148 if data[84:88] == b"DX10" else 128
        center = pixels + 4 * (32 * 64 + 32)
        require(data[pixels:pixels+4] == bytes((0, 255, 255, 255)) and
                data[center:center+4] == bytes((255, 0, 0, 255)), row)
        frame = call("status")["present"]
        until(lambda: call("status"), lambda r: r["present"] >= frame + 3)
    time.sleep(1.05)
    call("capture", kind="DSV")
    done = until(lambda: call("capture_status"), lambda r: r["state"] != "pending", 40)
    require(done["state"] == "ready", done)
    depth = next(row for row in done["items"] if row["kind"] == "DSV")
    require(depth.get("enhanced_layout") == 4 and not depth["state_known"] and depth["file"], depth)
    data = base64.b64decode(call("capture_bytes", name=depth["file"])["bytes_base64"])
    require(data[:4] == b"DDS " and struct.unpack_from("<II", data, 12) == (64, 64), depth)
    start = 148 if data[84:88] == b"DX10" else 128
    require(data[start:] == struct.pack("<f", 0.375) * (64 * 64), depth)
    (work / "enhanced-frame-second-queue").touch()
    until(lambda: (work / "enhanced-second-queue-submitted").exists(), bool)
    time.sleep(1.05)
    call("capture", kind="RTV")
    done = until(lambda: call("capture_status"), lambda r: r["state"] != "pending", 40)
    require(done["state"] == "ready", done)
    skipped = next(row for row in done["items"] if row["kind"] == "RTV")
    require(not skipped["file"] and not skipped["state_known"] and skipped["note"] == "unresolved_texture_layout", skipped)
    print("Two enhanced color captures and one D32 capture kept the original pixels and layouts. A second queue produced a skipped binding.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dll", required=True, type=Path)
    parser.add_argument("--workload", required=True, type=Path)
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument("--dxc-exit-only", type=Path, metavar="DXC")
    modes.add_argument("--regex-cache-only", action="store_true")
    modes.add_argument("--analysis-options-only", action="store_true")
    modes.add_argument("--submit-wake-only", action="store_true")
    modes.add_argument("--enhanced-frame-rtv-only", action="store_true")
    modes.add_argument("--hunting-hud-only", action="store_true")
    parser.add_argument("--debug-layer", action="store_true")
    args = parser.parse_args()
    check_incomplete_dump()
    check_draw_plan_visibility()
    root = args.dll.resolve().parent
    with TemporaryDirectory(prefix="mcp-live-", dir=root) as directory:
        work = Path(directory)
        workload = work / ("analysis_options_workload.exe" if args.analysis_options_only else args.workload.name)
        shutil.copyfile(args.dll, work / "d3d12.dll")
        shutil.copyfile(args.workload, workload)
        if args.analysis_options_only or not (args.hunting_hud_only or args.submit_wake_only or args.enhanced_frame_rtv_only):
            # CustomShader compute fixtures compile cs_6_0 in the proxy process.
            dxc = Path(__file__).resolve().parents[1] / "third_party" / "dxc"
            for dependency in ("dxcompiler.dll", "dxil.dll"):
                shutil.copyfile(dxc / dependency, work / dependency)
        if args.dxc_exit_only:
            # Compile out of process so the proxy loads DXC during main-thread PSO creation.
            (work / "exit.hlsl").write_text(
                "cbuffer Input : register(b0) { uint value; };\n"
                "RWByteAddressBuffer output : register(u0);\n"
                "[numthreads(1,1,1)] void main() { output.Store(0, value); }\n", encoding="ascii")
            subprocess.run([args.dxc_exit_only, "-T", "cs_6_0", "-Fo", "exit.dxil", "exit.hlsl"],
                           cwd=work, check=True, timeout=15)
            (work / "d3dx.ini").write_text(
                "[System]\nconfig_initialization_delay = -1\nnative_passthrough = 0\nmcp_enabled = 0\n",
                encoding="ascii")
            result = subprocess.run([workload], cwd=work, stdout=subprocess.PIPE, timeout=30)
            require(b"DXIL PSO created" in result.stdout, "proxy DXIL path not reached")
            require(result.returncode == 0, f"DXIL proxy exit 0x{result.returncode & 0xffffffff:08x}")
            sys.exit(0)
        client = Client()
        if args.debug_layer:
            (work / "debug-layer").touch()
        if args.regex_cache_only:
            try:
                test_regex_cache(client, workload, work, args.debug_layer)
            finally:
                client.close()
            sys.exit(0)
        (work / "d3dx.ini").write_text(
            "[System]\nmcp_enabled = 1\nmcp_trace_startup_frames = 6\ncheck_foreground_window = 1\n[Hunting]\nhunting = 2\n"
            "[Constants]\nglobal $probe = 0\n[KeyProbe]\nkey = Q\ntype = hold\n$probe = 1\n"
            "run = CommandListProbe\n[CommandListProbe]\n$probe = 7\n"
            "[Rendering]\noverride_directory=补丁 A/Shaders\ncache_shaders=1\n"
            "[ShaderRegexProbeTrigger]\nshader_model = ps_5_0\nCheckTextureOverride = ib\n", encoding="utf-8")
        if args.analysis_options_only:
            (work / "analysis-options-bindings").touch()
            (work / "d3dx.ini").write_text(
                "[System]\nmcp_enabled=1\n[Hunting]\nhunting=2\n[Constants]\nglobal $analysis_ready=0\n"
                "[CommandListAnalysisReady]\n$analysis_ready=1\n", encoding="ascii")
        elif args.hunting_hud_only:
            (work / "hunting-hud-only-test").touch()
            (work / "submit-wake-test").touch()
            (work / "d3dx.ini").write_text(
                "[System]\nmcp_enabled = 1\nhunting_hud_only = 1\n[Hunting]\nhunting = 2\n"
                "monitor_performance = ctrl no_shift no_alt F9\n"
                "[Rendering]\noverride_directory=HUD Fixes\n"
                "[CommandListUnexpectedMod]\nhandling = skip\n[Present]\nrun = CommandListUnexpectedMod\n",
                encoding="ascii")
        elif args.enhanced_frame_rtv_only:
            (work / "enhanced-frame-rtv").touch()
            (work / "d3dx.ini").write_text(
                "[System]\nmcp_enabled=1\n[Hunting]\nhunting=2\n[Constants]\nglobal $frame_ready=0\n"
                "[CommandListEnhancedFrameReady]\n$frame_ready=1\n", encoding="ascii")
        elif args.submit_wake_only:
            (work / "submit-wake-test").touch()
            (work / "d3dx.ini").write_text("[System]\nmcp_enabled = 1\n", encoding="ascii")
        elif not args.analysis_options_only:
            client.tool("monitor_start", target_exe=workload.name, level="debug", stall_ms=2000)
        with (work / "workload.log").open("w+", encoding="utf-8") as log:
            target = subprocess.Popen([str(workload)], cwd=work, stdout=log, stderr=log,
                                      creationflags=subprocess.CREATE_NO_WINDOW)
            try:
                if (args.analysis_options_only or args.hunting_hud_only or args.submit_wake_only or
                        args.enhanced_frame_rtv_only):
                    if args.analysis_options_only:
                        run_analysis_options(client, target, work)
                    elif args.hunting_hud_only:
                        run_hunting_hud_only(client, target, work)
                    elif args.enhanced_frame_rtv_only:
                        run_enhanced_frame_rtv(client, target, work)
                    else:
                        run_submit_wake(client, target, work)
                    (work / "stop").touch()
                    require(target.wait(timeout=8) == 0, f"workload failed to stop: {target.returncode}")
                    if args.debug_layer:
                        log.seek(0)
                        debug_log = log.read()
                        require("D3D12 debug layer enabled." in debug_log and "D3D12 error:" not in debug_log,
                                debug_log[-6000:])
                    if args.hunting_hud_only:
                        proxy_log = (work / "d3d12_log.txt").read_text(encoding="utf-8", errors="replace")
                        require("event=pipeline_ready format=24" in proxy_log and
                                "event=overlay_submit records=0 text=1 submitted=1" in proxy_log,
                                proxy_log[-6000:])
                else:
                    run(client, target, work)
            except BaseException:
                log.seek(0)
                print(log.read(), file=sys.stderr)
                proxy_log = work / "d3d12_log.txt"
                if proxy_log.is_file():
                    with proxy_log.open("rb") as stream:
                        stream.seek(max(0, proxy_log.stat().st_size - 256 * 1024))
                        recent = stream.read().decode("utf-8", "replace").splitlines()
                        focused = [line for line in recent if any(tag in line for tag in (
                            "CrashRecord", "CrashStack", "PresentFirst", "CreateDXGIFactory", "DXGISwapChain",
                            "Bootstrap", "DeviceCreate", "failed"))]
                        print("\n".join(focused[-80:] + recent[-14:]), file=sys.stderr)
                raise
            finally:
                if target.poll() is None:
                    target.kill()
                target.wait(timeout=10)
                client.close()
                long_set = work / "Set B"
                if long_set.exists():
                    shutil.rmtree("\\\\?\\" + str(long_set.resolve()), ignore_errors=True)

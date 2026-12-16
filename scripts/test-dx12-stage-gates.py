"""Audit load-only and independent descriptor tracking/mirror modes on WARP."""

import argparse
import importlib.util
import json
from pathlib import Path
import shutil
import subprocess
from tempfile import TemporaryDirectory

spec = importlib.util.spec_from_file_location("dx12_test", Path(__file__).with_name("test-dx12-mcp.py"))
mcp = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mcp)


def recorded_stages(call):
    # Let the workload advance through another Present before the fixed trace window.
    frame = call("status")["present"]
    mcp.until(lambda: call("status")["present"], lambda current: current > frame)
    call("submit_wake_trace", thread="WakeProbeSemaphore", duration_ms=850,
         cpu_stages=True, descriptor_details=True)
    trace = mcp.until(lambda: call("submit_wake_status"), lambda reply: reply["state"] == "complete")
    stages = set()
    submits = 0
    offset = 0
    while offset < trace["events"]:
        page = call("submit_wake_events", trace_id=trace["trace_id"], offset=offset)
        mcp.require(page["next_offset"] > offset, page)
        offset = page["next_offset"]
        submits += sum(row["call"] == "ExecuteCommandLists" for row in page["events"])
        stages.update(s["stage"] for row in page["events"] for s in row.get("cpu_stages", []) if s["calls"])
    print(json.dumps({"trace": trace["trace_id"], "events": trace["events"], "submits": submits}), flush=True)
    return stages


def reload_profile(call, ini, settings):
    staged = ini.with_suffix(".new")
    staged.write_text(settings, encoding="ascii")
    staged.replace(ini)
    status = call("hotkey", action="reload_config")
    mcp.require(status["reload_result"] == "ok", status)
    return call("stage_gates")


def verify_hot_reload(call, ini):
    base = ("[System]\nmcp_enabled = 1\nhunting_hud_only = 1\n"
            "[Hunting]\nhunting = 2\n"
            "[Constants]\nglobal $gate_probe = 1\n"
            "[CommandListGateProbe]\n$gate_probe = 3\n[KeyProbe]\nkey = Q\n$gate_probe = 2\n"
            "[DX12Gates]\ntexture_hash_eager = 0\n")

    start = call("stage_gates")
    mcp.require(not any(row["effective"] for row in start["items"]), start)
    for name, settings, stage, inactive in (
        ("logical", "descriptor_heap=1\ndescriptor_mirror=0\n", "CbvDetail.Hash", "CbvDetail.Mirror"),
        ("mirror", "descriptor_heap=1\ndescriptor_logical=0\n", "CbvDetail.Mirror", "CbvDetail.Hash"),
    ):
        state = reload_profile(call, ini, base + settings)
        mcp.require(not state["logical_descriptor_reads"] and not state["physical_mirror_reads"], state)
        stages = recorded_stages(call)
        mcp.require(stage in stages and inactive not in stages, (name, stages))
        print(json.dumps({"live_reload": name, "stages": sorted(stages)}))

    state = reload_profile(call, ini, base + "mod_load=1\nmod_execute=0\n")
    effective = {row["key"] for row in state["items"] if row["effective"]}
    mcp.require(effective == {"mod_load"} and call("command_lists")["total"] > 0, state)
    call("hotkey", action="KeyProbe", phase="press", expect_error="disabled by the active DX12 gates")
    reload_profile(call, ini, base + "mod_load=1\nmod_execute=1\n")
    call("hotkey", action="KeyProbe", phase="press")
    state = reload_profile(call, ini, base + "mod_load=0\n")
    mcp.require(not any(row["effective"] for row in state["items"]), state)
    print(json.dumps({"live_reload": "load, execute and return to all-off", "status": "passed"}))


def verify_palette_reload(call, ini, startup):
    base = startup.replace("descriptor_native_palette_views = 1\n", "descriptor_native_palette_views = 0\n")
    unchanged = reload_profile(call, ini, base)
    effective = {gate["key"] for gate in unchanged["items"] if gate["effective"]}
    mcp.require("descriptor_native_palette_views" in effective, unchanged)
    mcp.require(unchanged["physical_mirror_reads"], unchanged)
    mirror_off = reload_profile(call, ini, base + "descriptor_mirror = 0\n")
    effective = {gate["key"] for gate in mirror_off["items"] if gate["effective"]}
    mcp.require("descriptor_native_palette_views" in effective and not mirror_off["physical_mirror_reads"]
                and "mod_draw_srv_legacy" not in effective, mirror_off)
    for setting in ("descriptor_heap = 0\n", "descriptor_heap = 1\n"):
        state = reload_profile(call, ini, base + setting)
        effective = {gate["key"] for gate in state["items"] if gate["effective"]}
        mcp.require(not state["physical_mirror_reads"] and not effective &
                    {"descriptor_native_palette_views", "descriptor_logical", "mod_preskin_probe", "mod_draw_srv_legacy"}, state)


def probe(args, name, ini):
    with TemporaryDirectory(prefix=f"stage-gates-{name}-", dir=args.dll.resolve().parent) as scratch:
        work = Path(scratch)
        exe = work / args.workload.name
        shutil.copyfile(args.workload, exe)
        shutil.copyfile(args.dll, work / "d3d12.dll")
        (work / "submit-wake-test").touch()
        (work / "stage-gates-test").touch()
        (work / "debug-layer").touch()
        (work / "d3dx.ini").write_text(ini, encoding="ascii")
        client = mcp.Client()
        with (work / "workload.log").open("w+", encoding="utf-8") as log:
            target = subprocess.Popen([str(exe)], cwd=work, stdout=log, stderr=log,
                                      creationflags=subprocess.CREATE_NO_WINDOW)

            def call(tool, **params):
                return client.tool(tool, pid=target.pid, **params)

            try:
                client.rpc("initialize", {"protocolVersion": "2025-11-25"})
                mcp.until(lambda: client.tool("discover"),
                          lambda reply: target.pid in reply["pids"] or target.poll() is not None)
                mcp.require(target.poll() is None, f"{name} workload exited")
                gate_status = call("stage_gates")
                gates = {row["key"]: row for row in gate_status["items"]}
                mcp.require(len(gates) >= 36, gate_status)
                if name == "hot_reload":
                    verify_hot_reload(call, work / "d3dx.ini")
                elif name == "without_cbv":
                    mcp.require(gates["mod_preskin_probe"]["effective"] and
                                not gates["mod_preskin_apply"]["effective"] and
                                not gates["descriptor_cbv"]["effective"], gate_status)
                    mcp.require(gate_status["logical_view_reads"] and not gate_status["logical_descriptor_reads"] and
                                not gate_status["physical_mirror_reads"], gate_status)
                elif name == "native_palette":
                    mcp.require(gates["descriptor_native_palette_views"]["effective"] and
                                not gates["descriptor_logical"]["effective"] and
                                gates["descriptor_mirror"]["effective"] and gates["mod_draw_srv_legacy"]["effective"] and
                                gates["mod_preskin_probe"]["effective"], gate_status)
                    mcp.require(not gate_status["logical_view_reads"] and
                                gate_status["physical_mirror_reads"], gate_status)
                    timers = call("timing_background")
                    mcp.require(not timers["background"] and not timers["hud"], timers)
                    (work / "long-wait-test").touch()
                    mcp.until(lambda: (work / "d3d12_log.txt").read_text(encoding="utf-8", errors="replace"),
                              lambda text: any("func=DX12LongWait,event=blocked,api=WaitForSingleObject," in line and
                                               ",waitMs=2345," in line for line in text.splitlines()))
                elif name == "mirror":
                    mcp.until(lambda: call("command_lists"), lambda reply: reply["total"] > 0)
                    mcp.require(gates["mod_load"]["effective"] and not gates["mod_execute"]["effective"], gates)
                    mcp.require(gates["mod_draw_apply"]["requested"] and not gates["mod_draw_apply"]["effective"], gates)
                    call("hotkey", action="KeyProbe", phase="press", expect_error="disabled by the active DX12 gates")
                    mcp.require(gate_status["physical_mirror_reads"] and not gate_status["logical_descriptor_reads"],
                                gate_status)
                else:
                    mcp.require(gates["descriptor_copy_ranges"]["effective"] and
                                gates["mirror_copy_ranges"]["requested"] and not gates["mirror_copy_ranges"]["effective"],
                                gates)
                    mcp.require(not gate_status["physical_mirror_reads"], gate_status)
                if name == "without_cbv":
                    mcp.require(gates["descriptor_history"]["effective"], gate_status)
                    # The bridge can be ready before the first INI load resets Hunting.
                    mcp.until(lambda: call("command_lists"), lambda page: any(
                        row["name"].lower() == "commandlistcaptureready" for row in page["items"]))
                    hunting = call("status")["hunting"]
                    if not hunting:
                        mcp.require(call("hotkey", action="toggle_hunting")["hunting"], "enable Hunting for capture")
                    call("capture", metadata_only=True)
                    mcp.until(lambda: call("status"), lambda reply: not reply["frame_analysis_active"])
                    captures = list(work.glob("FrameAnalysis-*/log.jsonl"))
                    mcp.require(any("FrameCaptureEnd" in log_path.read_text(encoding="utf-8")
                                    for log_path in captures), "frame analysis completed its next-frame capture")
                    if not hunting:
                        call("hotkey", action="toggle_hunting")
                else:
                    call("hotkey", action="analyse_frame", expect_error="requires descriptor tracking")
                stages = recorded_stages(call)
                mcp.require("CopyDescriptors.Original" in stages and "CopyDescriptorsSimple.Original" in stages, stages)
                if name == "mirror":
                    mcp.require({"CbvDetail.Mirror", "CopyDetail.MirrorSetup", "CopyDetail.MirrorDriver"} <= stages,
                                stages)
                    mcp.require(not stages & {"CbvDetail.Store", "CopyDetail.SlotStore", "CopyDetail.Fallback",
                                              "CopyDetail.Commit"}, stages)
                elif name == "logical":
                    mcp.require({"CbvDetail.Store", "CopyDescriptors.Record"} <= stages, stages)
                    mcp.require(not stages & {"CbvDetail.Mirror", "CopyDetail.MirrorSetup", "CopyDetail.MirrorDriver",
                                              "CbvDetail.VersionProbe", "CopyDetail.VersionProbe",
                                              "CopyDescriptorsSimple.Record"}, stages)
                elif name == "without_cbv":
                    mcp.require({"CopyDescriptors.Record", "CopyDescriptorsSimple.Record"} <= stages, stages)
                    mcp.require(not any(stage.startswith(("CbvDetail.", "CreateConstantBufferView.Record"))
                                        for stage in stages), stages)
                    disabled = reload_profile(call, work / "d3dx.ini", ini + "descriptor_history = 0\n")
                    history = next(gate for gate in disabled["items"] if gate["key"] == "descriptor_history")
                    mcp.require(disabled["logical_view_reads"] and not history["effective"], disabled)
                    call("capture", metadata_only=True, expect_error="requires descriptor tracking")
                elif name == "native_palette":
                    mcp.require({"CopyDescriptors.NativePalette", "CopyDescriptorsSimple.NativePalette"} <= stages,
                                stages)
                    mcp.require({"CopyDetail.MirrorSetup", "CopyDetail.MirrorDriver"} <= stages, stages)
                    mcp.require(not stages & {"CopyDescriptors.Record", "CopyDescriptorsSimple.Record"}, stages)
                    verify_palette_reload(call, work / "d3dx.ini", ini)
                (work / "stop").touch()
                mcp.require(target.wait(timeout=10) == 0, f"{name} workload did not stop cleanly")
                log.seek(0)
                output = log.read()
                mcp.require("D3D12 debug layer enabled." in output and "D3D12 error:" not in output, output[-4000:])
                print(json.dumps({"profile": name, "stages": sorted(stages)}, ensure_ascii=False))
            except BaseException:
                log.seek(0)
                print(log.read(), flush=True)
                raise
            finally:
                if target.poll() is None:
                    target.kill()
                    target.wait(timeout=8)
                client.close()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dll", required=True, type=Path)
    parser.add_argument("--workload", required=True, type=Path)
    parser.add_argument("--without-cbv-only", action="store_true")
    parser.add_argument("--native-palette-only", action="store_true")
    args = parser.parse_args()
    common = "[System]\nmcp_enabled = 1\n[Hunting]\nhunting = 2\n"
    without_cbv = (common + "[Constants]\nglobal $capture_ready = 0\n[CommandListCaptureReady]\n$capture_ready = 1\n"
                   "[DX12Gates]\ndescriptor_cbv = 0\ndescriptor_mirror = 0\n")
    if args.native_palette_only:
        probe(args, "native_palette", common + "[DX12Gates]\ndescriptor_native_palette_views = 1\n")
        raise SystemExit(0)
    if args.without_cbv_only:
        probe(args, "without_cbv", without_cbv)
        raise SystemExit(0)
    probe(args, "mirror", common +
          "[DX12Gates]\nmod_execute = 0\ndescriptor_cbv = 0\ndescriptor_copy_ranges = 0\n"
          "descriptor_copy_simple = 0\n"
          "[Constants]\nglobal $gate_probe = 1\n[KeyProbe]\nkey = Q\n$gate_probe = 2\n"
          "[Present]\nrun = CommandListGateProbe\n[CommandListGateProbe]\n$gate_probe = 3\n")
    probe(args, "logical", common +
          "[DX12Gates]\nmod_load = 0\ndescriptor_mirror = 0\ndescriptor_copy_simple = 0\n"
          "descriptor_version_probe = 0\n")
    probe(args, "hot_reload", common.replace("mcp_enabled = 1", "mcp_enabled = 1\nhunting_hud_only = 1") +
          "[DX12Gates]\ntexture_hash_eager = 0\n")
    probe(args, "without_cbv", without_cbv)
    probe(args, "native_palette", common + "[DX12Gates]\ndescriptor_native_palette_views = 1\n")

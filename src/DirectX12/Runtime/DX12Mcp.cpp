#include "DX12Presentation.h"
#include "Config/DX12ShaderDirectory.h"
#include "Runtime/DX12Mcp.h"
#include "Runtime/DX12McpReadback.h"
#include "Runtime/DX12SubmitWakeTrace.h"
#include "Runtime/DX12GpuTimeline.h"
#include "Runtime/DX12SkinProbe.h"
#include "Core/DX12RecordingVariants.h"

#include <sddl.h>
#include <charconv>
#include <mutex>

namespace DX12Mcp
{
namespace
{
constexpr DWORD PipeBytes = 64 * 1024;
constexpr DWORD RequestBytes = 4096;
std::atomic<bool> enabled{false};
std::mutex pipeLock;
std::atomic<bool> closePending{false};
HANDLE pipe = INVALID_HANDLE_VALUE;
bool connected = false;
ULONGLONG retryAt = 0;
ULONGLONG activity = 0;
std::string pendingReply;
std::mutex frameModeLock;
std::wstring metadataFrame;

void CloseLocked()
{
	closePending.store(false, std::memory_order_release);
	if (pipe != INVALID_HANDLE_VALUE)
		CloseHandle(pipe);
	pipe = INVALID_HANDLE_VALUE;
	connected = false;
	pendingReply.clear();
}

bool Open()
{
	HANDLE token;
	if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
		return false;
	DWORD size = 0;
	GetTokenInformation(token, TokenUser, nullptr, 0, &size);
	std::vector<unsigned char> data(size);
	const bool valid = size && GetTokenInformation(token, TokenUser, data.data(), size, &size);
	CloseHandle(token);
	LPWSTR sid = nullptr;
	if (!valid || !ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER *>(data.data())->User.Sid, &sid))
		return false;
	const std::wstring acl = std::wstring(L"D:P(A;;GA;;;") + sid + L")";
	LocalFree(sid);
	PSECURITY_DESCRIPTOR descriptor = nullptr;
	if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(acl.c_str(), SDDL_REVISION_1, &descriptor, nullptr))
		return false;
	SECURITY_ATTRIBUTES security{sizeof(security), descriptor, FALSE};
	const auto name = L"\\\\.\\pipe\\ProjectBunny-DX12-" + std::to_wstring(GetCurrentProcessId());
	pipe = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
		PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_NOWAIT | PIPE_REJECT_REMOTE_CLIENTS,
		1, PipeBytes, RequestBytes, 0, &security);
	LocalFree(descriptor);
	return pipe != INVALID_HANDLE_VALUE;
}

std::wstring Wide(std::string_view value)
{
	if (value.empty())
		return {};
	const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
		static_cast<int>(value.size()), nullptr, 0);
	std::wstring result(length, L'\0');
	if (length)
		MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
			static_cast<int>(value.size()), result.data(), length);
	return result;
}

bool Number(std::string_view value, UINT64 &out, int base = 10)
{
	if (base == 16 && (value.starts_with("0x") || value.starts_with("0X")))
		value.remove_prefix(2);
	const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), out, base);
	return error == std::errc{} && end == value.data() + value.size();
}

std::string Status()
{
	wchar_t frameDir[MAX_PATH]{};
	wchar_t module[MAX_PATH]{};
	wchar_t image[MAX_PATH]{};
	DX12FrameAnalysis::GetPath(frameDir, ARRAYSIZE(frameDir));
	GetModuleFileNameW(DX12RuntimeState::GetModule(), module, ARRAYSIZE(module));
	GetModuleFileNameW(nullptr, image, ARRAYSIZE(image));
	FILETIME creation{}, exit{}, kernel{}, user{};
	GetProcessTimes(GetCurrentProcess(), &creation, &exit, &kernel, &user);
	const auto pid = GetCurrentProcessId();
	const UINT64 created = (static_cast<UINT64>(creation.dwHighDateTime) << 32) | creation.dwLowDateTime;

	char startHex[17];
	sprintf_s(startHex, "%016llx", static_cast<unsigned long long>(created));
	const int reload = DX12Input::LastReload.load(std::memory_order_acquire);
	return "{\"pid\":" + std::to_string(pid) + ",\"target_id\":" +
		Quote(std::to_string(pid) + ":" + startHex) +
		",\"exe\":" + Quote(image) + ",\"module\":" + Quote(module) +
		",\"index_binding_passthrough\":true" +
		",\"hunting_hud_only\":" + (DX12RuntimeState::IsHuntingHudOnly() ? "true" : "false") +
		",\"present\":" + std::to_string(DX12RuntimeState::GetPresentCount()) +
		",\"rendered_frame\":" + std::to_string(DX12RuntimeState::GetRenderedFrameCount()) +
		",\"rendered_recording_clock\":" + (DX12RuntimeState::UsesRenderedRecordingClock() ? "true" : "false") +
		",\"hunting\":" + (DX12HuntIsEnabled() ? "true" : "false") +
		",\"frame_analysis_active\":" + (DX12FrameAnalysis::IsActive() ? "true" : "false") +
		",\"frame_analysis_path\":" + Quote(frameDir) +
		",\"shader_fixes_path\":" + Quote(DX12GetShaderFixesDirectory()) +
		",\"shader_dump_busy\":" + (DX12ShaderDumpIsBusy() ? "true" : "false") +
		",\"reload_busy\":" + (DX12Input::ReloadInProgress ? "true" : "false") +
		",\"reload_result\":" + Quote(reload > 0 ? "ok" : reload < 0 ? "failed" : "none") + "}";
}

std::string StageGates()
{
	using namespace DX12StageGates;
	std::string result = "{\"section\":\"DX12Gates\",\"logical_descriptor_reads\":";
	result += CompleteLogical() ? "true" : "false";
	result += ",\"logical_view_reads\":";
	result += CompleteLogicalViews() ? "true" : "false";
	result += ",\"physical_mirror_reads\":";
	result += CompleteMirror() ? "true" : "false";
	result += ",\"items\":[";
	for (const auto &spec : Specs) {
		if (spec.id != Specs.front().id)
			result += ',';
		result += "{\"key\":" + Quote(spec.name) + ",\"requested\":";
		result += Requested(spec.id) ? "true" : "false";
		result += ",\"effective\":";
		result += Enabled(spec.id) ? "true}" : "false}";
	}
	return result + "]}";
}

std::string Key(std::string_view key, std::string_view phase, unsigned trigger, bool confirm, IDXGISwapChain *swapChain)
{
	const auto id = Wide(key);
	const auto action = DX12HuntingHotkeys::FindAction(id);
	if (!action && !DX12StageGates::Enabled(DX12StageGates::Gate::ModKeys))
		return Error("Mod key execution is disabled by the active DX12 gates.");
	if (!action)
		return ModKey(id, trigger, phase, swapChain);
	if (phase != "tap")
		return Error("Built-in actions accept the tap phase.");
	const auto bits = static_cast<DX12UiActionBits>(action);
	if (bits == DX12UiActionBits::WipeUserConfig &&
		!DX12StageGates::Enabled(DX12StageGates::Gate::ModLoad))
		return Error("Mod loading is disabled by the active DX12 gates.");
	if (bits == DX12UiActionBits::WipeUserConfig &&
		!DX12StageGates::Enabled(DX12StageGates::Gate::ModConstants))
		return Error("Mod settings execution is disabled by the active DX12 gates.");
	if (bits == DX12UiActionBits::FrameAnalysis &&
		!DX12StageGates::Enabled(DX12StageGates::Gate::DescriptorHistory))
		return Error("Frame analysis requires descriptor tracking with continuous SRV/UAV views and descriptor history enabled.");
	auto &hotkeys = DX12HuntingHotkeys::Instance();
	const auto scope = hotkeys.RemoteScope();
	if (bits != DX12UiActionBits::InputToggled &&
		migoto::InputBindingSuppressed(scope, migoto::InputDisableScope::ALL))
		return Error("The current input settings block this action.");
	if (bits == DX12UiActionBits::InputToggled)
		hotkeys.ToggleInput();
	if (bits == DX12UiActionBits::WipeUserConfig && !confirm)
		return Error("wipe_user_config requires confirm_wipe.");
	if (bits == DX12UiActionBits::FrameAnalysis) {
		if (DX12FrameAnalysis::IsActive() || DX12ShaderDumpIsBusy())
			return Error("A frame or shader capture is already active.");
		if (!DX12UiActions::RunFrameAnalysisRequest(false))
			return Error("Frame analysis could not be armed. Check Hunting and the output directory.");
	} else if (bits == DX12UiActionBits::ShaderDump) {
		if (DX12FrameAnalysis::IsActive() || DX12ShaderDumpIsBusy())
			return Error("A frame or shader capture is already active.");
		DX12RequestShaderDump();
	} else {
		DX12UiActions::Apply(action);
	}
	DX12HotPathState::Update();
	DX12CommandListRuntime::BumpTrackingGeneration();
	return Status();
}

std::string Dispatch(std::string_view request, IDXGISwapChain *swapChain)
{
	std::vector<std::string_view> fields;
	while (true) {
		const auto tab = request.find('\t');
		fields.push_back(request.substr(0, tab));
		if (tab == request.npos)
			break;
		request.remove_prefix(tab + 1);
	}
	const auto command = fields.front();
	auto unsignedArg = [&](size_t index, unsigned &out) {
		UINT64 value;
		if (index >= fields.size() || !Number(fields[index], value) || value > UINT_MAX)
			return false;
		out = static_cast<unsigned>(value);
		return true;
	};
	unsigned offset = 0, argument = 0, flag = 0;
	UINT64 id = 0;
	if (command == "STATUS" && fields.size() == 1)
		return Status();
	if (command == "STAGE_GATES" && fields.size() == 1)
		return StageGates();
	if (command == "RECORDING_VARIANTS" && (fields.size() == 1 ||
		(fields.size() == 2 && unsignedArg(1, flag) && flag <= DX12RecordingVariants::allowedMask))) {
		if (fields.size() == 2) {
			DX12RecordingVariants::Set(flag);
			MigotoCommandVmUtils::SetGlobal(L"$\\dx12perf\\variant", DX12RecordingVariants::ModVisibleMask());
		}
		return "{\"mask\":" + std::to_string(DX12RecordingVariants::Mask()) + "}";
	}
	if (command == "TIMING_BACKGROUND" && (fields.size() == 1 ||
		(fields.size() == 2 && unsignedArg(1, flag) && flag <= 1))) {
		if (fields.size() == 2)
			DX12DiagProf::SetBackgroundTimings(flag != 0);
		return std::string("{\"background\":") + (DX12DiagProf::BackgroundTimings() ? "true" : "false") +
			",\"hud\":" + (DX12ProfilingHud::IsEnabled() ? "true" : "false") + "}";
	}
	if (command == "HOTKEYS" && fields.size() == 2 && unsignedArg(1, offset))
		return offset ? ModHotkeys(offset) :
			"{\"builtins\":" + DX12HuntingHotkeys::Instance().Describe() + ",\"mod\":" + ModHotkeys(0) + "}";
	if (command == "KEY" && fields.size() == 5 && unsignedArg(3, argument) && unsignedArg(4, flag) && flag <= 1)
		return Key(fields[1], fields[2], argument, flag != 0, swapChain);
	if (command == "FRAME_METADATA" && fields.size() == 1) {
		if (!DX12StageGates::Enabled(DX12StageGates::Gate::DescriptorHistory))
			return Error("Frame analysis requires descriptor tracking with continuous SRV/UAV views and descriptor history enabled.");
		const auto scope = DX12HuntingHotkeys::Instance().RemoteScope();
		if (migoto::InputBindingSuppressed(scope, migoto::InputDisableScope::ALL))
			return Error("The current input settings block frame analysis.");
		if (!DX12UiActions::RunFrameAnalysisRequest(false))
			return Error("Frame analysis could not be armed. Check Hunting and the output directory.");
		wchar_t directory[MAX_PATH]{};
		DX12FrameAnalysis::GetPath(directory, ARRAYSIZE(directory));
		{
			std::lock_guard lock(frameModeLock);
			metadataFrame = directory;
		}
		DX12HotPathState::Update();
		DX12CommandListRuntime::BumpTrackingGeneration();
		return Status();
	}
	if (command == "CAPTURE_CANCEL" && fields.size() == 1) {
		if (!DX12FrameAnalysis::IsActive())
			return Error("No active frame capture.");
		DX12FrameAnalysis::LogJsonFunc("McpCaptureCancelled", nullptr);
		DX12FrameAnalysis::End();
		DX12CaptureLedger::EndCapture();
		DX12CaptureLedger::Clear();
		DX12HotPathState::Update();
		DX12CommandListRuntime::BumpTrackingGeneration();
		return "{\"state\":\"cancelled\"}";
	}
	if (command == "HUNTING" && fields.size() == 1) {
		wchar_t text[4096]{};
		DX12HuntComposeOverlayText(text, ARRAYSIZE(text));
		return "{\"enabled\":" + std::string(DX12HuntIsEnabled() ? "true" : "false") + ",\"text\":" + Quote(text) + "}";
	}
	if (command == "PROFILE" && fields.size() == 1) {
		char report[DX12ProfilingHud::kTextBytes]{};
		size_t bytes = 0;
		UINT64 version = 0;
		DX12ProfilingHud::AcquireLatest(&version, report, sizeof(report), &bytes);
		return "{\"version\":" + std::to_string(version) + ",\"mode\":" +
			Quote(DX12ProfilingHud::ModeName(DX12ProfilingHud::GetMode())) +
			",\"frozen\":" + (DX12ProfilingHud::IsFrozen() ? "true" : "false") +
			",\"text\":" + Quote(std::string_view(report, bytes)) + "}";
	}
	if (command == "COMMAND_LISTS" && fields.size() == 2 && unsignedArg(1, offset))
		return CommandLists(offset);
	if (command == "COMMAND_LIST" && fields.size() == 3 && unsignedArg(2, offset))
		return CommandList(Wide(fields[1]), offset);
	if (command == "MOD_RESOURCES" && fields.size() == 2 && unsignedArg(1, offset))
		return ModResources(offset);
	if (command == "CUSTOM_BUFFER" && fields.size() == 4 && Number(fields[2], id) && unsignedArg(3, offset))
		return CustomBuffer(Wide(fields[1]), id, offset);
	if (command == "LIVE_ARM" && fields.size() == 16) {
		LiveSelector selector;
		constexpr std::string_view calls[]{"draw", "draw_indexed", "dispatch"};
		constexpr std::string_view bindings[]{"ib", "vb", "cbv", "srv", "uav", "texture"};
		const auto call = std::find(std::begin(calls), std::end(calls), fields[1]);
		const auto binding = std::find(std::begin(bindings), std::end(bindings), fields[2]);
		if (call == std::end(calls) || binding == std::end(bindings))
			return Error("Unknown call or binding.");
		selector.call = static_cast<Call>(call - std::begin(calls));
		selector.binding = static_cast<Binding>(binding - std::begin(bindings));
		selector.before = fields[7] == "before" || fields[7] == "both";
		selector.after = fields[7] == "after" || fields[7] == "both";
		UINT64 list = 0, resource = 0;
		if (!unsignedArg(3, selector.slot) || !unsignedArg(4, selector.space) ||
			!unsignedArg(5, selector.ordinal) || !unsignedArg(6, selector.frames) ||
			!Number(fields[8], selector.offset) || !unsignedArg(9, selector.length) ||
			!Number(fields[10], list, 16) || !Number(fields[11], resource, 16) ||
			!Number(fields[12], selector.shader, 16) || !unsignedArg(13, selector.elementCount) ||
			!unsignedArg(14, flag) || flag > 1 || !unsignedArg(15, selector.mipMin))
			return Error("Invalid live capture selector.");
		selector.indexedRange = flag != 0;
		selector.commandList = reinterpret_cast<void *>(static_cast<UINT_PTR>(list));
		selector.resource = reinterpret_cast<void *>(static_cast<UINT_PTR>(resource));
		if (selector.binding == Binding::Texture && (!selector.before || selector.after))
			return Error("Texture dHash samples the selected input before the call.");
		auto result = LiveArm(selector);
		DX12HotPathState::Update();
		DX12CommandListRuntime::BumpTrackingGeneration();
		return result;
	}
	if (command == "LIVE_BUFFER" && fields.size() == 3 && Number(fields[1], id, 16) && unsignedArg(2, offset))
		return LiveReadBuffer(id, offset);
	if (command == "LIVE_STATUS" && fields.size() == 2 && Number(fields[1], id))
		return LiveStatus(id);
	if (command == "LIVE_CANCEL" && fields.size() == 2 && Number(fields[1], id))
		return LiveCancel(id);
	if (command == "LIVE_BYTES" && fields.size() == 5 && Number(fields[1], id) &&
		unsignedArg(2, flag) && flag <= 1 && unsignedArg(3, offset) && unsignedArg(4, argument))
		return LiveBytes(id, static_cast<ReadPhase>(flag), offset, argument);
	if (command == "TRACE_ARM" && fields.size() == 4 && unsignedArg(1, offset) &&
		unsignedArg(2, argument) && argument <= 1 && unsignedArg(3, flag) && flag <= 1)
		return ArmTrace(offset, argument != 0, flag != 0);
	if (command == "TRACE_STATUS" && fields.size() == 1)
		return TraceStatus();
	if (command == "TRACE_CANCEL" && fields.size() == 1)
		return StopTrace();
	if (command == "TRACE_LIST" && fields.size() == 3 && Number(fields[1], id) && unsignedArg(2, offset))
		return TraceEvents(id, offset);
	if (command == "TRACE_BYTES" && fields.size() == 3 && Number(fields[1], id) && unsignedArg(2, offset))
		return TraceBytes(id, offset);
	if (command == "SUBMIT_WAKE_ARM" && fields.size() >= 3 && fields.size() <= 7 && unsignedArg(2, argument) &&
		(fields.size() < 4 || (unsignedArg(3, flag) && flag <= 1)) &&
		(fields.size() < 5 || (unsignedArg(4, offset) && offset <= 1)))
		return DX12SubmitWakeTrace::Arm(Wide(fields[1]), argument, flag != 0, offset != 0,
			fields.size() >= 6 ? Wide(fields[5]) : std::wstring{},
			fields.size() == 7 ? Wide(fields[6]) : std::wstring{});
	if (command == "SUBMIT_WAKE_STATUS" && fields.size() == 1)
		return DX12SubmitWakeTrace::Status();
	if (command == "SUBMIT_WAKE_STOP" && fields.size() == 1)
		return DX12SubmitWakeTrace::Status(true);
	if (command == "SUBMIT_WAKE_EVENTS" && fields.size() == 3 && unsignedArg(1, argument) && unsignedArg(2, offset))
		return DX12SubmitWakeTrace::Read(argument, offset);
	if (command == "SUBMIT_WORKER_SAMPLES" && fields.size() == 3 && unsignedArg(1, argument) && unsignedArg(2, offset))
		return DX12SubmitWakeTrace::ReadWorkerSamples(argument, offset);
	if (command == "GPU_TIMELINE_ARM" && fields.size() == 3 && unsignedArg(1, argument) &&
		unsignedArg(2, flag) && flag <= 1)
		return DX12GpuTimeline::Arm(argument, flag != 0);
	if (command == "GPU_TIMELINE_STATUS" && fields.size() == 1)
		return DX12GpuTimeline::Status();
	if (command == "GPU_TIMELINE_STOP" && fields.size() == 1)
		return DX12GpuTimeline::Status(true);
	if (command == "GPU_TIMELINE_EVENTS" && fields.size() == 3 && unsignedArg(1, argument) && unsignedArg(2, offset))
		return DX12GpuTimeline::Read(argument, offset);
	if (command == "SKIN_PROBE_ARM" && (fields.size() == 1 || (fields.size() == 2 && unsignedArg(1, argument))))
		return DX12SkinProbe::Arm(fields.size() == 2 ? argument : 2u);
	if (command == "SKIN_PROBE_STATUS" && fields.size() == 1)
		return DX12SkinProbe::Status();
	if (command == "SKIN_PROBE_CLEAR" && fields.size() == 1) {
		DX12SkinProbe::Clear();
		return DX12SkinProbe::Status();
	}
	if (command == "SKIN_PROBE_RESULTS") {
		if (fields.size() == 4 && Number(fields[1], id) && unsignedArg(3, offset))
			return DX12SkinProbe::Results(id, fields[2], offset);
		if (fields.size() == 3 && Number(fields[1], id) && unsignedArg(2, offset))
			return DX12SkinProbe::Results(id, "draws", offset);
	}
	return Error("Unknown command or invalid arguments.");
}

void Disconnect()
{
	DisconnectNamedPipe(pipe);
	connected = false;
	pendingReply.clear();
}
}

std::string Quote(std::string_view value)
{
	constexpr char hex[] = "0123456789abcdef";
	std::string out = "\"";
	for (unsigned char c : value) {
		if (c == '"' || c == '\\')
			out += '\\';
		if (c < 32) {
			out += "\\u00";
			out += hex[c >> 4];
			out += hex[c & 15];
		} else {
			out += static_cast<char>(c);
		}
	}
	return out + '"';
}

std::string Quote(std::wstring_view value)
{
	if (value.empty())
		return "\"\"";
	const int size = WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
		nullptr, 0, nullptr, nullptr);
	std::string utf8(size, '\0');
	if (size)
		WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
			utf8.data(), size, nullptr, nullptr);
	return Quote(utf8);
}

std::string Pointer(const void *value)
{
	char text[32];
	sprintf_s(text, "%p", value);
	return Quote(text);
}

std::string Error(std::string_view text)
{
	return "{\"error\":" + Quote(text) + "}";
}

bool MetadataOnlyFrame(const wchar_t *directory)
{
	std::lock_guard lock(frameModeLock);
	return directory && metadataFrame == directory;
}

void Configure(bool active, unsigned startupTraceFrames)
{
	enabled.store(active, std::memory_order_release);
	if (!active) {
		DX12GpuTimeline::Stop();
		DX12SkinProbe::Clear();
		StopTrace();
		LiveStop();
		closePending.store(true, std::memory_order_release);
		if (pipeLock.try_lock()) {
			CloseLocked();
			pipeLock.unlock();
		}
	}
	else if (startupTraceFrames)
		ArmTrace(startupTraceFrames, true, false);
}

void Close()
{
	enabled.store(false, std::memory_order_release);
	DX12GpuTimeline::Active.store(0, std::memory_order_release);
	DX12Mcp::SkinProbeActive.store(false, std::memory_order_release);
	if (pipeLock.try_lock()) {
		CloseLocked();
		pipeLock.unlock();
	}
}

void ServicePresent(IDXGISwapChain *swapChain)
{
	// Previously submitted query heaps must retire even after a reload
	// disables MCP, and pipe contention must not extend the capture.
	DX12GpuTimeline::Tick();
	if (!enabled.load(std::memory_order_acquire) && !closePending.load(std::memory_order_acquire))
		return;
	const auto wakeTrace = DX12SubmitWakeTrace::Begin();
	if (wakeTrace.traceId) {
		DX12SubmitWakeTrace::End(wakeTrace, DX12SubmitWakeTrace::Operation::PostPresent,
			nullptr, 0, nullptr, DX12RuntimeState::GetPresentCount());
	}
	std::unique_lock lock(pipeLock, std::try_to_lock);
	if (!lock)
		return;
	if (closePending.load(std::memory_order_acquire))
		CloseLocked();
	if (!enabled.load(std::memory_order_acquire))
		return;
	TickTrace();
	LivePresent();
	DX12SkinProbe::TickPresent();
	const auto now = GetTickCount64();
	if (pipe == INVALID_HANDLE_VALUE) {
		if (now < retryAt)
			return;
		retryAt = now + 1000;
		if (!Open())
			return;
	}
	if (!connected) {
		if (!ConnectNamedPipe(pipe, nullptr)) {
			const DWORD error = GetLastError();
			// A client can time out and close between two Presents. Windows
			// keeps that instance unavailable until the server disconnects it.
			if (error == ERROR_NO_DATA)
				Disconnect();
			if (error != ERROR_PIPE_CONNECTED)
				return;
		}
		connected = true;
		activity = now;
	}
	if (pendingReply.empty()) {
		char buffer[RequestBytes];
		DWORD read = 0;
		if (!ReadFile(pipe, buffer, sizeof(buffer), &read, nullptr)) {
			// After a long frame the client may already have queued a request.
			// Expire an idle connection only after checking its input.
			if (GetLastError() != ERROR_NO_DATA || now - activity > 10000)
				Disconnect();
			return;
		}
		if (!read) {
			Disconnect();
			return;
		}
		activity = now;
		try {
			pendingReply = Dispatch(std::string_view(buffer, read), swapChain);
			if (pendingReply.size() > PipeBytes)
				pendingReply = Error("Response exceeds the pipe budget.");
		} catch (const std::exception &) {
			pendingReply = Error("DX12 MCP could not process the request.");
		}
	} else if (now - activity > 10000) {
		Disconnect();
		return;
	}
	DWORD written = 0;
	if (!WriteFile(pipe, pendingReply.data(), static_cast<DWORD>(pendingReply.size()), &written, nullptr)) {
		if (GetLastError() != ERROR_NO_DATA)
			Disconnect();
		return;
	}
	if (written == pendingReply.size())
		pendingReply.clear();
	else if (written != 0)
		Disconnect();
	if (!enabled.load(std::memory_order_acquire))
		CloseLocked();
}
}

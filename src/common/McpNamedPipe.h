#pragma once

// Shared local-only MCP named pipe server with current-user SDDL ACL (C++20).
// Parameterized by PipeConfig so DX11 and DX12 preserve their exact retry,
// idle timeout, read/write error handling, and oversize/exception replies.

#include <Windows.h>
#include <sddl.h>

#include <algorithm>
#include <exception>
#include <string>
#include <string_view>
#include <vector>

namespace migoto::mcp
{
struct PipeConfig
{
	const wchar_t *pipePrefix = nullptr;
	DWORD outBytes = 64 * 1024;
	DWORD inBytes = 4096;
	ULONGLONG openRetryMs = 1000;
	ULONGLONG idleTimeoutMs = 10000;
	bool expireIdleBeforeRead = false;
	bool disconnectOnZeroRead = true;
	bool disconnectOnWriteNoData = false;
	bool disconnectOnPartialWrite = true;
	bool disconnectOnHandlerException = false;
	const char *oversizeErrorReply = "{\"error\":\"Response exceeds the pipe budget.\"}";
	const char *exceptionErrorReply = nullptr;
};

class LocalNamedPipeServer
{
public:
	static constexpr DWORD kMaxReadBufferBytes = 4096;

	explicit LocalNamedPipeServer(PipeConfig config) noexcept
		: mConfig(config)
	{
	}

	~LocalNamedPipeServer() noexcept
	{
		Close();
	}

	LocalNamedPipeServer(const LocalNamedPipeServer &) = delete;
	LocalNamedPipeServer &operator=(const LocalNamedPipeServer &) = delete;
	LocalNamedPipeServer(LocalNamedPipeServer &&) = delete;
	LocalNamedPipeServer &operator=(LocalNamedPipeServer &&) = delete;

	void Close() noexcept
	{
		if (mHandle != INVALID_HANDLE_VALUE)
			CloseHandle(mHandle);
		mHandle = INVALID_HANDLE_VALUE;
		mConnected = false;
		mPendingReply.clear();
	}

	void Disconnect() noexcept
	{
		if (mHandle != INVALID_HANDLE_VALUE)
			DisconnectNamedPipe(mHandle);
		mConnected = false;
		mPendingReply.clear();
	}

	bool Open()
	{
		if (mHandle != INVALID_HANDLE_VALUE)
			Close();
		if (!mConfig.pipePrefix || !mConfig.pipePrefix[0])
			return false;

		// Only the game account can open this local endpoint.
		HANDLE token = nullptr;
		if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
			return false;
		DWORD size = 0;
		GetTokenInformation(token, TokenUser, nullptr, 0, &size);
		std::vector<unsigned char> user(size);
		const bool valid = size != 0 &&
			GetTokenInformation(token, TokenUser, user.data(), size, &size) != FALSE;
		CloseHandle(token);

		LPWSTR sid = nullptr;
		if (!valid || !ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER *>(user.data())->User.Sid, &sid))
			return false;
		const std::wstring acl = std::wstring(L"D:P(A;;GA;;;") + sid + L")";
		LocalFree(sid);

		PSECURITY_DESCRIPTOR descriptor = nullptr;
		if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(acl.c_str(), SDDL_REVISION_1, &descriptor, nullptr))
			return false;

		SECURITY_ATTRIBUTES security{sizeof(security), descriptor, FALSE};
		const std::wstring name = std::wstring(mConfig.pipePrefix) + std::to_wstring(GetCurrentProcessId());
		mHandle = CreateNamedPipeW(
			name.c_str(),
			PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
			PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_NOWAIT | PIPE_REJECT_REMOTE_CLIENTS,
			1,
			mConfig.outBytes,
			mConfig.inBytes,
			0,
			&security);
		LocalFree(descriptor);
		return mHandle != INVALID_HANDLE_VALUE;
	}

	template <typename Handler>
	void Pump(ULONGLONG now, Handler &&handler)
	{
		if (mHandle == INVALID_HANDLE_VALUE) {
			if (now < mRetryAt)
				return;
			mRetryAt = now + mConfig.openRetryMs;
			try {
				if (!Open())
					return;
			} catch (const std::exception &) {
				Disconnect();
				return;
			}
		}

		if (!mConnected) {
			if (!ConnectNamedPipe(mHandle, nullptr)) {
				const DWORD error = GetLastError();
				// A client can time out and close between two Presents. Windows
				// keeps that instance unavailable until the server disconnects it.
				if (error == ERROR_NO_DATA)
					Disconnect();
				if (error != ERROR_PIPE_CONNECTED)
					return;
			}
			mConnected = true;
			mLastActivity = now;
		}

		if (mConfig.expireIdleBeforeRead && (now - mLastActivity > mConfig.idleTimeoutMs)) {
			Disconnect();
			return;
		}

		if (mPendingReply.empty()) {
			char buffer[kMaxReadBufferBytes];
			const DWORD readCap = (std::min)(mConfig.inBytes, kMaxReadBufferBytes);
			if (readCap == 0)
				return;
			DWORD count = 0;
			if (!ReadFile(mHandle, buffer, readCap, &count, nullptr)) {
				const DWORD error = GetLastError();
				// When expireIdleBeforeRead is false, expire an idle connection only
				// after checking whether the client already queued a request.
				if (error != ERROR_NO_DATA ||
					(!mConfig.expireIdleBeforeRead && now - mLastActivity > mConfig.idleTimeoutMs)) {
					Disconnect();
				}
				return;
			}
			if (!count) {
				if (mConfig.disconnectOnZeroRead)
					Disconnect();
				else
					mLastActivity = now;
				return;
			}
			mLastActivity = now;
			try {
				mPendingReply = handler(std::string_view(buffer, count));
				if (mPendingReply.size() > mConfig.outBytes) {
					mPendingReply = mConfig.oversizeErrorReply
						? mConfig.oversizeErrorReply
						: "{\"error\":\"Response exceeds the pipe budget.\"}";
				}
			} catch (const std::exception &) {
				if (mConfig.disconnectOnHandlerException) {
					Disconnect();
					return;
				}
				mPendingReply = mConfig.exceptionErrorReply
					? mConfig.exceptionErrorReply
					: "{\"error\":\"Request processing failed.\"}";
			}
		} else if (!mConfig.expireIdleBeforeRead && (now - mLastActivity > mConfig.idleTimeoutMs)) {
			Disconnect();
			return;
		}

		DWORD written = 0;
		if (!WriteFile(mHandle, mPendingReply.data(), static_cast<DWORD>(mPendingReply.size()), &written, nullptr)) {
			if (mConfig.disconnectOnWriteNoData || GetLastError() != ERROR_NO_DATA)
				Disconnect();
			return;
		}
		if (written == mPendingReply.size())
			mPendingReply.clear();
		else if (mConfig.disconnectOnPartialWrite && written != 0)
			Disconnect();
	}

private:
	PipeConfig mConfig{};
	HANDLE mHandle = INVALID_HANDLE_VALUE;
	bool mConnected = false;
	ULONGLONG mRetryAt = 0;
	ULONGLONG mLastActivity = 0;
	std::string mPendingReply;
};
} // namespace migoto::mcp

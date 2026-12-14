#pragma once

#include "LifecycleTestTrace.h"

#include <string>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <csignal>
#include <chrono>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace OpenTuneTest {

inline constexpr unsigned long lifecycleWatchdogApprovalTimeoutMs = 3000;

inline constexpr const char* lifecycleChildArgument = "--opentune-lifecycle-child";

// 当前进程是否为看门狗派生的子进程。两处分发（ARALifecycle main 与 run()）
// 共用同一判据文本，避免字符串字面量各自漂移。
inline bool isLifecycleChildInvocation(int argc, char** argv)
{
    for (int index = 1; index < argc; ++index)
        if (std::string(argv[index]) == lifecycleChildArgument)
            return true;
    return false;
}
namespace detail {

inline void watchdogFailure(const char* testName)
{
    trace(testName, "watchdog_failure");
}

#if defined(_WIN32)

inline std::wstring wideArg(const char* value)
{
    const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value, -1, nullptr, 0);
    const UINT codePage = length != 0 ? CP_UTF8 : CP_ACP;
    const int required = MultiByteToWideChar(codePage, 0, value, -1, nullptr, 0);
    std::wstring result(static_cast<size_t>(required), L'\0');
    MultiByteToWideChar(codePage, 0, value, -1, result.data(), required);
    result.resize(result.size() - 1);
    return result;
}

inline std::wstring executablePath(const char* argv0)
{
    std::vector<wchar_t> buffer(MAX_PATH);
    for (;;) {
        const DWORD length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (length == 0)
            return wideArg(argv0);
        if (length < buffer.size() - 1)
            return std::wstring(buffer.data(), length);
        buffer.resize(buffer.size() * 2);
    }
}

inline void appendQuoted(std::wstring& commandLine, const std::wstring& argument)
{
    commandLine.push_back(L'"');
    size_t backslashes = 0;
    for (const wchar_t character : argument) {
        if (character == L'\\') {
            ++backslashes;
        } else if (character == L'"') {
            commandLine.append(backslashes * 2 + 1, L'\\');
            commandLine.push_back(L'"');
            backslashes = 0;
        } else {
            commandLine.append(backslashes, L'\\');
            commandLine.push_back(character);
            backslashes = 0;
        }
    }
    commandLine.append(backslashes * 2, L'\\');
    commandLine.push_back(L'"');
}

inline std::wstring commandLine(int argc, char** argv, const std::wstring& executable)
{
    std::wstring result;
    appendQuoted(result, executable);
    for (int index = 1; index < argc; ++index) {
        result.push_back(L' ');
        appendQuoted(result, wideArg(argv[index]));
    }
    result += L' ';
    result += wideArg(lifecycleChildArgument);
    return result;
}

#endif // _WIN32 detail helpers

} // namespace detail

#if defined(_WIN32)

template <typename ChildMain>
int run(int argc, char** argv, const char* testName, ChildMain childMain)
{
    if (isLifecycleChildInvocation(argc, argv))
        return childMain(argc, argv);

    STARTUPINFOW startupInfo{};
    startupInfo.cb = sizeof(startupInfo);
    PROCESS_INFORMATION processInfo{};
    std::wstring command = detail::commandLine(argc, argv, detail::executablePath(argv[0]));
    std::vector<wchar_t> mutableCommand(command.begin(), command.end());
    mutableCommand.push_back(L'\0');

    if (!CreateProcessW(nullptr, mutableCommand.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr,
        &startupInfo, &processInfo)) {
        detail::watchdogFailure(testName);
        return 1;
    }

    const DWORD waitResult = WaitForSingleObject(processInfo.hProcess, lifecycleWatchdogApprovalTimeoutMs);
    if (waitResult == WAIT_TIMEOUT) {
        detail::watchdogFailure(testName);
        if (!TerminateProcess(processInfo.hProcess, 1))
        {
            detail::watchdogFailure(testName);
            WaitForSingleObject(processInfo.hProcess, 0);
            CloseHandle(processInfo.hThread);
            CloseHandle(processInfo.hProcess);
            return 1;
        }
        WaitForSingleObject(processInfo.hProcess, INFINITE);
        CloseHandle(processInfo.hThread);
        CloseHandle(processInfo.hProcess);
        return 1;
    }

    if (waitResult == WAIT_FAILED)
    {
        detail::watchdogFailure(testName);
        TerminateProcess(processInfo.hProcess, 1);
        WaitForSingleObject(processInfo.hProcess, INFINITE);
        CloseHandle(processInfo.hThread);
        CloseHandle(processInfo.hProcess);
        return 1;
    }

    DWORD exitCode = 1;
    if (!GetExitCodeProcess(processInfo.hProcess, &exitCode))
    {
        detail::watchdogFailure(testName);
        CloseHandle(processInfo.hThread);
        CloseHandle(processInfo.hProcess);
        return 1;
    }
    CloseHandle(processInfo.hThread);
    CloseHandle(processInfo.hProcess);
    return static_cast<int>(exitCode);
}

#else

// POSIX: fork+exec a real child process exactly as on Windows. 每個 scenario 進程
// 完全隔離是合約的一部分：shutdown scenario 會關閉 process-wide 的
// ProcessRenderRuntime / F0 runtime singleton，殘留狀態進入後續 scenario 會讓
// 所有跨線程投遞被拒絕（rejected）——同進程順序執行必敗。
// 額外帶 watchdog：逾時的 child 被 SIGKILL，父進程回報失敗而不是 hang。
template <typename ChildMain>
int run(int argc, char** argv, const char* testName, ChildMain childMain)
{
    for (int index = 1; index < argc; ++index)
        if (std::string(argv[index]) == "--opentune-lifecycle-child")
            return childMain(argc, argv);

    // child 重跑自身並帶隔離旗標；childMain 在 exec 後的新進程入口攔截它。
    std::vector<std::string> args;
    args.push_back(argv[0]);
    for (int index = 1; index < argc; ++index)
        args.emplace_back(argv[index]);
    args.emplace_back("--opentune-lifecycle-child");

    std::vector<char*> execArgv;
    execArgv.reserve(args.size() + 1);
    for (auto& arg : args)
        execArgv.push_back(arg.data());
    execArgv.push_back(nullptr);

    const pid_t child = fork();
    if (child < 0)
    {
        detail::watchdogFailure(testName);
        return 1;
    }
    if (child == 0)
    {
        // stdout/stderr 直接繼承：失敗 trace 與成功 JSON 走原通道。
        execv(execArgv[0], execArgv.data());
        _exit(127);
    }

    // 逾時 watchdog：每次 waitpid(WNOHANG) 後睡 10ms，超過批准時限就殺掉。
    const auto deadline = std::chrono::steady_clock::now()
        + std::chrono::milliseconds(lifecycleWatchdogApprovalTimeoutMs);
    int status = 0;
    for (;;)
    {
        const pid_t result = waitpid(child, &status, WNOHANG);
        if (result == child)
            break;
        if (result < 0)
        {
            detail::watchdogFailure(testName);
            return 1;
        }
        if (std::chrono::steady_clock::now() >= deadline)
        {
            detail::watchdogFailure(testName);
            kill(child, SIGKILL);
            waitpid(child, &status, 0);
            return 1;
        }
        usleep(10000);
    }

    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    detail::watchdogFailure(testName);
    return 1;
}

#endif

} // namespace OpenTuneTest

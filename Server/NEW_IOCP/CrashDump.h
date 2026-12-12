#pragma once

// 크래시 덤프 (Windows)
//
// 처리되지 않은 예외(널 포인터 접근 등), 순수 가상 함수 호출, CRT 잘못된 인자, std::terminate 에서
// 실행 파일 옆에 crash_<날짜_시각>.dmp 를 쓰고 로그에 남긴 뒤 종료한다. 덤프는 Visual Studio / WinDbg 로 열어
// 크래시가 난 스레드의 호출 스택과 지역 변수를 볼 수 있다 (같은 빌드의 .pdb 필요).
//
//   crash::Install(exe_dir);   // main 시작 직후

#include "ServerLog.h"

#include <windows.h>
#include <dbghelp.h>

#include <cstdlib>
#include <ctime>
#include <exception>
#include <string>
#pragma comment(lib, "dbghelp.lib")

namespace crash
{
inline std::string &DumpDirectory()
{
    static std::string dir = ".";
    return dir;
}

inline std::string &LastDumpPath()
{
    static std::string path;
    return path;
}

inline void WriteDump(EXCEPTION_POINTERS *ep, const char *reason)
{
    // 두 스레드가 동시에 죽어도 덤프는 하나만
    static volatile LONG once = 0;
    if (InterlockedExchange(&once, 1) != 0)
        return;

    char name[64];
    const std::time_t t = std::time(nullptr);
    std::tm tm_buf;
    localtime_s(&tm_buf, &t);
    std::strftime(name, sizeof(name), "crash_%Y%m%d_%H%M%S.dmp", &tm_buf);
    const std::string path = DumpDirectory() + "\\" + name;
    LastDumpPath() = path;

    HANDLE file = CreateFileA(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    bool ok = false;
    if (file != INVALID_HANDLE_VALUE)
    {
        MINIDUMP_EXCEPTION_INFORMATION info;
        info.ThreadId = GetCurrentThreadId();
        info.ExceptionPointers = ep;
        info.ClientPointers = FALSE;
        const MINIDUMP_TYPE type = static_cast<MINIDUMP_TYPE>(MiniDumpWithThreadInfo | MiniDumpWithIndirectlyReferencedMemory |
                                                              MiniDumpWithDataSegs);
        ok = MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), file, type, ep ? &info : nullptr, nullptr,
                               nullptr) != FALSE;
        CloseHandle(file);
    }
    const unsigned long code = ep && ep->ExceptionRecord ? ep->ExceptionRecord->ExceptionCode : 0;
    LOG_ERROR("CRASH (%s, exception 0x%08lx, thread %lu): %s %s", reason, code, GetCurrentThreadId(),
              ok ? "dump written to" : "could not write dump", path.c_str());
    g_log.Flush();
    std::fflush(stdout);
}

inline LONG WINAPI OnUnhandledException(EXCEPTION_POINTERS *ep)
{
    WriteDump(ep, "unhandled exception");
    return EXCEPTION_EXECUTE_HANDLER; // 프로세스 종료
}

// 예외 정보가 없는 경우: 일부러 예외를 일으켜서 그 지점의 스택으로 덤프를 남긴다
inline void DumpHere(const char *reason)
{
    __try
    {
        RaiseException(0xE0000001, 0, 0, nullptr);
    }
    __except (WriteDump(GetExceptionInformation(), reason), EXCEPTION_EXECUTE_HANDLER)
    {
    }
    std::_Exit(3);
}

inline void OnPureCall() { DumpHere("pure virtual call"); }
inline void OnInvalidParameter(const wchar_t *, const wchar_t *, const wchar_t *, unsigned int, uintptr_t)
{
    DumpHere("invalid CRT parameter");
}
inline void OnTerminate() { DumpHere("std::terminate"); }

inline void Install(const std::string &dump_directory)
{
    DumpDirectory() = dump_directory;
    SetUnhandledExceptionFilter(OnUnhandledException);
    _set_purecall_handler(OnPureCall);
    _set_invalid_parameter_handler(OnInvalidParameter);
    std::set_terminate(OnTerminate);
    // 디버그 CRT 의 오류 대화 상자 대신 처리기로 오게 (CI 에서 멈추지 않게)
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
}
} // namespace crash

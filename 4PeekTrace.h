/*
 * 4PeekTrace.h — TEMPORARY diagnostics for a deck that crashes / stalls.
 * Appends to %TEMP%\4Peek.log; each line is on disk before the next step
 * runs, so the last one names the step that never returned.
 */
#pragma once
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>

inline void Trace(const char* fmt, ...)
{
    char line[600];
    int n = _snprintf_s(line, sizeof(line), _TRUNCATE, "%10llu [%5lu] ",
                        (unsigned long long)GetTickCount64(), GetCurrentThreadId());
    if (n < 0) return;
    va_list a;
    va_start(a, fmt);
    _vsnprintf_s(line + n, sizeof(line) - n - 2, _TRUNCATE, fmt, a);
    va_end(a);
    strcat_s(line, "\r\n");
    WCHAR path[MAX_PATH + 16];
    const DWORD len = GetTempPathW(MAX_PATH, path);
    if (!len || len >= MAX_PATH) return;
    wcscat_s(path, L"4Peek.log");
    HANDLE h = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD put = 0;
    WriteFile(h, line, (DWORD)strlen(line), &put, nullptr);
    CloseHandle(h);
}

inline LONG WINAPI TraceCrash(EXCEPTION_POINTERS* e)
{
    const void* at = e->ExceptionRecord->ExceptionAddress;
    HMODULE m = nullptr;
    char name[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)at, &m))
        GetModuleFileNameA(m, name, MAX_PATH);
    Trace("CRASH code=%08lX module=%s offset=%llX", e->ExceptionRecord->ExceptionCode, name,
          (unsigned long long)((const char*)at - (const char*)m));
    return EXCEPTION_CONTINUE_SEARCH;
}

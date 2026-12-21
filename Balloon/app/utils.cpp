#include "stdafx.h"

#include <stdarg.h>

extern LPWSTR ServiceName;
extern LPWSTR DisplayName;

extern CService srvc;

void ErrorHandler(char *s, int err)
{
    printf("Failed. Error %d ", err);

    LPTSTR lpMsgBuf;
    if (FormatMessage(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                      NULL,
                      err,
                      MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
                      (LPTSTR)&lpMsgBuf,
                      0,
                      NULL) > 0)
    {
        _tprintf(L"%s\n", lpMsgBuf);
        LocalFree(lpMsgBuf);
    }
    else
    {
        printf("unknown error\n");
    }

    FILE *pLog;
    if (fopen_s(&pLog, "balloon.log", "a") == 0 && pLog)
    {
        fprintf(pLog, "%s failed, error code = %d\n", s, err);
        fclose(pLog);
    }

    ExitProcess(err);
}

void PrintMessage(char *s)
{
#ifdef DBG
    FILE *pLog;
    if (fopen_s(&pLog, "balloon.log", "a") == 0)
    {
        fprintf(pLog, "%s\n", s);
        fclose(pLog);
    }
#endif
}

// blnsvr runs in session 0, where OutputDebugString is only visible to an
// elevated global capture, so traces go to a log file instead.
//
// Nothing on the trace path blocks. The worker under investigation is killed
// by TerminateThread at an arbitrary point, and TerminateThread releases no
// locks: a critical section held at that moment would never be released and
// every later trace, including those from the PnP callback, would deadlock.
// A handle opened for FILE_APPEND_DATA appends atomically, so writers need no
// lock, and the handle is published with an interlocked exchange rather than
// an init-once, which has the same hazard inside its callback.
static HANDLE g_TraceFile = NULL;

static HANDLE TraceLogFile()
{
    HANDLE file = (HANDLE)InterlockedCompareExchangePointer((volatile PVOID *)&g_TraceFile, NULL, NULL);
    HANDLE published;
    char path[MAX_PATH];
    UINT length;

    if (file != NULL)
    {
        return file;
    }

    file = INVALID_HANDLE_VALUE;

    length = GetSystemWindowsDirectoryA(path, ARRAYSIZE(path));
    if (length != 0 && length < ARRAYSIZE(path) &&
        SUCCEEDED(StringCchCatA(path, ARRAYSIZE(path), "\\Temp\\blnsvr-trace.log")))
    {
        // Appended, not truncated, so consecutive service starts land in one
        // ordered file. Deliberately not write-through: flushing every line
        // would add milliseconds to the PnP callback and to the worker loop,
        // which is the timing under investigation. Copy the log before
        // accepting the reboot prompt.
        file = CreateFileA(path,
                           FILE_APPEND_DATA,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL,
                           OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL,
                           NULL);
    }

    // A failed open is published too, so the open is not retried per line.
    published = (HANDLE)InterlockedCompareExchangePointer((volatile PVOID *)&g_TraceFile, file, NULL);
    if (published != NULL)
    {
        if (file != INVALID_HANDLE_VALUE)
        {
            CloseHandle(file);
        }
        return published;
    }

    return file;
}

// Temporary diagnostics for upgrade testing in Release builds.
void TraceBalloonRemoval(const char *format, ...)
{
    DWORD lastError = GetLastError();
    char message[256];
    char line[448];
    SYSTEMTIME now;
    va_list arguments;
    HANDLE file;

    va_start(arguments, format);
    StringCchVPrintfA(message, ARRAYSIZE(message), format, arguments);
    va_end(arguments);

    // Local wall clock so lines correlate directly with setupapi.dev.log and
    // with external handle sampling.
    GetLocalTime(&now);

    StringCchPrintfA(line,
                     ARRAYSIZE(line),
                     "[BalloonService] %02u:%02u:%02u.%03u pid=%lu tid=%lu tick=%llu %s\n",
                     now.wHour,
                     now.wMinute,
                     now.wSecond,
                     now.wMilliseconds,
                     GetCurrentProcessId(),
                     GetCurrentThreadId(),
                     GetTickCount64(),
                     message);

    // OutputDebugString is not used: with a capture tool attached it waits on
    // a system wide mutex and on that tool to consume each message, which is
    // the slowest step on this path and sits inside the PnP callback.
    file = TraceLogFile();
    if (file != INVALID_HANDLE_VALUE)
    {
        DWORD cbWritten = 0;

        WriteFile(file, line, (DWORD)strlen(line), &cbWritten, NULL);
    }

    SetLastError(lastError);
}

// Window B is expected to be microseconds wide, which GetTickCount64 cannot
// resolve, so the removal traces use the performance counter for that span.
ULONGLONG ElapsedMicroseconds(const LARGE_INTEGER &From, const LARGE_INTEGER &To)
{
    LARGE_INTEGER frequency;
    LONGLONG delta;

    if (!QueryPerformanceFrequency(&frequency) || frequency.QuadPart == 0)
    {
        return 0;
    }

    delta = To.QuadPart - From.QuadPart;
    if (delta < 0)
    {
        delta = 0;
    }

    return (ULONGLONG)((delta * 1000000LL) / frequency.QuadPart);
}

// Identifies which installed copy of blnsvr.exe is running: the MSI copy under
// Program Files, or the INF copy under System32 or the driver store.
void TraceBalloonModuleIdentity()
{
    DWORD lastError = GetLastError();
    WCHAR modulePath[MAX_PATH];
    DWORD length = GetModuleFileNameW(NULL, modulePath, ARRAYSIZE(modulePath));

    if (length == 0 || length >= ARRAYSIZE(modulePath))
    {
        TraceBalloonRemoval("Module image unavailable: error=%lu", GetLastError());
    }
    else
    {
        TraceBalloonRemoval("Module image: %ls", modulePath);
    }

    TraceBalloonRemoval("Module build: " __DATE__ " " __TIME__);
    SetLastError(lastError);
}

void ShowUsage()
{
    printf("\n");
    printf("USAGE:\n");
    printf("blnsvr -i\tInstall service\n");
    printf("blnsvr -u\tUninstall service\n");
    printf("blnsvr -r\tRun service\n");
    printf("blnsvr -s\tStop service\n");
    printf("blnsvr status\tCurrent status\n");
    printf("\n");
}

BOOL InstallService()
{
    SC_HANDLE newService;
    SC_HANDLE scm;
    TCHAR szBuffer[255];
    TCHAR szDependencies[255] = {0};
    TCHAR szPath[MAX_PATH];

    GetModuleFileName(GetModuleHandle(NULL), szPath, MAX_PATH);
    if (FAILED(StringCchCopy(szBuffer, 255, TEXT("\""))))
    {
        return FALSE;
    }
    if (FAILED(StringCchCat(szBuffer, 255, szPath)))
    {
        return FALSE;
    }
    if (FAILED(StringCchCat(szBuffer, 255, TEXT("\""))))
    {
        return FALSE;
    }

    // Balloon Service depends from Windows Management Instrumentation
    if (FAILED(StringCchCopy(szDependencies, 255, TEXT("Winmgmt"))))
    {
        return FALSE;
    }

    scm = OpenSCManager(NULL, NULL, SC_MANAGER_CREATE_SERVICE);
    if (scm == NULL)
    {
        ErrorHandler("OpenSCManager", GetLastError());
    }
    newService = CreateService(scm,
                               ServiceName,
                               DisplayName,
                               SERVICE_ALL_ACCESS,
                               SERVICE_WIN32_OWN_PROCESS,
                               SERVICE_AUTO_START,
                               SERVICE_ERROR_NORMAL,
                               szBuffer,
                               NULL,
                               NULL,
                               szDependencies,
                               NULL,
                               NULL);
    if (!newService)
    {
        ErrorHandler("CreateService", GetLastError());
        return FALSE;
    }
    else
    {
        printf("Service Installed\n");
        ServiceRun();
    }

    CloseServiceHandle(newService);
    CloseServiceHandle(scm);

    return TRUE;
}

BOOL UninstallService()
{
    SC_HANDLE service;
    SC_HANDLE scm;
    BOOL res;
    SERVICE_STATUS status;

    scm = OpenSCManager(NULL, NULL, SC_MANAGER_ALL_ACCESS);
    if (!scm)
    {
        ErrorHandler("OpenSCManager", GetLastError());
    }

    service = OpenService(scm, ServiceName, SERVICE_ALL_ACCESS | DELETE);
    if (!service)
    {
        ErrorHandler("OpenService", GetLastError());
    }

    res = QueryServiceStatus(service, &status);
    if (!res)
    {
        ErrorHandler("QueryServiceStatus", GetLastError());
    }

    if (status.dwCurrentState != SERVICE_STOPPED)
    {
        printf("Stopping service...\n");
        res = ControlService(service, SERVICE_CONTROL_STOP, &status);
        if (!res)
        {
            ErrorHandler("ControlService", GetLastError());
        }
        Sleep(5000);
    }

    res = DeleteService(service);
    if (res)
    {
        printf("Service Uninstalled\n");
    }
    else
    {
        ErrorHandler("DeleteService", GetLastError());
    }

    CloseServiceHandle(service);
    CloseServiceHandle(scm);

    return TRUE;
}

BOOL ServiceRun()
{
    SC_HANDLE scm, Service;
    SERVICE_STATUS ssStatus;
    DWORD dwOldCheckPoint;
    DWORD dwStartTickCount;
    DWORD dwWaitTime;
    DWORD dwStatus;

    scm = OpenSCManager(NULL, NULL, SC_MANAGER_ALL_ACCESS);
    if (!scm)
    {
        ErrorHandler("OpenSCManager", GetLastError());
    }

    Service = OpenService(scm, ServiceName, SERVICE_ALL_ACCESS);
    if (!Service)
    {
        ErrorHandler("OpenService", GetLastError());
        return FALSE;
    }
    else
    {
        StartService(Service, 0, NULL);
        srvc.GetStatus(Service);

        if (!QueryServiceStatus(Service, &ssStatus))
        {
            ErrorHandler("QueryServiceStatus", GetLastError());
        }
        dwStartTickCount = GetTickCount();
        dwOldCheckPoint = ssStatus.dwCheckPoint;

        while (ssStatus.dwCurrentState == SERVICE_START_PENDING)
        {
            dwWaitTime = ssStatus.dwWaitHint / 10;

            if (dwWaitTime < 1000)
            {
                dwWaitTime = 1000;
            }
            else if (dwWaitTime > 10000)
            {
                dwWaitTime = 10000;
            }

            Sleep(dwWaitTime);

            if (!QueryServiceStatus(Service, &ssStatus))
            {
                break;
            }

            if (ssStatus.dwCheckPoint > dwOldCheckPoint)
            {
                dwStartTickCount = GetTickCount();
                dwOldCheckPoint = ssStatus.dwCheckPoint;
            }
            else
            {
                if (GetTickCount() - dwStartTickCount > ssStatus.dwWaitHint)
                {
                    break;
                }
            }
        }

        if (ssStatus.dwCurrentState == SERVICE_RUNNING)
        {
            srvc.GetStatus(Service);
            dwStatus = NO_ERROR;
        }
        else
        {

            printf("\nService not started.\n");
            printf("  Current State: %d\n", ssStatus.dwCurrentState);
            printf("  Exit Code: %d\n", ssStatus.dwWin32ExitCode);
            printf("  Service Specific Exit Code: %d\n", ssStatus.dwServiceSpecificExitCode);
            printf("  Check Point: %d\n", ssStatus.dwCheckPoint);
            printf("  Wait Hint: %d\n", ssStatus.dwWaitHint);
            dwStatus = GetLastError();
        }
    }

    CloseServiceHandle(scm);
    CloseServiceHandle(Service);
    return TRUE;
}

BOOL ServiceControl(int ctrl)
{
    SC_HANDLE service;
    SC_HANDLE scm;
    BOOL res = TRUE;
    SERVICE_STATUS status;

    scm = OpenSCManager(NULL, NULL, SC_MANAGER_ALL_ACCESS);
    if (!scm)
    {
        ErrorHandler("OpenSCManager", GetLastError());
    }

    service = OpenService(scm, ServiceName, SERVICE_ALL_ACCESS);
    if (!service)
    {
        ErrorHandler("OpenService", GetLastError());
    }

    if (ctrl == SERVICE_CONTROL_STOP)
    {
        printf("Service is stopping...\n");
        res = ControlService(service, SERVICE_CONTROL_STOP, &status);
    }

    if (!res)
    {
        ErrorHandler("ControlService", GetLastError());
    }
    else
    {
        srvc.GetStatus(service);
    }

    CloseServiceHandle(service);
    CloseServiceHandle(scm);

    return TRUE;
}

BOOL GetConfiguration()
{
    SC_HANDLE service;
    SC_HANDLE scm;
    BOOL res;
    LPQUERY_SERVICE_CONFIG buffer;
    DWORD sizeNeeded;

    scm = OpenSCManager(NULL, NULL, SC_MANAGER_ALL_ACCESS);
    if (!scm)
    {
        ErrorHandler("OpenSCManager", GetLastError());
    }

    service = OpenService(scm, ServiceName, SERVICE_QUERY_CONFIG);
    if (!service)
    {
        ErrorHandler("OpenService", GetLastError());
    }

    buffer = (LPQUERY_SERVICE_CONFIG)LocalAlloc(LPTR, 4096);
    if (!buffer)
    {
        ErrorHandler("LocalAlloc", GetLastError());
    }
    res = QueryServiceConfig(service, buffer, 4096, &sizeNeeded);
    if (!res)
    {
        ErrorHandler("QueryServiceConfig", GetLastError());
    }

    printf("Service name:\t%S\n", buffer->lpDisplayName);
    printf("Service type:\t%d\n", buffer->dwServiceType);
    printf("Start type:\t%d\n", buffer->dwStartType);
    printf("Start name:\t%S\n", buffer->lpServiceStartName);
    printf("Path:\t\t%S\n", buffer->lpBinaryPathName);

    LocalFree(buffer);

    CloseServiceHandle(service);
    CloseServiceHandle(scm);
    return TRUE;
}

BOOL ChangeConfig()
{
    SC_HANDLE service;
    SC_HANDLE scm;
    BOOL res;
    SC_LOCK lock;

    scm = OpenSCManager(NULL, NULL, SC_MANAGER_ALL_ACCESS | GENERIC_WRITE);
    if (!scm)
    {
        ErrorHandler("OpenSCManager", GetLastError());
    }
    lock = LockServiceDatabase(scm);
    if (lock == 0)
    {
        ErrorHandler("LockServiceDatabase", GetLastError());
    }
    service = OpenService(scm, ServiceName, SERVICE_ALL_ACCESS);
    if (!service)
    {
        ErrorHandler("OpenService", GetLastError());
    }
    res = ChangeServiceConfig(service,
                              SERVICE_NO_CHANGE,
                              SERVICE_NO_CHANGE,
                              SERVICE_NO_CHANGE,
                              NULL,
                              NULL,
                              NULL,
                              NULL,
                              NULL,
                              NULL,
                              NULL);
    if (!res)
    {
        UnlockServiceDatabase(lock);
        ErrorHandler("ChangeServiceConfig", GetLastError());
    }

    res = UnlockServiceDatabase(lock);
    if (!res)
    {
        ErrorHandler("UnlockServiceDatabase", GetLastError());
    }
    CloseServiceHandle(service);
    CloseServiceHandle(scm);
    return TRUE;
}

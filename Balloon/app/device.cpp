#include "stdafx.h"

static void CloseDeviceHandleWithTrace(HANDLE device)
{
    TraceBalloonRemoval("CloseHandle begin: device=%p", device);
    BOOL closed = CloseHandle(device);
    TraceBalloonRemoval("CloseHandle returned: device=%p success=%d error=%lu",
                        device,
                        closed,
                        closed ? ERROR_SUCCESS : GetLastError());
}

CDevice::CDevice()
{
    m_pMemStat = NULL;
    m_pService = NULL;
    m_hThread = NULL;
    m_evtInitialized = NULL;
    m_evtTerminate = NULL;
    m_evtWrite = NULL;
}

CDevice::~CDevice()
{
    Fini();
}

BOOL CDevice::Init(CService *Service)
{
    m_pMemStat = new CMemStat();
    if (!m_pMemStat || !m_pMemStat->Init())
    {
        return FALSE;
    }

    m_evtInitialized = CreateEvent(NULL, FALSE, FALSE, NULL);
    if (!m_evtInitialized)
    {
        return FALSE;
    }

    m_evtTerminate = CreateEvent(NULL, FALSE, FALSE, NULL);
    if (!m_evtTerminate)
    {
        return FALSE;
    }

    m_evtWrite = CreateEvent(NULL, FALSE, FALSE, NULL);
    if (!m_evtWrite)
    {
        return FALSE;
    }

    m_pService = Service;

    return TRUE;
}

VOID CDevice::Fini()
{
    Stop();

    if (m_evtWrite)
    {
        CloseHandle(m_evtWrite);
        m_evtWrite = NULL;
    }

    if (m_evtInitialized)
    {
        CloseHandle(m_evtInitialized);
        m_evtInitialized = NULL;
    }

    if (m_evtTerminate)
    {
        CloseHandle(m_evtTerminate);
        m_evtTerminate = NULL;
    }

    m_pService = NULL;

    delete m_pMemStat;
    m_pMemStat = NULL;
}

DWORD CDevice::Run()
{
    LARGE_INTEGER openedAt = {};
    LARGE_INTEGER registeredAt = {};

    PWCHAR DevicePath = GetDevicePath((LPGUID)&GUID_DEVINTERFACE_BALLOON);
    if (DevicePath == NULL)
    {
        TraceBalloonRemoval("GetDevicePath returned no path");
        PrintMessage("File not found.");
        return ERROR_FILE_NOT_FOUND;
    }

    TraceBalloonRemoval("Opening device interface: %ls", DevicePath);

    HANDLE hDevice = CreateFile(DevicePath,
                                GENERIC_WRITE,
                                0,
                                NULL,
                                OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED,
                                NULL);

    // Window B opens here and closes when registration returns. Nothing
    // between this stamp and that one may trace, or the trace itself is
    // measured as part of the window.
    QueryPerformanceCounter(&openedAt);
    DWORD openError = (hDevice == INVALID_HANDLE_VALUE) ? GetLastError() : ERROR_SUCCESS;

    free(DevicePath);

    if (hDevice == INVALID_HANDLE_VALUE)
    {
        TraceBalloonRemoval("CreateFile failed: error=%lu", openError);
        PrintMessage("Failed to create file.");
        return openError;
    }

    HCMNOTIFICATION devnotify = m_pService->RegisterDeviceHandleNotification(hDevice, &registeredAt);
    DWORD registerError = (devnotify == NULL) ? GetLastError() : ERROR_SUCCESS;

    TraceBalloonRemoval("Window B closed: device=%p registered=%d error=%lu width_us=%llu",
                        hDevice,
                        devnotify != NULL,
                        registerError,
                        ElapsedMicroseconds(openedAt, registeredAt));

    if (!devnotify)
    {
        PrintMessage("Failed to register handle notification.");
        CloseDeviceHandleWithTrace(hDevice);
        return registerError;
    }

    SetEvent(m_evtInitialized);

    WriteLoop(hDevice);

    m_pService->UnregisterNotification(devnotify);
    CloseDeviceHandleWithTrace(hDevice);

    return NO_ERROR;
}

VOID CDevice::WriteLoop(HANDLE hDevice)
{
    HANDLE waitfor[] = {m_evtTerminate, m_evtWrite};
    OVERLAPPED ovlp;
    DWORD timeout;
    DWORD written;
    DWORD waitrc;
    BOOL writerc;

    ZeroMemory(&ovlp, sizeof(ovlp));
    ovlp.hEvent = m_evtWrite;

    while (1)
    {
        // The old version of the balloon driver didn't block write requests
        // until stats were requested. So in order not to consume too much CPU
        // we keep the old 1s delay behavior and switch to infinite wait only
        // if write result is pending.
        timeout = 1000;

        // Update() is the only unbounded, non-interruptible wait in the
        // worker, so its duration decides whether Stop() can meet its 1s
        // budget or falls through to TerminateThread.
        LARGE_INTEGER updateBegin, updateEnd;

        TraceBalloonRemoval("WMI update begin");
        QueryPerformanceCounter(&updateBegin);
        BOOL updated = m_pMemStat->Update();
        QueryPerformanceCounter(&updateEnd);
        TraceBalloonRemoval("WMI update returned: success=%d elapsed_us=%llu",
                            updated,
                            ElapsedMicroseconds(updateBegin, updateEnd));
        if (updated)
        {
            writerc = WriteFile(hDevice, m_pMemStat->GetBuffer(), (DWORD)m_pMemStat->GetSize(), NULL, &ovlp);
            DWORD writeError = writerc ? ERROR_SUCCESS : GetLastError();
            if (writeError == ERROR_IO_PENDING)
            {
                TraceBalloonRemoval("WriteFile pending: device=%p", hDevice);
                timeout = INFINITE;
            }
        }

        waitrc = WaitForMultipleObjects(sizeof(waitfor) / sizeof(waitfor[0]), waitfor, FALSE, timeout);

        if (waitrc == WAIT_OBJECT_0)
        {
            TraceBalloonRemoval("WriteLoop stop: device=%p writePending=%d",
                                hDevice,
                                timeout == INFINITE && !HasOverlappedIoCompleted(&ovlp));
            break;
        }
        else if (waitrc == WAIT_OBJECT_0 + 1)
        {
            if (!GetOverlappedResult(hDevice, &ovlp, &written, FALSE) || (written != m_pMemStat->GetSize()))
            {
                PrintMessage("Failed to write stats.");
            }
        }
    }
}

BOOL CDevice::Start()
{
    DWORD tid, waitrc;

    TraceBalloonRemoval("CDevice::Start: worker=%p", m_hThread);

    if (!m_hThread)
    {
        m_hThread = CreateThread(NULL, 0, (LPTHREAD_START_ROUTINE)DeviceThread, (LPVOID)this, 0, &tid);
        if (!m_hThread)
        {
            TraceBalloonRemoval("CreateThread failed: error=%lu", GetLastError());
            return FALSE;
        }

        TraceBalloonRemoval("Worker thread created: worker=%p workerTid=%lu", m_hThread, tid);

        HANDLE waitfor[] = {m_evtInitialized, m_hThread};
        waitrc = WaitForMultipleObjects(sizeof(waitfor) / sizeof(waitfor[0]), waitfor, FALSE, INFINITE);
        TraceBalloonRemoval("Worker init wait returned: result=0x%lx worker=%p", waitrc, m_hThread);
        if (waitrc != WAIT_OBJECT_0)
        {
            // the thread failed to initialize
            CloseHandle(m_hThread);
            m_hThread = NULL;
        }
    }
    else
    {
        // No thread is created here, so a previous worker handle is retained
        // even if that worker has already exited.
        TraceBalloonRemoval("CDevice::Start: worker handle already present, no thread created");
    }

    // keep the original behavior of reporting success
    // even if the thread failed to initialize
    return TRUE;
}

VOID CDevice::Stop()
{
    TraceBalloonRemoval("CDevice::Stop: worker=%p workerTid=%lu",
                        m_hThread,
                        m_hThread ? GetThreadId(m_hThread) : 0);
    if (m_hThread)
    {
        SetEvent(m_evtTerminate);
        DWORD waitResult = WaitForSingleObject(m_hThread, 1000);
        TraceBalloonRemoval("Worker stop wait returned: result=0x%lx error=%lu",
                            waitResult,
                            waitResult == WAIT_FAILED ? GetLastError() : ERROR_SUCCESS);
        if (waitResult == WAIT_TIMEOUT)
        {
            TraceBalloonRemoval("TerminateThread begin: worker=%p", m_hThread);
            BOOL terminated = TerminateThread(m_hThread, 0);
            TraceBalloonRemoval("TerminateThread returned: success=%d error=%lu",
                                terminated,
                                terminated ? ERROR_SUCCESS : GetLastError());
        }
        CloseHandle(m_hThread);
        m_hThread = NULL;
        TraceBalloonRemoval("CDevice::Stop: worker handle closed and cleared");
    }
}

DWORD WINAPI CDevice::DeviceThread(LPDWORD lParam)
{
    CDevice *pDev = reinterpret_cast<CDevice *>(lParam);
    DWORD result;

    // A worker killed by TerminateThread produces an entry line with no
    // matching exit line, which is the signature being looked for.
    TraceBalloonRemoval("Worker thread entry");
    result = pDev->Run();
    TraceBalloonRemoval("Worker thread exit: result=%lu", result);

    return result;
}

PTCHAR CDevice::GetDevicePath(IN LPGUID InterfaceGuid)
{
    PWSTR DeviceInterfaceList = NULL;
    ULONG DeviceInterfaceListLength = 0;
    PTCHAR DevicePath = NULL;
    CONFIGRET cr;

    do
    {
        cr = CM_Get_Device_Interface_List_Size(&DeviceInterfaceListLength,
                                               InterfaceGuid,
                                               NULL,
                                               CM_GET_DEVICE_INTERFACE_LIST_PRESENT);

        if (cr != CR_SUCCESS)
        {
            break;
        }

        if (DeviceInterfaceList != NULL)
        {
            HeapFree(GetProcessHeap(), 0, DeviceInterfaceList);
        }

        DeviceInterfaceList = (PWSTR)HeapAlloc(GetProcessHeap(),
                                               HEAP_ZERO_MEMORY,
                                               DeviceInterfaceListLength * sizeof(WCHAR));

        if (DeviceInterfaceList == NULL)
        {
            cr = CR_OUT_OF_MEMORY;
            break;
        }

        cr = CM_Get_Device_Interface_List(InterfaceGuid,
                                          NULL,
                                          DeviceInterfaceList,
                                          DeviceInterfaceListLength,
                                          CM_GET_DEVICE_INTERFACE_LIST_PRESENT);

    } while (cr == CR_BUFFER_SMALL);

    if (cr != CR_SUCCESS)
    {
        TraceBalloonRemoval("CM_Get_Device_Interface_List failed: cr=0x%lx", cr);
    }
    else if (DeviceInterfaceList != NULL)
    {
        // An empty list still yields a non-NULL empty path, so count what is
        // actually present: during an upgrade this shows whether the old and
        // new interfaces coexist, and which one is opened first.
        ULONG present = 0;

        for (PCWSTR entry = DeviceInterfaceList; *entry != L'\0'; entry += wcslen(entry) + 1)
        {
            TraceBalloonRemoval("Present device interface %lu: %ls", present, entry);
            present++;
        }

        TraceBalloonRemoval("Present device interfaces: count=%lu", present);
    }

    if (cr == CR_SUCCESS)
    {
        DevicePath = _tcsdup(DeviceInterfaceList);
    }

    if (DeviceInterfaceList != NULL)
    {
        HeapFree(GetProcessHeap(), 0, DeviceInterfaceList);
    }

    return DevicePath;
}

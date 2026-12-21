#include "stdafx.h"

// Statistics polling interval, preserved from the original implementation.
#define BALLOON_STATS_INTERVAL_MS 1000

// A cancelled write is completed by the driver without waiting for the host,
// so this only has to cover cancellation, not a statistics request.
#define BALLOON_DRAIN_TIMEOUT_MS 10000

// The worker can be inside an unbounded WMI call when the service stops.
#define BALLOON_WORKER_JOIN_TIMEOUT_MS 20000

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
    m_hDevice = INVALID_HANDLE_VALUE;
    m_pOverlapped = NULL;
    m_evtWrite = NULL;
    m_WritePending = FALSE;
    m_IoUnresolved = FALSE;
    m_evtDeviceAvailable = NULL;
    m_evtSessionEnd = NULL;
    m_evtShutdown = NULL;

    InitializeSRWLock(&m_DeviceLock);
}

CDevice::~CDevice()
{
    Fini();
}

BOOL CDevice::Init(CService *Service)
{
    DWORD tid;

    m_pMemStat = new CMemStat();
    if (!m_pMemStat || !m_pMemStat->Init())
    {
        return FALSE;
    }

    m_pOverlapped = new OVERLAPPED();
    if (!m_pOverlapped)
    {
        return FALSE;
    }

    m_evtWrite = CreateEvent(NULL, FALSE, FALSE, NULL);
    if (!m_evtWrite)
    {
        return FALSE;
    }

    // Auto-reset: repeated arrivals coalesce into a single probe, and a
    // signal raised while the worker is busy is still pending when it
    // returns to the top of its loop, so no arrival is lost.
    m_evtDeviceAvailable = CreateEvent(NULL, FALSE, FALSE, NULL);
    if (!m_evtDeviceAvailable)
    {
        return FALSE;
    }

    // Manual-reset, cleared by the worker when it begins a session. A removal
    // signalled for a previous session can therefore never end the next one,
    // and a removal racing that reset simply ends the new session at once.
    m_evtSessionEnd = CreateEvent(NULL, TRUE, FALSE, NULL);
    if (!m_evtSessionEnd)
    {
        return FALSE;
    }

    m_evtShutdown = CreateEvent(NULL, TRUE, FALSE, NULL);
    if (!m_evtShutdown)
    {
        return FALSE;
    }

    m_pService = Service;

    // Started here so the worker is already waiting before the caller
    // registers for notifications and signals the first probe.
    m_hThread = CreateThread(NULL, 0, DeviceThread, this, 0, &tid);
    if (!m_hThread)
    {
        TraceBalloonRemoval("CreateThread failed: error=%lu", GetLastError());
        return FALSE;
    }

    TraceBalloonRemoval("Worker thread created: worker=%p workerTid=%lu", m_hThread, tid);

    return TRUE;
}

BOOL CDevice::Fini()
{
    Shutdown();

    if (m_hThread)
    {
        DWORD waitrc = WaitForSingleObject(m_hThread, BALLOON_WORKER_JOIN_TIMEOUT_MS);

        TraceBalloonRemoval("Worker join returned: result=0x%lx error=%lu",
                            waitrc,
                            waitrc == WAIT_FAILED ? GetLastError() : ERROR_SUCCESS);

        if (waitrc != WAIT_OBJECT_0)
        {
            // The worker is still running and may still touch the events, the
            // overlapped state and the statistics object. Everything is
            // deliberately retained rather than freed: terminating the thread
            // would leak the device handle permanently, and freeing what it
            // can still reach would be worse than leaking it. The process is
            // about to exit, which releases all of it.
            TraceBalloonRemoval("Worker did not exit; device resources intentionally retained");
            return FALSE;
        }

        CloseHandle(m_hThread);
        m_hThread = NULL;
    }

    // Past this point the worker has exited, so nothing else can reach any of
    // the state below.
    ReleaseDevice();

    if (m_IoUnresolved)
    {
        // A write never completed. The kernel may still write into the
        // overlapped structure, signal its event and read from the statistics
        // buffer, so all three are leaked deliberately rather than freed
        // underneath an outstanding request. The process is exiting, which
        // releases them safely.
        TraceBalloonRemoval("Unresolved write: overlapped state and statistics buffer intentionally leaked");
        m_pOverlapped = NULL;
        m_evtWrite = NULL;
        m_pMemStat = NULL;
    }

    if (m_evtWrite)
    {
        CloseHandle(m_evtWrite);
        m_evtWrite = NULL;
    }

    delete m_pOverlapped;
    m_pOverlapped = NULL;

    if (m_evtDeviceAvailable)
    {
        CloseHandle(m_evtDeviceAvailable);
        m_evtDeviceAvailable = NULL;
    }

    if (m_evtSessionEnd)
    {
        CloseHandle(m_evtSessionEnd);
        m_evtSessionEnd = NULL;
    }

    if (m_evtShutdown)
    {
        CloseHandle(m_evtShutdown);
        m_evtShutdown = NULL;
    }

    m_pService = NULL;

    delete m_pMemStat;
    m_pMemStat = NULL;

    return TRUE;
}

BOOL CDevice::Start()
{
    TraceBalloonRemoval("CDevice::Start: signalling device available");
    return SetEvent(m_evtDeviceAvailable);
}

VOID CDevice::Stop()
{
    TraceBalloonRemoval("CDevice::Stop: releasing device");
    ReleaseDevice();
    SetEvent(m_evtSessionEnd);
}

VOID CDevice::Shutdown()
{
    TraceBalloonRemoval("CDevice::Shutdown: worker=%p", m_hThread);

    // Events first, so a worker about to open a device sees the shutdown
    // before it publishes a handle.
    if (m_evtShutdown)
    {
        SetEvent(m_evtShutdown);
    }

    // Also ends the current session so the worker leaves its inner loop
    // without waiting for the next statistics interval.
    if (m_evtSessionEnd)
    {
        SetEvent(m_evtSessionEnd);
    }

    // The device is released here rather than left to the worker: the worker
    // can be inside a multi-second statistics update, and a handle still open
    // after the service reports itself stopped would veto a device removal
    // exactly as a live service does.
    ReleaseDevice();
}

VOID CDevice::ReleaseDevice()
{
    HANDLE device;

    // The lock is held only long enough to take ownership of the handle. The
    // close itself runs outside it, because a removal callback must not be
    // delayed and nothing can reach the handle once it has been swapped out.
    AcquireSRWLockExclusive(&m_DeviceLock);
    device = m_hDevice;
    m_hDevice = INVALID_HANDLE_VALUE;
    ReleaseSRWLockExclusive(&m_DeviceLock);

    if (device != INVALID_HANDLE_VALUE)
    {
        CloseDeviceHandleWithTrace(device);
    }
}

BOOL CDevice::SessionEnding()
{
    HANDLE waitfor[] = {m_evtSessionEnd, m_evtShutdown};

    // Both are manual-reset, so polling them does not consume the signal.
    return WaitForMultipleObjects(ARRAYSIZE(waitfor), waitfor, FALSE, 0) != WAIT_TIMEOUT;
}

VOID CDevice::WorkerLoop()
{
    HANDLE waitfor[] = {m_evtShutdown, m_evtDeviceAvailable};

    for (;;)
    {
        DWORD waitrc = WaitForMultipleObjects(ARRAYSIZE(waitfor), waitfor, FALSE, INFINITE);

        if (waitrc != WAIT_OBJECT_0 + 1)
        {
            TraceBalloonRemoval("Worker loop leaving: result=0x%lx", waitrc);
            break;
        }

        RunSession();
    }
}

VOID CDevice::RunSession()
{
    LARGE_INTEGER openedAt = {};
    LARGE_INTEGER registeredAt = {};
    HCMNOTIFICATION notification;
    HANDLE device;
    DWORD registerError;

    if (m_IoUnresolved)
    {
        TraceBalloonRemoval("Session skipped: a previous write never completed");
        return;
    }

    PWCHAR DevicePath = GetDevicePath((LPGUID)&GUID_DEVINTERFACE_BALLOON);
    if (DevicePath == NULL)
    {
        TraceBalloonRemoval("GetDevicePath returned no path");
        PrintMessage("File not found.");
        return;
    }

    // Cleared before the session opens anything, so a removal belonging to the
    // previous session cannot terminate this one. A removal that arrives after
    // this point sets the event again and the session below ends immediately.
    ResetEvent(m_evtSessionEnd);

    TraceBalloonRemoval("Opening device interface: %ls", DevicePath);

    device = CreateFile(DevicePath,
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
    DWORD openError = (device == INVALID_HANDLE_VALUE) ? GetLastError() : ERROR_SUCCESS;

    free(DevicePath);

    if (device == INVALID_HANDLE_VALUE)
    {
        TraceBalloonRemoval("CreateFile failed: error=%lu", openError);
        PrintMessage("Failed to create file.");
        return;
    }

    // Shutdown may have been signalled while the device was being opened.
    // Checked here so the handle is not published, and not registered, for a
    // session that is already over.
    if (SessionEnding())
    {
        TraceBalloonRemoval("Session ended before registration");
        CloseDeviceHandleWithTrace(device);
        return;
    }

    // Published before registering, so that the first callback the
    // registration can deliver already finds a handle it is able to close.
    // Stop() cannot run before this point because it is only reachable from a
    // handle notification, which does not exist yet.
    AcquireSRWLockExclusive(&m_DeviceLock);
    m_hDevice = device;
    ReleaseSRWLockExclusive(&m_DeviceLock);

    notification = m_pService->RegisterDeviceHandleNotification(device, &registeredAt);
    registerError = (notification == NULL) ? GetLastError() : ERROR_SUCCESS;

    TraceBalloonRemoval("Window B closed: device=%p registered=%d error=%lu width_us=%llu",
                        device,
                        notification != NULL,
                        registerError,
                        ElapsedMicroseconds(openedAt, registeredAt));

    if (notification == NULL)
    {
        PrintMessage("Failed to register handle notification.");
        ReleaseDevice();
        return;
    }

    WriteLoop();

    // Resolve the overlapped write before the registration goes away, while
    // the handle may still be usable for cancellation.
    DrainPendingWrite();

    // Synchronous, and with no lock held. On return no callback for this
    // registration is in flight or can start, so the next session cannot be
    // disturbed by this one. In-flight callbacks complete promptly because
    // neither Start() nor Stop() waits for the worker.
    m_pService->UnregisterNotification(notification);

    // Usually already closed by the removal callback; this covers the
    // sessions that ended for any other reason.
    ReleaseDevice();
}

VOID CDevice::WriteLoop()
{
    HANDLE waitfor[] = {m_evtSessionEnd, m_evtShutdown, m_evtWrite};
    DWORD timeout;
    DWORD waitrc;

    while (!SessionEnding())
    {
        // The old version of the balloon driver didn't block write requests
        // until stats were requested. So in order not to consume too much CPU
        // we keep the old 1s delay behavior and switch to infinite wait only
        // if write result is pending.
        timeout = BALLOON_STATS_INTERVAL_MS;

        LARGE_INTEGER updateBegin, updateEnd;

        TraceBalloonRemoval("WMI update begin");
        QueryPerformanceCounter(&updateBegin);
        BOOL updated = m_pMemStat->Update();
        QueryPerformanceCounter(&updateEnd);
        TraceBalloonRemoval("WMI update returned: success=%d elapsed_us=%llu",
                            updated,
                            ElapsedMicroseconds(updateBegin, updateEnd));

        if (updated && !m_WritePending)
        {
            // Shared: concurrent removal callbacks take the lock exclusively,
            // so the handle cannot be closed underneath this call. Issuing an
            // overlapped write returns at once, so the callback waits only for
            // that, never for a statistics update.
            AcquireSRWLockShared(&m_DeviceLock);
            if (m_hDevice != INVALID_HANDLE_VALUE)
            {
                ZeroMemory(m_pOverlapped, sizeof(*m_pOverlapped));
                m_pOverlapped->hEvent = m_evtWrite;

                BOOL writerc =
                    WriteFile(m_hDevice, m_pMemStat->GetBuffer(), (DWORD)m_pMemStat->GetSize(), NULL, m_pOverlapped);
                DWORD writeError = writerc ? ERROR_SUCCESS : GetLastError();

                if (writerc || writeError == ERROR_IO_PENDING)
                {
                    m_WritePending = TRUE;
                    if (!writerc)
                    {
                        TraceBalloonRemoval("WriteFile pending: device=%p", m_hDevice);
                    }
                }
            }
            ReleaseSRWLockShared(&m_DeviceLock);
        }

        // Any outstanding write, including one that completed synchronously,
        // is waited for rather than polled: its event is already signalled in
        // that case, and this keeps the loop from spinning once per second
        // with a request still outstanding.
        if (m_WritePending)
        {
            timeout = INFINITE;
        }

        waitrc = WaitForMultipleObjects(ARRAYSIZE(waitfor), waitfor, FALSE, timeout);

        if (waitrc == WAIT_OBJECT_0 || waitrc == WAIT_OBJECT_0 + 1)
        {
            TraceBalloonRemoval("WriteLoop stop: writePending=%d result=0x%lx", m_WritePending, waitrc);
            break;
        }
        else if (waitrc == WAIT_OBJECT_0 + 2)
        {
            DWORD written = 0;
            BOOL completed;

            m_WritePending = FALSE;

            AcquireSRWLockShared(&m_DeviceLock);
            completed = (m_hDevice != INVALID_HANDLE_VALUE) &&
                        GetOverlappedResult(m_hDevice, m_pOverlapped, &written, FALSE);
            ReleaseSRWLockShared(&m_DeviceLock);

            if (!completed || (written != m_pMemStat->GetSize()))
            {
                PrintMessage("Failed to write stats.");
            }
        }
        else if (waitrc != WAIT_TIMEOUT)
        {
            TraceBalloonRemoval("WriteLoop wait failed: result=0x%lx error=%lu", waitrc, GetLastError());
            break;
        }
    }
}

VOID CDevice::DrainPendingWrite()
{
    DWORD waitrc;

    if (!m_WritePending)
    {
        return;
    }

    // If the handle is still open the request is parked in the driver until
    // the host asks for statistics, so it has to be cancelled explicitly. If a
    // removal callback already closed the handle, cleanup cancelled it there.
    AcquireSRWLockShared(&m_DeviceLock);
    if (m_hDevice != INVALID_HANDLE_VALUE)
    {
        CancelIoEx(m_hDevice, m_pOverlapped);
    }
    ReleaseSRWLockShared(&m_DeviceLock);

    // The completion event, not GetOverlappedResult: on the removal path the
    // handle is already gone and cannot be queried.
    waitrc = WaitForSingleObject(m_evtWrite, BALLOON_DRAIN_TIMEOUT_MS);
    TraceBalloonRemoval("Drain pending write returned: result=0x%lx", waitrc);

    if (waitrc == WAIT_OBJECT_0)
    {
        m_WritePending = FALSE;
        return;
    }

    // The kernel may still write into the overlapped structure. It belongs to
    // CDevice and outlives the worker, so this is not a memory error, but the
    // structure can no longer be reused and no further session may run.
    m_IoUnresolved = TRUE;
    TraceBalloonRemoval("Pending write unresolved; no further device sessions");
}

DWORD WINAPI CDevice::DeviceThread(LPVOID lParam)
{
    CDevice *pDev = reinterpret_cast<CDevice *>(lParam);

    TraceBalloonRemoval("Worker thread entry");
    pDev->WorkerLoop();
    TraceBalloonRemoval("Worker thread exit");

    return NO_ERROR;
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

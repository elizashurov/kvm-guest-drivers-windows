#include "stdafx.h"

CService::CService()
{
    m_hDevNotify = NULL;
    m_evTerminate = NULL;
    m_bRunningService = FALSE;
    m_StatusHandle = NULL;
    m_pDev = NULL;
    m_Status = SERVICE_STOPPED;

    InitializeCriticalSection(&m_StateLock);
}

CService::~CService()
{
    m_evTerminate = NULL;
    m_bRunningService = FALSE;
    m_StatusHandle = NULL;
    m_pDev = NULL;
    m_Status = SERVICE_STOPPED;

    DeleteCriticalSection(&m_StateLock);
}

DWORD __stdcall CService::HandlerExThunk(CService *service, DWORD ctlcode, DWORD evtype, PVOID evdata)
{
    switch (ctlcode)
    {

        case SERVICE_CONTROL_DEVICEEVENT:
        case SERVICE_CONTROL_HARDWAREPROFILECHANGE:
            return service->ServiceHandleDeviceChange(evtype);

        case SERVICE_CONTROL_POWEREVENT:
            return service->ServiceHandlePowerEvent(evtype, (DWORD)((DWORD_PTR)evdata));

        default:
            service->ServiceCtrlHandler(ctlcode);
            return NO_ERROR;
    }
}

void __stdcall CService::ServiceMainThunk(CService *service, DWORD argc, TCHAR *argv[])
{
    service->ServiceMain(argc, argv);
}

BOOL CService::InitService()
{
    m_bRunningService = TRUE;
    m_Status = SERVICE_RUNNING;
    return TRUE;
}

BOOL CService::SendStatusToSCM(DWORD dwCurrentState,
                               DWORD dwWin32ExitCode,
                               DWORD dwServiceSpecificExitCode,
                               DWORD dwCheckPoint,
                               DWORD dwWaitHint)
{
    BOOL res;
    SERVICE_STATUS serviceStatus;

    serviceStatus.dwServiceType = SERVICE_WIN32_OWN_PROCESS | SERVICE_INTERACTIVE_PROCESS;
    serviceStatus.dwCurrentState = dwCurrentState;

    if (dwCurrentState == SERVICE_START_PENDING)
    {
        serviceStatus.dwControlsAccepted = 0;
    }
    else
    {
        serviceStatus.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN;
    }

    if (dwServiceSpecificExitCode == 0)
    {
        serviceStatus.dwWin32ExitCode = dwWin32ExitCode;
    }
    else
    {
        serviceStatus.dwWin32ExitCode = ERROR_SERVICE_SPECIFIC_ERROR;
    }

    serviceStatus.dwServiceSpecificExitCode = dwServiceSpecificExitCode;
    serviceStatus.dwCheckPoint = dwCheckPoint;
    serviceStatus.dwWaitHint = dwWaitHint;

    res = SetServiceStatus(m_StatusHandle, &serviceStatus);
    if (!res)
    {
        StopService();
    }

    return res;
}

void CService::StopService()
{
    EnterCriticalSection(&m_StateLock);
    if (m_bRunningService && m_pDev)
    {
        // Signal only. This runs on the service control handler thread, which
        // must return promptly; the worker is joined later by terminate() on
        // the ServiceMain thread.
        m_pDev->Shutdown();
        m_bRunningService = FALSE;
        m_Status = SERVICE_STOPPED;
    }
    LeaveCriticalSection(&m_StateLock);

    SetEvent(m_evTerminate);
}

void CService::terminate(DWORD error)
{
    CDevice *dev;

    // Synchronous, and with no lock held. On return no interface callback is
    // in flight or can start, so nothing can reach m_pDev afterwards. Legal
    // here because terminate() only ever runs on the ServiceMain thread, and
    // CM_Unregister_Notification is only forbidden from inside a callback.
    if (m_hDevNotify)
    {
        CM_Unregister_Notification(m_hDevNotify);
        m_hDevNotify = NULL;
    }

    EnterCriticalSection(&m_StateLock);
    dev = m_pDev;
    m_pDev = NULL;
    LeaveCriticalSection(&m_StateLock);

    if (m_evTerminate)
    {
        CloseHandle(m_evTerminate);
        m_evTerminate = NULL;
    }

    if (m_StatusHandle)
    {
        SendStatusToSCM(SERVICE_STOPPED, error, 0, 0, 0);
    }

    // Outside the lock: this joins the worker and can take seconds. The
    // object is only destroyed once the worker has actually exited, so it is
    // never freed while that thread is still running on it.
    if (dev != NULL && !dev->Fini())
    {
        dev = NULL;
    }

    delete dev;
}

void CService::ServiceCtrlHandler(DWORD controlCode)
{
    switch (controlCode)
    {
        case SERVICE_CONTROL_STOP:
        case SERVICE_CONTROL_SHUTDOWN:
            TraceBalloonRemoval("SCM stop or shutdown: control=%lu", controlCode);
            m_Status = SERVICE_STOP_PENDING;
            SendStatusToSCM(m_Status, NO_ERROR, 0, 1, 5000);
            StopService();
            return;

        case SERVICE_CONTROL_INTERROGATE:
            break;

        default:
            break;
    }
    SendStatusToSCM(m_Status, NO_ERROR, 0, 0, 0);
}

DWORD CService::ServiceHandleDeviceChange(DWORD evtype)
{
    // Serialized because the interface and handle registrations deliver on
    // different thread pool threads. Safe to hold: neither Start() nor Stop()
    // waits for the worker, so this is only ever held for a close and a
    // couple of SetEvent calls.
    EnterCriticalSection(&m_StateLock);

    if (m_pDev != NULL)
    {
        switch (evtype)
        {
            case DBT_DEVICEARRIVAL:
            case DBT_DEVICEQUERYREMOVEFAILED:
                m_pDev->Start();
                break;

            case DBT_DEVICEQUERYREMOVE:
            case DBT_DEVICEREMOVEPENDING:
            case DBT_DEVICEREMOVECOMPLETE:
                m_pDev->Stop();
                break;

            default:
                break;
        }
    }

    LeaveCriticalSection(&m_StateLock);

    return NO_ERROR;
}

DWORD CService::ServiceHandlePowerEvent(DWORD evtype, DWORD flags)
{
    PrintMessage("ServiceHandlePowerEvent");
    return NO_ERROR;
}

void CService::ServiceMain(DWORD argc, LPTSTR *argv)
{
    BOOL res;

    TraceBalloonRemoval("ServiceMain entered");
    TraceBalloonModuleIdentity();
    if (!m_StatusHandle)
    {
        terminate(GetLastError());
        return;
    }

    res = SendStatusToSCM(SERVICE_START_PENDING, NO_ERROR, 0, 1, 5000);
    if (!res)
    {
        terminate(GetLastError());
        return;
    }

    m_pDev = new CDevice();
    if (!m_pDev || !m_pDev->Init(this))
    {
        terminate(GetLastError());
        return;
    }

    // Registered before the first device probe below. CM_Register_Notification
    // does not replay interfaces that already exist, so an arrival in the gap
    // between probing and registering would be lost permanently and the
    // service would run without ever opening the device.
    m_hDevNotify = RegisterDeviceInterfaceNotification();
    if (m_hDevNotify == NULL)
    {
        terminate(GetLastError());
        return;
    }

    if (!m_pDev->Start())
    {
        terminate(GetLastError());
        return;
    }

    m_evTerminate = CreateEvent(NULL, TRUE, FALSE, NULL);
    if (!m_evTerminate)
    {
        terminate(GetLastError());
        return;
    }

    res = InitService();
    if (!res)
    {
        terminate(GetLastError());
        return;
    }

    res = SendStatusToSCM(SERVICE_RUNNING, NO_ERROR, 0, 0, 0);
    if (!res)
    {
        terminate(GetLastError());
        return;
    }

    WaitForSingleObject(m_evTerminate, INFINITE);
    terminate(0);
}

void CService::GetStatus(SC_HANDLE service)
{
    SERVICE_STATUS status;
    DWORD CurrentState;

    if (!QueryServiceStatus(service, &status))
    {
        printf("Failed to get service status.\n");
        return;
    }

    switch (status.dwCurrentState)
    {
        case SERVICE_RUNNING:
            CurrentState = SERVICE_RUNNING;
            printf("Service RUNNING.\n");
            break;
        case SERVICE_STOPPED:
            CurrentState = SERVICE_STOPPED;
            printf("Service STOPPED.\n");
            break;
        case SERVICE_CONTINUE_PENDING:
            CurrentState = SERVICE_CONTINUE_PENDING;
            printf("Service is resuming...\n");
            break;
        case SERVICE_START_PENDING:
            CurrentState = SERVICE_START_PENDING;
            printf("Service is starting...\n");
            break;
        case SERVICE_STOP_PENDING:
            CurrentState = SERVICE_STOP_PENDING;
            printf("Service is stopping...\n");
            break;
        default:
            return;
    }
    SendStatusToSCM(CurrentState, NO_ERROR, 0, 0, 0);
}

DWORD WINAPI CService::DeviceNotificationCallback(HCMNOTIFICATION Notify,
                                                  PVOID Context,
                                                  CM_NOTIFY_ACTION Action,
                                                  PCM_NOTIFY_EVENT_DATA EventData,
                                                  DWORD EventDataSize)
{
    CService *pThis = reinterpret_cast<CService *>(Context);
    DWORD event = 0;
    const char *actionName = "unhandled";

    switch (Action)
    {
        case CM_NOTIFY_ACTION_DEVICEINTERFACEARRIVAL:
            actionName = "interface-arrival";
            event = DBT_DEVICEARRIVAL;
            break;

        case CM_NOTIFY_ACTION_DEVICEQUERYREMOVE:
            actionName = "query-remove";
            event = DBT_DEVICEQUERYREMOVE;
            break;

        case CM_NOTIFY_ACTION_DEVICEQUERYREMOVEFAILED:
            actionName = "query-remove-failed";
            event = DBT_DEVICEQUERYREMOVEFAILED;
            break;

        // Surprise removal: no query-remove precedes it, so the handle has to
        // be released here or it is never released at all.
        case CM_NOTIFY_ACTION_DEVICEREMOVEPENDING:
            actionName = "remove-pending";
            event = DBT_DEVICEREMOVEPENDING;
            break;

        case CM_NOTIFY_ACTION_DEVICEREMOVECOMPLETE:
            actionName = "remove-complete";
            event = DBT_DEVICEREMOVECOMPLETE;
            break;

        default:
            break;
    }

    TraceBalloonRemoval("PnP callback begin: %s action=%u notification=%p",
                        actionName,
                        static_cast<unsigned int>(Action),
                        static_cast<void *>(Notify));
    if (event > 0)
    {
        pThis->ServiceHandleDeviceChange(event);
    }

    TraceBalloonRemoval("PnP callback returning: %s notification=%p", actionName, static_cast<void *>(Notify));
    return ERROR_SUCCESS;
}

HCMNOTIFICATION CService::RegisterDeviceInterfaceNotification()
{
    HCMNOTIFICATION handle = NULL;

    CM_NOTIFY_FILTER filter;
    CONFIGRET cr;

    ::ZeroMemory(&filter, sizeof(filter));
    filter.cbSize = sizeof(filter);
    filter.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEINTERFACE;
    filter.u.DeviceInterface.ClassGuid = GUID_DEVINTERFACE_BALLOON;

    cr = CM_Register_Notification(&filter, this, CService::DeviceNotificationCallback, &handle);

    TraceBalloonRemoval("Device interface notification registration: notification=%p result=0x%lx",
                        static_cast<void *>(handle),
                        cr);
    if (cr != CR_SUCCESS)
    {
        SetLastError(CM_MapCrToWin32Err(cr, ERROR_NOT_SUPPORTED));
    }

    return handle;
}

HCMNOTIFICATION CService::RegisterDeviceHandleNotification(HANDLE DeviceHandle, PLARGE_INTEGER RegisteredAt)
{
    HCMNOTIFICATION handle = NULL;

    CM_NOTIFY_FILTER filter;
    CONFIGRET cr;

    ::ZeroMemory(&filter, sizeof(filter));
    filter.cbSize = sizeof(filter);
    filter.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEHANDLE;
    filter.u.DeviceHandle.hTarget = DeviceHandle;

    cr = CM_Register_Notification(&filter, this, CService::DeviceNotificationCallback, &handle);

    // Stamped before tracing: this call is where Window B closes, and the
    // trace below writes to the log file, which would be measured as part of
    // the window if the stamp were taken by the caller instead.
    if (RegisteredAt != NULL)
    {
        QueryPerformanceCounter(RegisteredAt);
    }

    TraceBalloonRemoval("Device handle notification registration: device=%p notification=%p result=0x%lx",
                        DeviceHandle,
                        static_cast<void *>(handle),
                        cr);
    if (cr != CR_SUCCESS)
    {
        SetLastError(CM_MapCrToWin32Err(cr, ERROR_NOT_SUPPORTED));
    }

    return handle;
}

// Synchronous. On return, no callback for this registration is in flight or
// can start, which is what lets a new device session begin without a previous
// session's notification disturbing it.
//
// The caller must hold no lock, and must not be a notification callback
// thread: CM_Unregister_Notification waits for in-flight callbacks, and
// deadlocks if called from inside one.
BOOL CService::UnregisterNotification(HCMNOTIFICATION Handle)
{
    CONFIGRET cr;

    if (!Handle)
    {
        return FALSE;
    }

    TraceBalloonRemoval("Unregister notification begin: notification=%p", static_cast<void *>(Handle));
    cr = CM_Unregister_Notification(Handle);
    TraceBalloonRemoval("Unregister notification completed: notification=%p result=0x%lx",
                        static_cast<void *>(Handle),
                        cr);

    return cr == CR_SUCCESS;
}

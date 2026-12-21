#ifndef DEVICE_H
#define DEVICE_H

#include <wtypes.h>

class CMemStat;
class CService;

class CDevice
{
  public:
    CDevice();
    ~CDevice();
    BOOL Init(CService *Service);

    // FALSE if the worker is still running on this object, in which case the
    // caller must not destroy it: the worker would be left executing on freed
    // memory. Leaking it is the only safe option, and the process exits
    // immediately afterwards.
    BOOL Fini();

    // Tells the worker that a device may be available. Signal only, never
    // waits, so it is safe to call from a PnP notification callback.
    BOOL Start();

    // Cancels I/O and closes the handle before the callback returns.
    VOID Stop(BOOL queryRemove);
    VOID QueryRemoveFailed();

    // Asks the worker to exit and releases the device. Fini() joins the worker.
    VOID Shutdown();

  protected:
    PTCHAR GetDevicePath(IN LPGUID InterfaceGuid);

  private:
    static DWORD WINAPI DeviceThread(LPVOID lParam);
    VOID WorkerLoop();
    VOID RunSession();
    VOID WriteLoop();
    VOID DrainPendingWrite();
    VOID ReleaseDevice();
    BOOL SessionEnding();

    CMemStat *m_pMemStat;
    CService *m_pService;

    // One worker for the lifetime of the service. Device sessions are
    // iterations of its outer loop, so there is never a previous worker to
    // join and no per-session thread state to race over.
    HANDLE m_hThread;

    // Serializes device handle use with cancellation and close. WMI and
    // completion waits run outside this lock.
    SRWLOCK m_DeviceLock;
    HANDLE m_hDevice;

    // Owned by the worker. If it exits with I/O outstanding, the service
    // retains the OVERLAPPED, event and statistics buffer until process exit.
    OVERLAPPED *m_pOverlapped;
    HANDLE m_evtWrite;
    BOOL m_WritePending;

    HANDLE m_evtDeviceAvailable;
    HANDLE m_evtSessionEnd;
    HANDLE m_evtQueryRemoveResolved;
    HANDLE m_evtShutdown;
};

#endif

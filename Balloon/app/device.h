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

    // Releases the device so that a query-remove can be granted. Signal and
    // close only, never waits for the worker, because the callback must
    // return with the handle closed for the removal to succeed.
    VOID Stop();

    // Asks the worker to exit. Signal only, so the service control handler
    // does not block. The join happens in Fini(), on the ServiceMain thread.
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

    // m_hDevice is the only state m_DeviceLock protects. Nothing slow may run
    // while it is held: a removal callback takes it exclusively and must not
    // be delayed behind the worker.
    SRWLOCK m_DeviceLock;
    HANDLE m_hDevice;

    // Heap allocated rather than kept on the worker stack or inline in
    // CDevice. A removal callback can close the handle at any time and the
    // kernel completes the cancelled write afterwards, so if a write is ever
    // left unresolved this structure, the event the kernel signals, and the
    // statistics buffer it reads from are all leaked on purpose instead of
    // being freed underneath an outstanding request.
    OVERLAPPED *m_pOverlapped;
    HANDLE m_evtWrite;
    BOOL m_WritePending;
    BOOL m_IoUnresolved;

    HANDLE m_evtDeviceAvailable;
    HANDLE m_evtSessionEnd;
    HANDLE m_evtShutdown;
};

#endif

// Rekodr installed as an MSIX package (the Microsoft Store's copy). The package installs, updates and uninstalls it,
// brings its own ffmpeg (<exe folder>\ffmpeg, as ffget.cpp unpacks it) and starts it at sign-in through its startup
// task (PKG_STARTUP_TASK, declared in the package manifest), so a packaged run has no updater, installer, ffmpeg
// download or Run key. A test copy (REKODR_HOME) with REKODR_PACKAGED=1 acts packaged, but leaves the startup task
// alone as it leaves the Run key.

// Whether this run is packaged
static bool app_packaged()
{
    static volatile LONG known = -1;
    if (known < 0) {
        UINT32 n = 0;
        bool packaged = GetCurrentPackageFullName(&n, 0) == ERROR_INSUFFICIENT_BUFFER;
        wchar_t v[4] = {};
        if (!packaged && is_test_copy() && GetEnvironmentVariableW(L"REKODR_PACKAGED", v, COUNT(v)) && !wcscmp(v, L"1"))
            packaged = true;
        InterlockedExchange(&known, packaged ? 1 : 0);
    }
    return known == 1;
}

// The startup task's TaskId in the package manifest (store\AppxManifest.xml)
static const wchar_t PKG_STARTUP_TASK[] = L"RekodrStartup";

// The task's state, as Windows.ApplicationModel.StartupTaskState: 0 off, 1 turned off by the player in Windows' Startup
// apps (only they can turn it on again, there), 2 on, 3 off by policy, 4 on by policy. -1: couldn't be asked.
enum PkgStartup { PKG_STARTUP_UNKNOWN = -1, PKG_STARTUP_OFF, PKG_STARTUP_OFF_BY_USER, PKG_STARTUP_ON, PKG_STARTUP_OFF_BY_POLICY,
                  PKG_STARTUP_ON_BY_POLICY };

struct PkgStartupCall {
    volatile LONG refs; // the caller's and the thread's: the last one frees it, so a caller that stops waiting can go
    bool set, on;
    i32 state;
};

typedef HRESULT(WINAPI *PkgRoFactory)(HSTRING, REFIID, void **);
typedef HRESULT(WINAPI *PkgCreateString)(PCNZWCH, UINT32, HSTRING *);
typedef HRESULT(WINAPI *PkgDeleteString)(HSTRING);

// Waits up to 8 seconds for a WinRT async call to finish. True if it completed.
template <class Op> static bool pkg_wait(Op *op)
{
    ABI::Windows::Foundation::IAsyncInfo *info = 0;
    if (FAILED(op->QueryInterface(__uuidof(ABI::Windows::Foundation::IAsyncInfo), (void **)&info))) return false;
    AsyncStatus st = AsyncStatus::Started;
    u64 deadline = GetTickCount64() + 8000;
    while (SUCCEEDED(info->get_Status(&st)) && st == AsyncStatus::Started && GetTickCount64() < deadline) Sleep(2);
    info->Release();
    return st == AsyncStatus::Completed;
}

// On a thread of its own, with COM free-threaded, so its waits block nothing that the calls need.
static DWORD WINAPI pkg_startup_thread(void *arg)
{
    namespace AM = ABI::Windows::ApplicationModel;
    namespace Fnd = ABI::Windows::Foundation;
    PkgStartupCall *call = (PkgStartupCall *)arg;
    i32 state = PKG_STARTUP_UNKNOWN;
    HRESULT co = CoInitializeEx(0, COINIT_MULTITHREADED);
    HMODULE cb = LoadLibraryW(L"combase.dll");
    PkgRoFactory factory = cb ? (PkgRoFactory)(void *)GetProcAddress(cb, "RoGetActivationFactory") : 0;
    PkgCreateString create = cb ? (PkgCreateString)(void *)GetProcAddress(cb, "WindowsCreateString") : 0;
    PkgDeleteString destroy = cb ? (PkgDeleteString)(void *)GetProcAddress(cb, "WindowsDeleteString") : 0;
    HSTRING cls = 0, id = 0;
    AM::IStartupTaskStatics *statics = 0;
    Fnd::IAsyncOperation<AM::StartupTask *> *get = 0;
    AM::IStartupTask *task = 0;
    Fnd::IAsyncOperation<AM::StartupTaskState> *enable = 0;
    const wchar_t *cls_name = L"Windows.ApplicationModel.StartupTask";
    if (factory && create && destroy && SUCCEEDED(create(cls_name, (UINT32)wcslen(cls_name), &cls)) &&
        SUCCEEDED(create(PKG_STARTUP_TASK, (UINT32)wcslen(PKG_STARTUP_TASK), &id)) &&
        SUCCEEDED(factory(cls, __uuidof(AM::IStartupTaskStatics), (void **)&statics)) && SUCCEEDED(statics->GetAsync(id, &get)) &&
        pkg_wait(get) && SUCCEEDED(get->GetResults(&task)) && task) {
        AM::StartupTaskState now = AM::StartupTaskState_Disabled;
        if (call->set && call->on) {
            if (SUCCEEDED(task->RequestEnableAsync(&enable)) && pkg_wait(enable)) enable->GetResults(&now);
        } else if (call->set) {
            task->Disable();
        }
        if (SUCCEEDED(task->get_State(&now))) state = (i32)now;
    }
    if (enable) enable->Release();
    if (task) task->Release();
    if (get) get->Release();
    if (statics) statics->Release();
    if (id) destroy(id);
    if (cls) destroy(cls);
    if (SUCCEEDED(co)) CoUninitialize();
    call->state = state;
    if (!InterlockedDecrement(&call->refs)) free(call);
    return 0;
}

// The startup task's state (PkgStartup), after turning it on or off when `set`. Waits up to 10 seconds.
static i32 pkg_startup(bool set = false, bool on = false)
{
    PkgStartupCall *call = (PkgStartupCall *)calloc(1, sizeof(PkgStartupCall));
    call->refs = 2;
    call->set = set;
    call->on = on;
    call->state = PKG_STARTUP_UNKNOWN;
    HANDLE t = CreateThread(0, 0, pkg_startup_thread, call, 0, 0);
    if (!t) {
        free(call);
        return PKG_STARTUP_UNKNOWN;
    }
    bool done = WaitForSingleObject(t, 10000) == WAIT_OBJECT_0;
    CloseHandle(t);
    i32 state = done ? call->state : PKG_STARTUP_UNKNOWN;
    if (!InterlockedDecrement(&call->refs)) free(call);
    return state;
}

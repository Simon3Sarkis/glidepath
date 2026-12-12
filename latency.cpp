// ============================================================================
//  latency.cpp - GLIDEPATH 0.6.2: a short frame queue ([FrameRate] LowLatency)
// ----------------------------------------------------------------------------
//  When the GPU is the slower side, the CPU runs ahead and frames wait in a
//  queue (up to three by default): input is older by the time a frame shows,
//  and frame times follow the queue's ups and downs rather than the game's.
//  With LowLatency = 1, right after each Present a fence is signalled on the
//  queue the swap chain presents on, and before the game may start the next
//  frame Glidepath waits until the GPU has finished the frame before the one
//  just presented. That's the GPU's own "done" signal instead of a guess with
//  Sleep: one frame is drawn while the next is prepared, and no more.
//  It runs before the frame rate cap's wait, which then keeps the cadence.
//  In Direct3D 11 games the same limit is DXGI's own: the device's frame queue
//  is set to one frame (SetMaximumFrameLatency), and DXGI holds the game in
//  Present until the GPU has caught up.
//
//  Off where frames don't come one per Present from one thread: frame
//  generation (DLSS FG through Streamline, FSR 3 frame generation, OptiScaler)
//  presents extra frames itself, so Glidepath leaves the queue to it.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <stdio.h>

typedef void (*PFN_Log)(const char*, ...);
static PFN_Log s_log = NULL;
#define LLOG(...) do { if (s_log) s_log(__VA_ARGS__); } while (0)

static volatile LONG s_on = 0;
static ID3D12CommandQueue* s_queue = NULL;   // the queue the fence lives on
static ID3D12Fence* s_fence = NULL;
static HANDLE s_event = NULL;
static UINT64 s_value = 0;
static DWORD s_thread = 0;                   // the thread that presents
static LONGLONG s_freq = 1, s_waitTicks = 0, s_waits = 0, s_frames = 0, s_timeouts = 0, s_lastReport = 0;
static thread_local ID3D12CommandQueue* t_lastDirect = NULL;

static const char* FrameGenModule()
{
    static const char* mods[] = { "sl.interposer.dll", "nvngx_dlssg.dll", "dlssg_to_fsr3_amd_is_better.dll",
                                  "amd_fidelityfx_framegeneration_dx12.dll", "ffx_frameinterpolation_x64.dll", "OptiScaler.asi" };
    for (const char* m : mods) if (GetModuleHandleA(m)) return m;
    // OptiScaler is a dxgi.dll / winmm.dll / nvngx.dll in the game folder, with its ini beside it
    char p[MAX_PATH];
    DWORD n = GetModuleFileNameA(NULL, p, MAX_PATH);
    char* sl = n && n < MAX_PATH ? strrchr(p, '\\') : NULL;
    if (sl) { strcpy_s(sl + 1, MAX_PATH - (sl + 1 - p), "OptiScaler.ini"); if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) return "OptiScaler"; }
    return NULL;
}

void LatencyInit(const char* ini, PFN_Log log)
{
    s_log = log;
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); s_freq = f.QuadPart;
    if (!GetPrivateProfileIntA("FrameRate", "LowLatency", 0, ini)) return;
    if (const char* fg = FrameGenModule())
    {
        LLOG("LOW LATENCY: off this launch - %s is loaded, and frame generation keeps its own queue", fg);
        return;
    }
    s_on = 1;
    LLOG("LOW LATENCY: on - the next frame starts once the GPU has finished the one before the last ([FrameRate] LowLatency)");
}

bool LatencyWanted() { return s_on != 0; }

// From ExecuteCommandLists: the last graphics queue this thread submitted to.
void LatencyNoteQueue(ID3D12CommandQueue* q)
{
    if (!s_on || q == t_lastDirect) return;
    if (q->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) t_lastDirect = q;
}

static void Off(const char* why)
{
    if (InterlockedExchange(&s_on, 0)) LLOG("LOW LATENCY: off for the rest of this launch - %s", why);
}

// Direct3D 11: the device's frame queue, checked again now and then in case the game sets it back
static void Latency11(IDXGISwapChain* sc, IDXGIDevice1* dd)
{
    static void* last = NULL;
    static UINT frames = 0;
    static int setBack = 0;
    ++s_frames;
    if (dd == last && ++frames % 300) return;
    bool first = dd != last;
    last = dd;
    DXGI_SWAP_CHAIN_DESC d = {};
    if (SUCCEEDED(sc->GetDesc(&d)) && (d.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT))
    {
        if (first) LLOG("LOW LATENCY: Direct3D 11 - the game waits on its swap chain's frame queue itself (a waitable swap chain); left as the game set it");
        return;
    }
    UINT cur = 0;
    if (FAILED(dd->GetMaximumFrameLatency(&cur))) cur = 0;
    if (cur == 1) { if (first) LLOG("LOW LATENCY: Direct3D 11 - the game's frame queue is 1 frame already"); return; }
    if (FAILED(dd->SetMaximumFrameLatency(1))) { Off("the Direct3D 11 device didn't take a 1-frame queue"); return; }
    if (first)
        LLOG("LOW LATENCY: Direct3D 11 - the frame queue is 1 frame now (it was %u): DXGI holds the next frame in Present until the GPU has caught up", cur);
    else if (setBack++ < 3)
        LLOG("LOW LATENCY: the game set its frame queue back to %u frames - 1 again", cur);
}

// Right after Present returns, before the frame rate cap's wait.
void LatencyAfterPresent(IDXGISwapChain* sc)
{
    if (!s_on) return;
    // frame-generation DLLs (Streamline, FSR 3, OptiScaler) usually load after startup: look again now and then
    static UINT s_fgCheck = 0;
    if (s_fgCheck++ % 300 == 0)
        if (const char* fg = FrameGenModule())
        {
            char why[128]; _snprintf_s(why, sizeof(why), _TRUNCATE, "%s was loaded, and frame generation keeps its own queue", fg);
            Off(why); return;
        }
    DWORD me = GetCurrentThreadId();
    if (!s_thread) s_thread = me;
    else if (s_thread != me)
    {
        // two threads presenting: frame generation or a second window - not one frame per Present
        Off("frames are presented from more than one thread");
        return;
    }
    // a Direct3D 12 swap chain hands out its queue as its "device"; else the last graphics queue used
    ID3D12CommandQueue* q = NULL;
    if (FAILED(sc->GetDevice(IID_PPV_ARGS(&q))) || !q)
    {
        IDXGIDevice1* dd = NULL;   // GLIDEPATH 0.6.2: a Direct3D 11 swap chain
        if (SUCCEEDED(sc->GetDevice(IID_PPV_ARGS(&dd))) && dd) { Latency11(sc, dd); dd->Release(); return; }
        if (!t_lastDirect) return;   // no graphics queue seen yet
        q = t_lastDirect;
        q->AddRef();
    }
    if (q != s_queue)
    {
        // first frame, or the game made a new swap chain on another queue
        if (s_fence) { s_fence->Release(); s_fence = NULL; }
        if (s_queue) s_queue->Release();
        s_queue = NULL;
        s_value = 0;
        ID3D12Device* dev = NULL;
        if (FAILED(q->GetDevice(IID_PPV_ARGS(&dev))) || !dev) { q->Release(); Off("the queue's device"); return; }
        HRESULT hr = dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&s_fence));
        dev->Release();
        if (FAILED(hr)) { q->Release(); s_fence = NULL; Off("couldn't make a fence"); return; }
        if (!s_event) s_event = CreateEventW(NULL, FALSE, FALSE, NULL);
        s_queue = q;   // this reference is kept
        LLOG("LOW LATENCY: waiting on the GPU through the queue the game presents on (%s)", t_lastDirect == q ? "its last graphics queue" : "the swap chain's");
        LARGE_INTEGER t; QueryPerformanceCounter(&t); s_lastReport = t.QuadPart;
    }
    else q->Release();
    if (FAILED(s_queue->Signal(s_fence, ++s_value))) { Off("signalling on the game's queue failed"); return; }
    ++s_frames;
    // the frame before the one just presented must be done before the next one starts
    UINT64 need = s_value - 1;
    if (need && s_fence->GetCompletedValue() < need)
    {
        LARGE_INTEGER a, b; QueryPerformanceCounter(&a);
        if (SUCCEEDED(s_fence->SetEventOnCompletion(need, s_event)))
        {
            if (WaitForSingleObject(s_event, 100) == WAIT_TIMEOUT) ++s_timeouts;   // a stall or a lost device: don't hold the game
        }
        QueryPerformanceCounter(&b);
        s_waitTicks += b.QuadPart - a.QuadPart;
        ++s_waits;
    }
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    if (now.QuadPart - s_lastReport > s_freq * 60)
    {
        LLOG("LOW LATENCY: last minute - waited on the GPU in %lld of %lld frames, %.2f ms on average when it did%s",
             s_waits, s_frames, s_waits ? s_waitTicks * 1000.0 / s_freq / s_waits : 0.0,
             s_timeouts ? " (some waits gave up after 100 ms)" : "");
        s_waits = s_frames = s_waitTicks = s_timeouts = 0;
        s_lastReport = now.QuadPart;
    }
}

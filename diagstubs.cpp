// GLIDEPATH 0.8.1: the DLL players get leaves out the tools that are only for finding causes: the shader key probe
// (keyprobe.cpp), the GPU timer and driver call log (gpudiag.cpp), Windows' shader cache log (scachelog.cpp), pictures of
// single frames (bench.cpp), the controller recorder (input.cpp), timing of single functions (functimer.cpp) and The
// Witcher 3's ray tracing timeline (w3rt.cpp). They were a fifth of the DLL, no switch in the Manager turns them on, and
// code that isn't there can't go wrong or look suspicious to an antivirus. "build.bat dev" builds the DLL with them.
// These are the functions the rest calls, doing nothing.
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>

typedef void (*PFN_Log)(const char*, ...);
typedef bool (*PFN_Hook)(void*, void*, void**);

// keyprobe.cpp
void KeyProbeInit(const char*, const char*, PFN_Log) {}
void KeyProbeDevice(ID3D12Device*, HRESULT (STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**)) {}
void KeyProbeRequest(ID3D12Device*, const void*, size_t, ID3D12RootSignature*) {}
void KeyProbeStream(ID3D12Device*, const D3D12_PIPELINE_STATE_STREAM_DESC*) {}
void KeyProbeStreamDone(const D3D12_PIPELINE_STATE_STREAM_DESC*, HRESULT) {}
void KeyProbeShaders(const D3D12_SHADER_BYTECODE*, int) {}

// gpudiag.cpp
void GpuDiagInit(const char* ini, PFN_Log log, PFN_Hook)
{
    // someone who followed an older guide should know why nothing shows up
    if (GetPrivateProfileIntA("Diagnostics", "GpuTimer", 0, ini) || GetPrivateProfileIntA("Diagnostics", "RtBuildLog", 0, ini) ||
        GetPrivateProfileIntA("Diagnostics", "DriverCallLog", 0, ini))
        log("DIAGNOSTICS: GpuTimer, RtBuildLog and DriverCallLog need the development build of this DLL (build.bat dev)");
}
void GpuDiagFrame() {}
void GpuDiagSubmitScope(int) {}
void GpuDiagRtPsoScope(int) {}
void GpuDiagExpectBytes(UINT64) {}
void GpuDiagRtPso(const char*, LONGLONG, LONGLONG, UINT, bool, long) {}
void GpuListOpsDevice(ID3D12Device*, bool (*)(void**, int, void*, void**)) {}
bool GpuTimeWanted() { return false; }
void GpuTimeExecute(ID3D12CommandQueue* q, D3D12_COMMAND_LIST_TYPE, int, UINT n, ID3D12CommandList* const* lists,
                    void (STDMETHODCALLTYPE* orig)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*)) { orig(q, n, lists); }
bool GpuDriverLogOn() { return false; }
LONG GpuDriverWait(LONG (APIENTRY* orig)(const void*), const void* args) { return orig(args); }

// bench.cpp
void BenchInit(const char*, PFN_Log) {}
void BenchFrame(double, double) {}
void BenchPresent(IDXGISwapChain*) {}
void BenchNoteDirectQueue(ID3D12CommandQueue*) {}
void BenchExit() {}

// scachelog.cpp, functimer.cpp, w3rt.cpp, input.cpp
void SCacheLogInit(const char*, const char*, PFN_Log) {}
void FuncTimerInit(const char*, PFN_Log, PFN_Hook) {}
void W3RtInit(const char*, const char*, PFN_Log, PFN_Hook) {}
void InputSetLog(PFN_Log) {}
void InputInit(const char*, const char*) {}
void InputOnFrame(double, long) {}

// viewtest's stand-in for a mod's d3d12.dll: gives the caller its own device object. Every function goes on to the real
// device; the two view functions first take a lock and note the descriptor, like a mod that keeps track of them.
#include <windows.h>
#include <d3d12.h>
#include <unordered_map>
#include <string.h>
typedef HRESULT(WINAPI* PFN)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
struct Dev { void** vt; ID3D12Device* real; };
static Dev* s_dev; static SRWLOCK s_lock = SRWLOCK_INIT; static std::unordered_map<SIZE_T, void*> s_seen; static LONG s_calls;
static void Note(SIZE_T h, void* r) { AcquireSRWLockExclusive(&s_lock); s_seen[h] = r; ++s_calls; ReleaseSRWLockExclusive(&s_lock); }
static HRESULT STDMETHODCALLTYPE QI(Dev* d, REFIID id, void** pp) { HRESULT hr = d->real->QueryInterface(id, pp); if (SUCCEEDED(hr) && *pp == (void*)d->real) *pp = d; return hr; }
static void STDMETHODCALLTYPE Srv(Dev* d, ID3D12Resource* r, const D3D12_SHADER_RESOURCE_VIEW_DESC* v, D3D12_CPU_DESCRIPTOR_HANDLE h) { Note(h.ptr, r); d->real->CreateShaderResourceView(r, v, h); }
static void STDMETHODCALLTYPE Uav(Dev* d, ID3D12Resource* r, ID3D12Resource* c, const D3D12_UNORDERED_ACCESS_VIEW_DESC* v, D3D12_CPU_DESCRIPTOR_HANDLE h) { Note(h.ptr, r); d->real->CreateUnorderedAccessView(r, c, v, h); }
extern "C" __declspec(dllexport) LONG ModCalls() { return s_calls; }
extern "C" __declspec(dllexport) HRESULT WINAPI ModCreate(IUnknown* a, D3D_FEATURE_LEVEL l, REFIID id, void** pp)
{
    char p[MAX_PATH]; GetSystemDirectoryA(p, MAX_PATH); strcat_s(p, "\\d3d12.dll");
    ID3D12Device* real = NULL; HRESULT hr = ((PFN)GetProcAddress(LoadLibraryA(p), "D3D12CreateDevice"))(a, l, IID_PPV_ARGS(&real));
    if (FAILED(hr)) return hr;
    const int N = 80;
    BYTE* code = (BYTE*)VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    void** t = (void**)VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);   // [0]: where the type information would be; [N+1]: 0, the end
    for (int i = 0; i < N; ++i) { BYTE* c = code + i * 16; const BYTE b[] = { 0x48,0x8B,0x49,0x08, 0x48,0x8B,0x01, 0xFF,0xA0 }; memcpy(c, b, 9); *(int*)(c + 9) = i * 8; t[1 + i] = c; }
    DWORD o; VirtualProtect(code, 4096, PAGE_EXECUTE_READ, &o);
    t[1] = (void*)QI; t[1 + 18] = (void*)Srv; t[1 + 19] = (void*)Uav; VirtualProtect(t, 4096, PAGE_READONLY, &o);
    s_dev = new Dev{ t + 1, real }; *pp = s_dev; return S_OK;
}
